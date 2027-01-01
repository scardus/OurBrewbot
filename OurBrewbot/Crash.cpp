/*
 * Copyright 2026 Sean Cardus
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/*
 * Crash.cpp — Exception stack capture + main-loop checkpoint breadcrumb.
 *
 * RTC words 0-52 hold the exception record. Words 53-54 are reserved
 * for legacy firmware. The trace uses 55-98, below DoubleReset (100)
 * and OriginalConfig (101-102), outside the eboot command area.
 */

#include "Crash.h"
#include "Log.h"
#include "StackCheck.h"
#include "Uptime.h"
#include <Arduino.h>
#include <algorithm>
#include <ctype.h>            // isalnum
#include <string.h>           // memcpy, strchr, strlcpy
#include <user_interface.h>   // struct rst_info, REASON_* constants

namespace {

constexpr uint32_t CRASH_OFFSET      = 0;        // dword offset 0
constexpr uint32_t CHECKPOINT_OFFSET = 53;       // dword offset 53 (past CrashRecord)
// Changed whenever CrashRecord's layout changes, so a record written by older
// firmware just before an update is ignored rather than misread.
constexpr uint32_t CRASH_MAGIC       = 0xC0FFEE44u;
constexpr uint32_t CP_MAGIC          = 0xC0DECA11u;
constexpr size_t   STACK_WORDS       = CRASH_STACK_WORDS;

struct CrashRecord {
  uint32_t magic;
  uint32_t reason;
  uint32_t exccause;
  uint32_t epc1;
  uint32_t epc2;
  uint32_t epc3;
  uint32_t excvaddr;
  uint32_t depc;
  uint32_t stackStart;
  uint32_t stackEnd;
  uint32_t lastCheckpoint;
  uint32_t stack[STACK_WORDS];
  uint32_t stackFree;                    // least loop stack left since boot (StackCheck.cpp)
  uint32_t stackModule;                  // the CP_* id that took it there, 0xFF = setup
  char     stackWhere[STACK_WHERE_LEN];  // e.g. the web URL, "" if none
  uint32_t uptimeSec;                    // uptimeSeconds() at the crash
  uint32_t freeHeap;                     // ESP.getFreeHeap() at the crash
  int32_t  rssi;                         // last value passed to crashNoteRssi()
  uint32_t haveFirstFault;               // 1 if firstFault is filled in
  FirstFault firstFault;                 // the exception that started it (FirstFault.cpp)
};

struct CheckpointRecord {
  uint32_t magic;
  uint32_t module;
};

static_assert(sizeof(CrashRecord) % 4 == 0, "RTC writes must be 4-byte aligned");
static_assert(sizeof(CrashRecord)      == 53 * 4, "CrashRecord size pins CHECKPOINT_OFFSET");
static_assert(sizeof(CheckpointRecord) % 4 == 0, "RTC writes must be 4-byte aligned");
static_assert(sizeof(CrashRecord) + sizeof(CheckpointRecord) <= 512,
              "RTC user memory is 512 bytes total");

// Current subsystem. `volatile` because custom_crash_callback (exception
// context) reads it. Initialised to a value outside the enum so the first
// checkpoint() call always writes.
volatile uint8_t s_lastModule = 0xFF;

// WiFi signal strength from loop(), for the crash record. `volatile` for the
// same reason as s_lastModule.
volatile int32_t s_lastRssi = 0;

// Last value passed to crashNoteLargestBlock(), for the health sample.
uint32_t s_lastLargestBlock = 0;

const char* const MODULE_NAMES[] = {
  "INIT",        // CP_INIT
  "WEB",         // CP_WEB
  "BLE",         // CP_BLE
  "MDNS",        // CP_MDNS
  "MQTT",        // CP_MQTT
  "MQTT_PEND",   // CP_MQTT_PEND
  "HOOK",        // CP_HOOK
  "TEMP_REQ",    // CP_TEMP_REQ
  "TEMP_READ",   // CP_TEMP_READ
  "PROBE_SCAN",  // CP_PROBE_SCAN
  "TILT",        // CP_TILT
  "FERM",        // CP_FERM
  "CLOUD",       // CP_CLOUD
  "MQTT_PUB",    // CP_MQTT_PUB
  "TEN_MIN",     // CP_TEN_MIN
  "UPDATE",      // CP_UPDATE
  "CRASH_RPT",   // CP_CRASH_RPT
  "NOTIFY",      // CP_NOTIFY
  "INIT_FS", "INIT_CONFIG", "INIT_PROBES", "INIT_READ",
  "INIT_BLE", "INIT_WIFI", "INIT_WEB", "INIT_MQTT",
  "TEMP_REQ_A", "TEMP_REQ_B", "TEMP_REQ_DONE",
  "LOOP_START", "POST_TEMP", "LOOP_END",
};
constexpr size_t MODULE_COUNT = sizeof(MODULE_NAMES) / sizeof(MODULE_NAMES[0]);

const char* moduleName(uint32_t id) {
  return (id < MODULE_COUNT) ? MODULE_NAMES[id] : "?";
}

constexpr uint32_t TRACE_MAGIC = 0x54524301;  // change with the layout
constexpr uint32_t HEADER_OFFSET = 55;
constexpr uint32_t EVENT_OFFSET = 59;
constexpr uint32_t HEALTH_OFFSET = 91;
struct TraceHeader {
  uint32_t magic, generation, inverse, endMagic;
};
static_assert(CHECKPOINT_OFFSET + sizeof(CheckpointRecord)/4 == HEADER_OFFSET, "legacy overlap");
static_assert(HEADER_OFFSET + sizeof(TraceHeader)/4 == EVENT_OFFSET, "header overlap");
static_assert(sizeof(TraceEvent) == 8 && alignof(TraceEvent) == 4, "RTC event layout");
static_assert(EVENT_OFFSET + 2 * TRACE_COUNT == HEALTH_OFFSET, "trace overlap");
static_assert(sizeof(HealthSample) == 32, "RTC sample layout");
static_assert(HEALTH_OFFSET + 8 <= 100, "double reset overlap");
static_assert(MODULE_COUNT == CP_LOOP_END + 1, "missing checkpoint name");

uint32_t s_generation;
uint16_t s_nextSequence;
bool s_traceReady;
bool s_retryCheckpoint;

// Cheap folded checksum for accidental corruption. The slot is also checked
// against the sequence at recovery. A zero-filled slot is never an event.
uint8_t eventCheck(const TraceEvent& e, uint32_t generation) {
  uint32_t x = (e.ms ^ generation) * 0x9e3779b1u;
  x ^= (uint32_t(e.sequence) << 8) | e.module;
  x ^= x >> 16;
  const uint8_t check = uint8_t(x ^ (x >> 8));
  return check ? check : 1;
}

void startTrace(uint32_t generation) {
  s_lastModule = 0xFF;
  s_retryCheckpoint = false;
  s_generation = generation;
  s_nextSequence = 0;
  TraceHeader header = {TRACE_MAGIC, generation, ~generation, ~TRACE_MAGIC};
  // Invalidate the header first. A reset during clearing cannot join two boots.
  uint32_t zeros[HEALTH_OFFSET + 8 - EVENT_OFFSET] = {};
  s_traceReady = ESP.rtcUserMemoryWrite(HEADER_OFFSET, zeros, 4)
    && ESP.rtcUserMemoryWrite(EVENT_OFFSET, zeros, sizeof(zeros))
    && ESP.rtcUserMemoryWrite(HEADER_OFFSET, reinterpret_cast<uint32_t*>(&header), sizeof(header));
}

void recoverTrace(CrashInfo& crash, uint32_t generation) {
  TraceEvent slots[TRACE_COUNT];
  if (!ESP.rtcUserMemoryRead(EVENT_OFFSET, reinterpret_cast<uint32_t*>(slots), sizeof(slots))) {
    crash.traceGap = true;
    return;
  }
  uint16_t newest = 0;
  unsigned valid = 0;
  for (unsigned i = 0; i < TRACE_COUNT; ++i) {
    TraceEvent& e = slots[i];
    if (!e.check && !e.ms && !e.sequence && !e.module) continue;
    if (e.module >= MODULE_COUNT || e.sequence % TRACE_COUNT != i ||
        e.check != eventCheck(e, generation)) {
      e.check = 0;
      crash.traceGap = true;
      continue;
    }
    if (!valid || uint16_t(e.sequence - newest) < 0x8000u) newest = e.sequence;
    ++valid;
  }
  // A ring can span at most 16 consecutive sequence values, even at wrap.
  if (std::any_of(slots, slots + TRACE_COUNT, [newest](const TraceEvent& e) {
        return e.check && uint16_t(newest - e.sequence) >= TRACE_COUNT;
      })) {
    crash.traceGap = true;
    return;
  }
  while (crash.traceCount < valid) {
    const uint16_t expected = newest - crash.traceCount;
    const auto& e = slots[expected % TRACE_COUNT];
    if (!e.check || e.sequence != expected) break;
    crash.trace[crash.traceCount++] = e;
  }
  if (crash.traceCount != valid || (valid < TRACE_COUNT && valid && newest != valid - 1))
    crash.traceGap = true;
  if (crash.traceCount) crash.lastModule = crash.trace[0].module;
}

uint32_t sampleCheck(const HealthSample& sample, uint32_t generation) {
  uint32_t hash = generation ^ TRACE_MAGIC;
  const auto* bytes = reinterpret_cast<const uint8_t*>(&sample);
  for (size_t i = 0; i < sizeof(sample) - 4; ++i)
    hash = (hash ^ bytes[i]) * 16777619u;
  return hash | 1;
}

// Where the loop stack got deepest before a crash, as text for the log and the
// crash report, e.g. "WEB /iSpindel" or "MQTT_PUB". Anything other than a
// letter, digit or one of " /._-" becomes '?' - RTC memory can hold anything
// after a bad crash, and the website rejects the whole report if this has any
// other character in it (STACK_AT in the website's worker/index.js).
void formatStackAt(const CrashRecord& rec, char* out, size_t outSize) {
  char where[STACK_WHERE_LEN];
  // Not strlcpy: that reads the source up to its NUL, and after a bad crash
  // the RTC copy may not have one - so copy the fixed size and terminate it.
  memcpy(where, rec.stackWhere, sizeof(where));
  where[sizeof(where) - 1] = '\0';
  const char* module = (rec.stackModule == 0xFF) ? "setup" : moduleName(rec.stackModule);
  if (where[0] != '\0') {
    snprintf(out, outSize, "%s %s", module, where);
  } else {
    snprintf(out, outSize, "%s", module);
  }
  for (char* c = out; *c != '\0'; c++) {
    if (!isalnum((unsigned char)*c) && strchr(" /._-", *c) == nullptr) *c = '?';
  }
}

} // namespace

CrashInfo g_lastCrash;

const char* checkpointName(uint32_t module) {
  return moduleName(module);
}

// Called from StackProbe.cpp, which is only built with STACK_PROBE defined
// cppcheck-suppress unusedFunction
uint8_t checkpointCurrent() {
  return s_lastModule;
}

// Called from loop() in OurBrewbot.cpp - same cross-file blind spot as
// checkpoint() below.
// cppcheck-suppress unusedFunction
void crashNoteRssi(int32_t rssi) {
  s_lastRssi = rssi;
}

// Called from setup() and onTenMinuteTimer() in OurBrewbot.cpp.
// cppcheck-suppress unusedFunction
void crashNoteLargestBlock(uint32_t bytes) {
  s_lastLargestBlock = bytes;
}

// One bounded sample per five seconds. No allocation, logging, WiFi calls or
// heap walk (see crashNoteLargestBlock in Crash.h).
// cppcheck-suppress unusedFunction
void crashSampleLoop(uint32_t now) {
  if (!s_traceReady) return;
  static bool started = false;
  static uint32_t previous, sampled, longest;
  if (started) {
    const uint32_t interval = now - previous;
    if (interval > longest) longest = interval;
  }
  previous = now;
  if (started && now - sampled < 5000) return;
  started = true;
  sampled = now;
  HealthSample sample = {};
  sample.ms = now;
  sample.uptimeSec = uptimeSeconds();
  sample.heap = ESP.getFreeHeap();
  sample.largest = s_lastLargestBlock;
  sample.maxLoopMs = longest;
  longest = 0;
  uint8_t module;
  const char* where;
  stackLowest(sample.stackFree, module, where);
  sample.rssi = s_lastRssi;
  sample.check = sampleCheck(sample, s_generation);
  // A failed write leaves either an older timestamped sample or an invalid one.
  ESP.rtcUserMemoryWrite(HEALTH_OFFSET, reinterpret_cast<uint32_t*>(&sample), sizeof(sample));
}

// Called from loop() in OurBrewbot.cpp, which cppcheck does not connect to
// this definition - hence the suppression rather than a real removal.
// cppcheck-suppress unusedFunction
void checkpoint(uint8_t module) {
  if (module == s_lastModule && !s_retryCheckpoint) return;
  stackCheck(s_lastModule, nullptr);   // did the subsystem that just ran go deeper?
  s_lastModule = module;
  if (!s_traceReady) {
    CheckpointRecord legacy = {CP_MAGIC, module};
    s_retryCheckpoint = !ESP.rtcUserMemoryWrite(CHECKPOINT_OFFSET,
        reinterpret_cast<uint32_t*>(&legacy), sizeof(legacy));
    return;
  }
  TraceEvent e = {millis(), s_nextSequence++, module, 0};
  e.check = eventCheck(e, s_generation);
  const uint32_t offset = EVENT_OFFSET + 2 * (e.sequence % TRACE_COUNT);
  s_retryCheckpoint = !ESP.rtcUserMemoryWrite(offset, reinterpret_cast<uint32_t*>(&e), sizeof(e));
}

// Called before any subsystem can overwrite the previous boot's evidence.
// cppcheck-suppress unusedFunction
void crashCaptureBoot() {
  memset(&g_lastCrash, 0, sizeof(g_lastCrash));
  g_lastCrash.lastModule = 0xFF;
  const rst_info* ri = ESP.getResetInfoPtr();
  g_lastCrash.resetCode = ri->reason;
  CrashRecord crashRec;
  const bool haveCrash =
    ESP.rtcUserMemoryRead(CRASH_OFFSET, reinterpret_cast<uint32_t*>(&crashRec), sizeof(crashRec))
    && crashRec.magic == CRASH_MAGIC;
  uint32_t zero = 0;
  ESP.rtcUserMemoryWrite(CRASH_OFFSET, &zero, sizeof(zero));
  CheckpointRecord cpRec;
  const bool haveCp =
    ESP.rtcUserMemoryRead(CHECKPOINT_OFFSET, reinterpret_cast<uint32_t*>(&cpRec), sizeof(cpRec))
    && cpRec.magic == CP_MAGIC && cpRec.module < MODULE_COUNT;
  ESP.rtcUserMemoryWrite(CHECKPOINT_OFFSET, &zero, sizeof(zero));
  TraceHeader header = {};
  const bool haveHeader = ESP.rtcUserMemoryRead(HEADER_OFFSET,
    reinterpret_cast<uint32_t*>(&header), sizeof(header))
    && header.magic == TRACE_MAGIC && header.endMagic == ~TRACE_MAGIC
    && header.generation == ~header.inverse;
  // A legacy firmware boot after rollback may leave an older ring intact.
  // A callback before the first checkpoint can also precede startTrace().
  // In that case the RTC header may still belong to the preceding boot.
  if (haveHeader && !haveCp && (!haveCrash || crashRec.lastCheckpoint != 0xFF) &&
      (ri->reason == REASON_WDT_RST || ri->reason == REASON_SOFT_WDT_RST ||
       ri->reason == REASON_EXCEPTION_RST || ri->reason == REASON_SOFT_RESTART)) {
    recoverTrace(g_lastCrash, header.generation);
    // Register dumps already carry the state captured by the callback.
    if (!haveCrash) {
      auto& sample = g_lastCrash.sample;
      g_lastCrash.haveSample = ESP.rtcUserMemoryRead(HEALTH_OFFSET,
          reinterpret_cast<uint32_t*>(&sample), sizeof(sample))
        && sample.check == sampleCheck(sample, header.generation);
    }
  }
#ifdef BASIC_CHECKPOINTS
  s_traceReady = false;
#else
  startTrace(haveHeader ? header.generation + 1 : 1);
#endif
  if (ri->reason != REASON_WDT_RST && ri->reason != REASON_EXCEPTION_RST &&
      ri->reason != REASON_SOFT_WDT_RST && ri->reason != REASON_SOFT_RESTART) return;
  g_lastCrash.valid = haveCrash || ri->reason != REASON_SOFT_RESTART;
  if (haveCrash) {
    const bool haveFirstFault = crashRec.haveFirstFault == 1;
    g_lastCrash.haveRegisters = true;
    // The callback can see a new checkpoint before its RTC write completes.
    g_lastCrash.lastModule    = (uint8_t)crashRec.lastCheckpoint;
    g_lastCrash.reason        = crashRec.reason;
    g_lastCrash.exccause      = crashRec.exccause;
    g_lastCrash.epc1          = crashRec.epc1;
    g_lastCrash.epc2          = crashRec.epc2;
    g_lastCrash.epc3          = crashRec.epc3;
    g_lastCrash.excvaddr      = crashRec.excvaddr;
    g_lastCrash.depc          = crashRec.depc;
    g_lastCrash.sp            = crashRec.stackStart;
    g_lastCrash.spEnd         = crashRec.stackEnd;
    memcpy(g_lastCrash.stack, crashRec.stack, sizeof(g_lastCrash.stack));
    g_lastCrash.stackFree     = crashRec.stackFree;
    formatStackAt(crashRec, g_lastCrash.stackAt, sizeof(g_lastCrash.stackAt));
    g_lastCrash.uptimeSec     = crashRec.uptimeSec;
    g_lastCrash.freeHeap      = crashRec.freeHeap;
    g_lastCrash.rssi          = crashRec.rssi;
    g_lastCrash.haveFirstFault = haveFirstFault;
    if (haveFirstFault) g_lastCrash.firstFault = crashRec.firstFault;
  } else if (haveCp) {
    g_lastCrash.lastModule = cpRec.module;
  }
}

static void logTrace(const CrashInfo& crashRec) {
  if (crashRec.haveSample) {
    const auto& h = crashRec.sample;
    logMsgL(SYSLOG_ERR,
            "DEFERRED [SYS] Sample at %u ms: uptime %u s, heap %u, cached largest %u, stack min %u, max loop %u ms, cached RSSI %d",
            h.ms, h.uptimeSec, h.heap, h.largest, h.stackFree, h.maxLoopMs, (int)h.rssi);
  }
  if (crashRec.traceGap) logMsgL(SYSLOG_ERR, "DEFERRED [SYS] Incomplete RTC trace");
  for (int i = crashRec.traceCount - 1; i >= 0; --i) {
    const auto& e = crashRec.trace[i];
    logMsgL(SYSLOG_ERR, "DEFERRED [SYS] Trace #%u at %u ms: %s",
            (unsigned)e.sequence, e.ms, checkpointName(e.module));
  }
}

// cppcheck-suppress unusedFunction
void crashLogPendingDeferred() {
  const CrashInfo& crashRec = g_lastCrash;
  if (!crashRec.valid && crashRec.resetCode != REASON_SOFT_RESTART) return;
  if (crashRec.haveRegisters) {
    // The existing DEFERRED block already logs exccause/EPC1/EXCVADDR from
    // ESP.getResetInfoPtr(); these lines add the rest of the register frame
    // plus stack + last-known subsystem. `reason` is what the crash handler
    // saw, which can differ from the boot's reset reason: a core panic()/
    // abort() - e.g. a heap-poison hit - is recorded as 254 (software
    // exception) but reboots as an ordinary soft restart.
    logMsgL(SYSLOG_ERR,
            "DEFERRED [SYS] Crash detail: reason=%u EPC2=0x%08x EPC3=0x%08x DEPC=0x%08x last=%s",
            crashRec.reason, crashRec.epc2, crashRec.epc3, crashRec.depc,
            moduleName(crashRec.lastModule));
    logMsgL(SYSLOG_ERR,
            "DEFERRED [SYS] Stack: SP=0x%08x end=0x%08x (%u words follow)",
            crashRec.sp, crashRec.spEnd, (unsigned)STACK_WORDS);
    for (size_t i = 0; i < STACK_WORDS; i += 8) {
      logMsgL(SYSLOG_ERR,
              "DEFERRED [SYS] STACK %02u: %08x %08x %08x %08x %08x %08x %08x %08x",
              (unsigned)i,
              crashRec.stack[i+0], crashRec.stack[i+1], crashRec.stack[i+2], crashRec.stack[i+3],
              crashRec.stack[i+4], crashRec.stack[i+5], crashRec.stack[i+6], crashRec.stack[i+7]);
    }
    // How close the loop stack came to overflowing before the crash
    logMsgL(SYSLOG_ERR,
            "DEFERRED [SYS] Loop stack low: %u bytes left, after %s",
            crashRec.stackFree, crashRec.stackAt);
    logMsgL(SYSLOG_ERR,
            "DEFERRED [SYS] At the crash: uptime %u s, free heap %u bytes, WiFi RSSI %d dBm",
            crashRec.uptimeSec, crashRec.freeHeap, (int)crashRec.rssi);
    // The exception that started it, if FirstFault.cpp caught one - it can
    // differ from the registers above when the crash handling faulted too
    const bool haveFirstFault = (crashRec.haveFirstFault == 1);
    if (haveFirstFault) {
      const FirstFault& ff = crashRec.firstFault;
      logMsgL(SYSLOG_ERR,
              "DEFERRED [SYS] First fault: cause %u at 0x%08x, a0 0x%08x, SP 0x%08x, EXCVADDR 0x%08x, PS 0x%08x",
              ff.cause, ff.epc, ff.a0, ff.sp, ff.excvaddr, ff.ps);
    }
    logTrace(crashRec);
    return;
  }
  // A plain software restart (OTA or /reboot) gets one informational line.
  // Panics with the same reset code have a crash record and take the path above.
  if (crashRec.valid) logTrace(crashRec);
  const uint8_t severity = crashRec.valid ? SYSLOG_ERR : SYSLOG_INFO;
  if (crashRec.lastModule != 0xFF) {
    logMsgL(severity,
            "DEFERRED [SYS] %s: last subsystem = %s (%u)",
            ESP.getResetReason().c_str(), moduleName((unsigned)crashRec.lastModule), (unsigned)crashRec.lastModule);
  } else {
    logMsgL(severity,
            "DEFERRED [SYS] %s: no checkpoint recorded",
            ESP.getResetReason().c_str());
  }

}

// ============================================================
// custom_crash_callback — called from the exception handler
// before reset. Heap is not safe; stick to register-level work.
// ============================================================
// `info` cannot be a pointer to const: this overrides the weak
// custom_crash_callback the ESP8266 core declares, and the signature has to
// match it exactly or the override silently stops being called.
// cppcheck-suppress constParameterPointer
extern "C" void custom_crash_callback(struct rst_info* info,
                                      uint32_t stack,
                                      uint32_t stack_end) {
  CrashRecord rec = {};
  rec.magic          = CRASH_MAGIC;
  rec.reason         = info->reason;
  rec.exccause       = info->exccause;
  rec.epc1           = info->epc1;
  rec.epc2           = info->epc2;
  rec.epc3           = info->epc3;
  rec.excvaddr       = info->excvaddr;
  rec.depc           = info->depc;
  rec.stackStart     = stack;
  rec.stackEnd       = stack_end;
  rec.lastCheckpoint = s_lastModule;

  // Guard against misaligned SP — Xtensa ABI normally guarantees 16-byte alignment
  // but the value passed here at crash time can be unaligned, which would itself
  // trigger an Exception 28 (LoadStoreAlignmentCause) inside the crash handler.
  if (!(stack & 3) && stack < stack_end) {
    const uint32_t* sp = reinterpret_cast<const uint32_t*>(stack);
    size_t available = (stack_end - stack) / sizeof(uint32_t);
    size_t n = available < STACK_WORDS ? available : STACK_WORDS;
    // cppcheck reads `n` as always 0 here and calls the condition constant.
    // It isn't: test_device_rtc reads all 24 words back off real hardware
    // with the pattern the callback copied, and test_native_crash covers the
    // short-stack and inverted-bounds arms.
    // cppcheck-suppress knownConditionTrueFalse
    for (size_t i = 0; i < n; i++) rec.stack[i] = sp[i];
  }

  // The deepest the loop stack got before the crash, and where (StackCheck.cpp).
  // Deliberately NOT checked again here: the SDK's crash printer, the core's
  // crash handler and this callback are all running on the loop stack right
  // now, so a fresh check would count their ~1.3 KB as the program's own use.
  // How deep the crash itself was is already in stackStart.
  uint8_t     stackModule;
  const char* stackWhere;
  stackLowest(rec.stackFree, stackModule, stackWhere);
  rec.stackModule = stackModule;
  strlcpy(rec.stackWhere, stackWhere, sizeof(rec.stackWhere));

  // Plain reads only - nothing here may call into the WiFi driver
  rec.uptimeSec = uptimeSeconds();
  rec.freeHeap  = ESP.getFreeHeap();
  rec.rssi      = s_lastRssi;

  // The first exception, if FirstFault.cpp caught it before the crash path ran
  if (firstFaultGet(rec.firstFault)) rec.haveFirstFault = 1;

  ESP.rtcUserMemoryWrite(CRASH_OFFSET, reinterpret_cast<uint32_t*>(&rec), sizeof(rec));
}
