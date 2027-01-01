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

// Native (host) tests for the post-mortem machinery in OurBrewbot/Crash.cpp:
// the main-loop checkpoint breadcrumb, the DEFERRED crash/checkpoint reporting
// on the next boot, and the exception callback that captures the register
// frame and a stack slice into RTC user memory.
//
// This code only ever runs on the way out of, or back from, a crash - the one
// path that cannot be exercised by hand on a live device. The stakes are also
// asymmetric: a bug in custom_crash_callback faults *inside* the exception
// handler and destroys the very diagnostic it was collecting.
//
// Crash.cpp is #included directly (not linked) so the real, unmodified
// production source is what's under test. That also puts its anonymous
// namespace - CrashRecord, the magics, MODULE_NAMES and s_lastModule - in
// scope, which is what lets the module table below be pinned directly.
//
// test/stubs/Esp.h provides the 512-byte RTC array these records live in.

// Platform headers first, for the low-address reservation explained at
// reserveFakeStack() below. NOMINMAX matters: windows.h otherwise defines
// min/max as macros and breaks the `using std::min` in test/stubs/Arduino.h.
#ifdef _WIN32
  #define WIN32_LEAN_AND_MEAN
  #define NOMINMAX
  #include <windows.h>
#else
  #include <sys/mman.h>
#endif

#include <unity.h>
#include <cstdint>
#include <cstdio>
#include <cstdarg>
#include <cstring>

#include "../../OurBrewbot/Crash.h"
#include "../../OurBrewbot/Log.h"

// ---- millis(), settable per test (the crash record takes its uptime from it) ----
static uint32_t s_millis = 0;
uint32_t millis() { return s_millis; }
void test_setMillis(uint32_t ms) { s_millis = ms; }

// ---- the uptime clock (Uptime.cpp), driven by the same settable millis() ----
uint32_t uptimeSeconds() { return s_millis / 1000; }

// ---- log capture: the DEFERRED lines ARE the observable behaviour ----
#define MAX_LOG_LINES 32
#define MAX_LOG_LEN   256
static char s_logLines[MAX_LOG_LINES][MAX_LOG_LEN];
static int  s_logCount = 0;

static uint8_t s_logLevels[MAX_LOG_LINES];

void logMsgImpl(uint8_t level, PGM_P fmt, ...) {
  if (s_logCount >= MAX_LOG_LINES) return;
  va_list args;
  va_start(args, fmt);
  vsnprintf(s_logLines[s_logCount], MAX_LOG_LEN, fmt, args);
  va_end(args);
  s_logLevels[s_logCount++] = level;
}

static bool logContains(const char* needle) {
  for (int i = 0; i < s_logCount; i++) {
    if (strstr(s_logLines[i], needle)) return true;
  }
  return false;
}

// ---- stack depth check: reads the ESP8266 loop stack, so faked here ----
// stackLowest() hands back whatever the test puts in these.
static uint32_t    s_stubStackFree   = 0;
static uint8_t     s_stubStackModule = 0xFF;
static const char* s_stubStackWhere  = "";
static int         s_stackCheckCalls = 0;

void stackCheck(uint8_t, const char*) { s_stackCheckCalls++; }

void stackLowest(uint32_t& freeBytes, uint8_t& module, const char*& where) {
  freeBytes = s_stubStackFree;
  module    = s_stubStackModule;
  where     = s_stubStackWhere;
}

// The code under test.
// FirstFault.cpp is device-only (it installs a real CPU exception handler),
// so the first fault the crash callback picks up is set by each test.
static bool       s_stubHaveFirstFault = false;
static FirstFault s_stubFirstFault     = {};

bool firstFaultGet(FirstFault& out) {
  if (!s_stubHaveFirstFault) return false;
  out = s_stubFirstFault;
  return true;
}

#include "../../OurBrewbot/Crash.cpp"

// ---- fixture helpers ----

// Stage a crash record in RTC exactly as custom_crash_callback would have
// left it, so the next-boot reporting path can be tested on its own.
static void stageCrashRecord(uint32_t lastCheckpoint, uint32_t magic = CRASH_MAGIC) {
  CrashRecord rec = {};
  rec.magic          = magic;
  rec.reason         = REASON_EXCEPTION_RST;
  rec.exccause       = 28;
  rec.epc1           = 0x40201234;
  rec.epc2           = 0x40205678;
  rec.epc3           = 0x40209ABC;
  rec.depc           = 0x4020DEF0;
  rec.excvaddr       = 0x00000000;
  rec.stackStart     = 0x3FFFFC00;
  rec.stackEnd       = 0x3FFFFD00;
  rec.lastCheckpoint = lastCheckpoint;
  rec.stackFree      = 924;
  rec.stackModule    = CP_WEB;
  strcpy(rec.stackWhere, "/iSpindel");
  rec.uptimeSec      = 7260;
  rec.freeHeap       = 17480;
  rec.rssi           = -63;   // the last field - the one an overlap would hit first
  ESP.rtcUserMemoryWrite(CRASH_OFFSET, reinterpret_cast<uint32_t*>(&rec), sizeof(rec));
}

static CrashRecord readCrashRecord() {
  CrashRecord rec = {};
  ESP.rtcUserMemoryRead(CRASH_OFFSET, reinterpret_cast<uint32_t*>(&rec), sizeof(rec));
  return rec;
}

void setUp(void) {
  espTestClearRtc();
  startTrace(1);
  g_rtcWrites = 0;
  espTestSetResetReason(REASON_DEFAULT_RST);
  s_logCount   = 0;
  s_lastModule = 0xFF;   // the value the firmware boots with
  s_lastRssi   = 0;
  s_lastLargestBlock = 0;
  s_stubHaveFirstFault = false;
  s_stubFirstFault     = FirstFault{};
  s_millis     = 0;
  g_espFreeHeap = 24000;
  memset(&g_lastCrash, 0, sizeof(g_lastCrash));
  s_stubStackFree   = 0;
  s_stubStackModule = 0xFF;
  s_stubStackWhere  = "";
  s_stackCheckCalls = 0;
}

void tearDown(void) {}

// ============================================================
// MODULE TABLE — must stay in lockstep with the CP_* enum
//
// These two live in different files (Crash.h's enum, Crash.cpp's name array)
// with nothing but comment discipline holding them together. Insert an enum
// value in the middle and every post-mortem log silently names the wrong
// subsystem from then on - and those DEFERRED lines are the first thing
// consulted in a crash investigation, so a wrong one sends it off in the
// wrong direction entirely.
// ============================================================

static void test_boot_captures_before_new_checkpoints(void) {
  espTestSetResetReason(REASON_WDT_RST);
  checkpoint(CP_TEMP_REQ_B);
  crashCaptureBoot();
  checkpoint(CP_INIT_WIFI);
  crashLogPendingDeferred();
  TEST_ASSERT_TRUE(logContains("TEMP_REQ_B"));
  crashCaptureBoot();
  TEST_ASSERT_EQUAL_UINT8(CP_INIT_WIFI, g_lastCrash.lastModule);
}

static void test_watchdog_at_each_loop_boundary(void) {
  espTestSetResetReason(REASON_WDT_RST);
  const uint8_t markers[] = {CP_POST_TEMP, CP_LOOP_END, CP_LOOP_START};
  const char* expected[] = {"POST_TEMP", "LOOP_END", "LOOP_START"};
  for (unsigned i = 0; i < 3; ++i) {
    checkpoint(CP_TEMP_REQ_DONE);
    for (unsigned j = 0; j <= i; ++j) checkpoint(markers[j]);
    crashCaptureBoot();
    TEST_ASSERT_EQUAL_STRING(expected[i], checkpointName(g_lastCrash.lastModule));
    TEST_ASSERT_EQUAL_UINT8(i + 2, g_lastCrash.traceCount);
    TEST_ASSERT_EQUAL_UINT8(CP_TEMP_REQ_DONE, g_lastCrash.trace[i + 1].module);
    TEST_ASSERT_FALSE(g_lastCrash.traceGap);
  }
}

static void test_module_table_has_an_entry_for_every_checkpoint_id(void) {
  TEST_ASSERT_EQUAL_UINT32(CP_LOOP_END + 1, MODULE_COUNT);
}

static void test_every_module_name_matches_its_enum_ordinal(void) {
  TEST_ASSERT_EQUAL_STRING("INIT",       moduleName(CP_INIT));
  TEST_ASSERT_EQUAL_STRING("WEB",        moduleName(CP_WEB));
  TEST_ASSERT_EQUAL_STRING("BLE",        moduleName(CP_BLE));
  TEST_ASSERT_EQUAL_STRING("MDNS",       moduleName(CP_MDNS));
  TEST_ASSERT_EQUAL_STRING("MQTT",       moduleName(CP_MQTT));
  TEST_ASSERT_EQUAL_STRING("MQTT_PEND",  moduleName(CP_MQTT_PEND));
  TEST_ASSERT_EQUAL_STRING("HOOK",       moduleName(CP_HOOK));
  TEST_ASSERT_EQUAL_STRING("TEMP_REQ",   moduleName(CP_TEMP_REQ));
  TEST_ASSERT_EQUAL_STRING("TEMP_READ",  moduleName(CP_TEMP_READ));
  TEST_ASSERT_EQUAL_STRING("PROBE_SCAN", moduleName(CP_PROBE_SCAN));
  TEST_ASSERT_EQUAL_STRING("TILT",       moduleName(CP_TILT));
  TEST_ASSERT_EQUAL_STRING("FERM",       moduleName(CP_FERM));
  TEST_ASSERT_EQUAL_STRING("CLOUD",      moduleName(CP_CLOUD));
  TEST_ASSERT_EQUAL_STRING("MQTT_PUB",   moduleName(CP_MQTT_PUB));
  TEST_ASSERT_EQUAL_STRING("TEN_MIN",    moduleName(CP_TEN_MIN));
  TEST_ASSERT_EQUAL_STRING("UPDATE",     moduleName(CP_UPDATE));
  TEST_ASSERT_EQUAL_STRING("CRASH_RPT",  moduleName(CP_CRASH_RPT));
  TEST_ASSERT_EQUAL_STRING("NOTIFY",     moduleName(CP_NOTIFY));
}

static void test_unknown_module_id_degrades_to_a_placeholder(void) {
  TEST_ASSERT_EQUAL_STRING("?", moduleName(MODULE_COUNT));
  TEST_ASSERT_EQUAL_STRING("?", moduleName(0xFF));   // the pre-first-call value
}

// ============================================================
// CHECKPOINT BREADCRUMB
// ============================================================

static void test_health_sample_interval_wrap_and_corruption(void) {
  espTestSetResetReason(REASON_WDT_RST);
  crashNoteRssi(-65);
  crashNoteLargestBlock(9000);
  s_stubStackFree = 512;
  crashSampleLoop(0xfffffff0u);
  crashSampleLoop(0);
  TEST_ASSERT_EQUAL_UINT(1, g_rtcWrites);
  crashSampleLoop(4984);
  TEST_ASSERT_EQUAL_UINT(2, g_rtcWrites);
  crashCaptureBoot();
  TEST_ASSERT_TRUE(g_lastCrash.haveSample);
  TEST_ASSERT_EQUAL_UINT32(4984, g_lastCrash.sample.maxLoopMs);
  TEST_ASSERT_EQUAL_UINT32(512, g_lastCrash.sample.stackFree);
  TEST_ASSERT_EQUAL_UINT32(9000, g_lastCrash.sample.largest);
  TEST_ASSERT_EQUAL_INT(-65, g_lastCrash.sample.rssi);
  crashSampleLoop(9984);
  g_espRtcMem[HEALTH_OFFSET * 4] ^= 1;
  crashCaptureBoot();
  TEST_ASSERT_FALSE(g_lastCrash.haveSample);
}

// Each walk of the heap keeps interrupts off for its whole length, so the
// five-second sample must never start one.
static void test_health_sample_never_walks_the_heap(void) {
  g_espHeapWalks = 0;
  for (uint32_t ms = 0; ms <= 60000; ms += 1000) crashSampleLoop(ms);
  TEST_ASSERT_TRUE(g_rtcWrites >= 12);   // samples were taken
  TEST_ASSERT_EQUAL_UINT(0, g_espHeapWalks);
}

static void test_one_write_per_transition_including_init(void) {
  checkpoint(CP_INIT);
  checkpoint(CP_INIT);
  checkpoint(CP_MQTT);
  TEST_ASSERT_EQUAL_UINT(2, g_rtcWrites);
  espTestSetResetReason(REASON_WDT_RST);
  crashCaptureBoot();
  TEST_ASSERT_EQUAL_UINT8(2, g_lastCrash.traceCount);
  TEST_ASSERT_EQUAL_UINT8(CP_INIT, g_lastCrash.trace[1].module);
  TEST_ASSERT_EQUAL_UINT8(CP_MQTT, g_lastCrash.lastModule);
  TEST_ASSERT_FALSE(g_lastCrash.traceGap);
}

static void test_ring_wrap_preserves_neighbours_and_time_deltas(void) {
  memset(g_espRtcMem + 400, 0xab, 12);
  s_nextSequence = 65520;
  for (unsigned i = 0; i < 24; ++i) {
    s_millis = 0xfffffff0u + i;
    checkpoint(i % 2 ? CP_WEB : CP_MQTT);
  }
  espTestSetResetReason(REASON_WDT_RST);
  crashCaptureBoot();
  TEST_ASSERT_EQUAL_UINT8(16, g_lastCrash.traceCount);
  TEST_ASSERT_FALSE(g_lastCrash.traceGap);
  for (int i = 0; i < 16; ++i) {
    TEST_ASSERT_EQUAL_UINT16(uint16_t(7-i), g_lastCrash.trace[i].sequence);
    TEST_ASSERT_EQUAL_UINT32(i, g_lastCrash.trace[0].ms - g_lastCrash.trace[i].ms);
  }
  for (int i = 400; i < 412; ++i) TEST_ASSERT_EQUAL_HEX8(0xab, g_espRtcMem[i]);
  crashCaptureBoot();
  TEST_ASSERT_EQUAL_UINT8(0, g_lastCrash.traceCount);
}

static void test_torn_event_does_not_bridge_gap(void) {
  espTestSetResetReason(REASON_WDT_RST);
  checkpoint(CP_WEB);
  g_rtcWriteLimit = 4;
  s_millis = 100;
  checkpoint(CP_TEMP_REQ_A);
  checkpoint(CP_TEMP_REQ_A);
  crashCaptureBoot();
  TEST_ASSERT_TRUE(g_lastCrash.traceGap);
  TEST_ASSERT_EQUAL_UINT8(1, g_lastCrash.traceCount);
  TEST_ASSERT_EQUAL_UINT16(2, g_lastCrash.trace[0].sequence);
  TEST_ASSERT_EQUAL_UINT8(CP_TEMP_REQ_A, g_lastCrash.lastModule);
}

static void test_failed_first_write_and_mixed_generations(void) {
  espTestSetResetReason(REASON_WDT_RST);
  g_rtcWriteLimit = 0;
  checkpoint(CP_INIT);
  checkpoint(CP_INIT);
  TEST_ASSERT_EQUAL_UINT(2, g_rtcWrites);
  crashCaptureBoot();
  TEST_ASSERT_TRUE(g_lastCrash.traceGap);
  TEST_ASSERT_EQUAL_UINT8(CP_INIT, g_lastCrash.lastModule);

  TraceEvent stale = {123, 0, CP_WEB, 0};
  stale.check = eventCheck(stale, s_generation - 1);
  ESP.rtcUserMemoryWrite(EVENT_OFFSET, reinterpret_cast<uint32_t*>(&stale), sizeof(stale));
  crashCaptureBoot();
  TEST_ASSERT_TRUE(g_lastCrash.traceGap);
  TEST_ASSERT_EQUAL_UINT8(0xff, g_lastCrash.lastModule);
}

static void test_ambiguous_sequence_is_not_attributed_to_a_bus(void) {
  espTestSetResetReason(REASON_WDT_RST);
  checkpoint(CP_TEMP_REQ_A);
  s_nextSequence = TRACE_COUNT + 1;
  checkpoint(CP_TEMP_REQ_B);
  crashCaptureBoot();
  TEST_ASSERT_TRUE(g_lastCrash.traceGap);
  TEST_ASSERT_EQUAL_UINT8(0, g_lastCrash.traceCount);
  TEST_ASSERT_EQUAL_UINT8(0xff, g_lastCrash.lastModule);
}

static void test_invalid_header_and_legacy_migration(void) {
  espTestSetResetReason(REASON_WDT_RST);
  checkpoint(CP_WEB);
  g_espRtcMem[HEADER_OFFSET * 4] ^= 1;
  crashCaptureBoot();
  TEST_ASSERT_EQUAL_UINT8(0xff, g_lastCrash.lastModule);
  checkpoint(CP_INIT);
  CheckpointRecord old = {CP_MAGIC, CP_TEMP_REQ};
  ESP.rtcUserMemoryWrite(CHECKPOINT_OFFSET, reinterpret_cast<uint32_t*>(&old), sizeof(old));
  crashCaptureBoot();
  TEST_ASSERT_EQUAL_UINT8(CP_TEMP_REQ, g_lastCrash.lastModule);
  TEST_ASSERT_EQUAL_UINT8(0, g_lastCrash.traceCount);
  crashCaptureBoot();
  TEST_ASSERT_EQUAL_UINT8(0xff, g_lastCrash.lastModule);
}

// The two records must not overlap - CHECKPOINT_OFFSET is hand-derived from
// sizeof(CrashRecord) and a static_assert pins it, but this proves it end to
// end: a checkpoint write must not corrupt a crash record already in RTC.
static void test_checkpoint_write_does_not_disturb_the_crash_record(void) {
  stageCrashRecord(CP_WEB);
  checkpoint(CP_FERM);
  CrashRecord rec = readCrashRecord();
  TEST_ASSERT_EQUAL_HEX32(CRASH_MAGIC, rec.magic);
  TEST_ASSERT_EQUAL_HEX32(0x40201234, rec.epc1);
  TEST_ASSERT_EQUAL_INT32(-63, rec.rssi);
}

// ============================================================
// THE UNEXPECTED-RESET GATE
//
// Clean reboots must stay silent or every OTA update and every /reboot fills
// the log with crash-shaped noise.
// ============================================================

static void test_power_on_reset_logs_nothing(void) {
  espTestSetResetReason(REASON_DEFAULT_RST);
  checkpoint(CP_FERM);
  crashCaptureBoot();
  crashLogPendingDeferred();
  TEST_ASSERT_EQUAL_INT(0, s_logCount);
}

static void test_external_reset_logs_nothing(void) {
  espTestSetResetReason(REASON_EXT_SYS_RST);
  checkpoint(CP_FERM);
  crashCaptureBoot();
  crashLogPendingDeferred();
  TEST_ASSERT_EQUAL_INT(0, s_logCount);
}

static void test_deep_sleep_wake_logs_nothing(void) {
  espTestSetResetReason(REASON_DEEP_SLEEP_AWAKE);
  checkpoint(CP_FERM);
  crashCaptureBoot();
  crashLogPendingDeferred();
  TEST_ASSERT_EQUAL_INT(0, s_logCount);
}

static void test_hardware_watchdog_reset_is_reported(void) {
  espTestSetResetReason(REASON_WDT_RST);
  checkpoint(CP_FERM);
  crashCaptureBoot();
  crashLogPendingDeferred();
  TEST_ASSERT_GREATER_THAN_INT(0, s_logCount);
  TEST_ASSERT_TRUE(logContains("Hardware Watchdog"));
  TEST_ASSERT_TRUE(logContains("FERM"));
}

static void test_soft_watchdog_reset_is_reported(void) {
  espTestSetResetReason(REASON_SOFT_WDT_RST);
  checkpoint(CP_MQTT);
  crashCaptureBoot();
  crashLogPendingDeferred();
  TEST_ASSERT_TRUE(logContains("Software Watchdog"));
  TEST_ASSERT_TRUE(logContains("MQTT"));
}

static void test_plain_restart_logs_only_one_info_line(void) {
  espTestSetResetReason(REASON_SOFT_RESTART);
  checkpoint(CP_LOOP_START);
  checkpoint(CP_WEB);
  crashCaptureBoot();
  g_lastCrash.haveSample = true;
  g_lastCrash.traceGap = true;
  crashLogPendingDeferred();
  TEST_ASSERT_FALSE(g_lastCrash.valid);
  TEST_ASSERT_EQUAL_INT(1, s_logCount);
  TEST_ASSERT_EQUAL_UINT8(SYSLOG_INFO, s_logLevels[0]);
  TEST_ASSERT_TRUE(logContains("Software/System restart: last subsystem = WEB"));
}

static void test_plain_restart_without_marker_is_also_informational(void) {
  espTestSetResetReason(REASON_SOFT_RESTART);
  crashCaptureBoot();
  crashLogPendingDeferred();
  TEST_ASSERT_EQUAL_INT(1, s_logCount);
  TEST_ASSERT_EQUAL_UINT8(SYSLOG_INFO, s_logLevels[0]);
  TEST_ASSERT_TRUE(logContains("no checkpoint recorded"));
}

static void test_exception_reset_is_reported(void) {
  espTestSetResetReason(REASON_EXCEPTION_RST);
  checkpoint(CP_TILT);
  crashCaptureBoot();
  crashLogPendingDeferred();
  TEST_ASSERT_GREATER_THAN_INT(0, s_logCount);
}

// ============================================================
// REPORTING: CRASH RECORD, CHECKPOINT-ONLY, AND NEITHER
// ============================================================

static void test_register_crashes_log_history_and_keep_callback_checkpoint(void) {
  const uint32_t resets[] = {REASON_EXCEPTION_RST, REASON_SOFT_RESTART, REASON_SOFT_WDT_RST};
  for (uint32_t reset : resets) {
    s_logCount = 0;
    espTestSetResetReason(reset);
    for (int i = 0; i < TRACE_COUNT; ++i) checkpoint(i % 2 ? CP_WEB : CP_BLE);
    // Simulate a callback that observed the next transition before it was persisted.
    stageCrashRecord(CP_MQTT);
    CrashRecord rec = readCrashRecord();
    rec.reason = reset == REASON_SOFT_RESTART ? 254 : reset;
    ESP.rtcUserMemoryWrite(CRASH_OFFSET, reinterpret_cast<uint32_t*>(&rec), sizeof(rec));
    crashCaptureBoot();
    crashLogPendingDeferred();
    TEST_ASSERT_TRUE(g_lastCrash.haveRegisters);
    TEST_ASSERT_EQUAL_UINT8(CP_MQTT, g_lastCrash.lastModule);
    TEST_ASSERT_EQUAL_UINT8(TRACE_COUNT, g_lastCrash.traceCount);
    TEST_ASSERT_TRUE(logContains("last=MQTT"));
    TEST_ASSERT_TRUE(logContains("Trace #0 at 0 ms: BLE"));
    TEST_ASSERT_TRUE(logContains("Trace #15 at 0 ms: WEB"));
    TEST_ASSERT_FALSE(logContains("last subsystem ="));
  }
}

static void test_register_crash_ignores_history_from_before_rollback_or_init(void) {
  espTestSetResetReason(REASON_EXCEPTION_RST);
  checkpoint(CP_WEB);
  CheckpointRecord old = {CP_MAGIC, CP_TEMP_REQ};
  ESP.rtcUserMemoryWrite(CHECKPOINT_OFFSET, reinterpret_cast<uint32_t*>(&old), sizeof(old));
  stageCrashRecord(CP_FERM);
  crashCaptureBoot();
  TEST_ASSERT_EQUAL_UINT8(CP_FERM, g_lastCrash.lastModule);
  TEST_ASSERT_EQUAL_UINT8(0, g_lastCrash.traceCount);
  checkpoint(CP_BLE);
  stageCrashRecord(0xFF);
  crashCaptureBoot();
  TEST_ASSERT_TRUE(g_lastCrash.haveRegisters);
  TEST_ASSERT_EQUAL_UINT8(0, g_lastCrash.traceCount);
}

static void test_crash_record_reports_the_full_register_frame(void) {
  espTestSetResetReason(REASON_EXCEPTION_RST);
  stageCrashRecord(CP_CLOUD);
  crashCaptureBoot();
  crashLogPendingDeferred();
  TEST_ASSERT_TRUE(logContains("Crash detail"));
  TEST_ASSERT_TRUE(logContains("0x40205678"));   // EPC2
  TEST_ASSERT_TRUE(logContains("0x40209abc"));   // EPC3
  TEST_ASSERT_TRUE(logContains("0x4020def0"));   // DEPC
  TEST_ASSERT_TRUE(logContains("last=CLOUD"));
  TEST_ASSERT_TRUE(logContains("reason=2 "));     // REASON_EXCEPTION_RST
}

// A core panic()/abort() - e.g. a UMM_POISON_CHECK_LITE heap-corruption hit -
// runs the crash callback with reason 254 but reboots as a plain soft
// restart. The detail line must carry the callback's reason, or the panic
// would be indistinguishable from an exception with a blank register frame.
static void test_crash_record_reports_a_panic_reason_after_a_soft_restart(void) {
  espTestSetResetReason(REASON_SOFT_RESTART);
  stageCrashRecord(CP_MQTT_PEND);
  CrashRecord rec = readCrashRecord();
  rec.reason = 254;   // REASON_USER_SWEXCEPTION_RST in core_esp8266_postmortem.cpp
  ESP.rtcUserMemoryWrite(CRASH_OFFSET, reinterpret_cast<uint32_t*>(&rec), sizeof(rec));
  crashCaptureBoot();
  crashLogPendingDeferred();
  TEST_ASSERT_EQUAL_UINT8(SYSLOG_ERR, s_logLevels[0]);
  TEST_ASSERT_TRUE(logContains("Crash detail: reason=254 "));
  TEST_ASSERT_TRUE(logContains("last=MQTT_PEND"));
}

// 24 stack words at 8 per line = 3 STACK lines, after the detail and SP
// header, then the loop stack low and the uptime/heap/RSSI line.
static void test_crash_record_dumps_the_whole_stack_slice(void) {
  espTestSetResetReason(REASON_EXCEPTION_RST);
  stageCrashRecord(CP_FERM);
  crashCaptureBoot();
  crashLogPendingDeferred();
  TEST_ASSERT_TRUE(logContains("STACK 00"));
  TEST_ASSERT_TRUE(logContains("STACK 08"));
  TEST_ASSERT_TRUE(logContains("STACK 16"));
  TEST_ASSERT_EQUAL_INT(7, s_logCount);
}

static void test_crash_record_reports_the_loop_stack_low(void) {
  espTestSetResetReason(REASON_EXCEPTION_RST);
  stageCrashRecord(CP_FERM);
  crashCaptureBoot();
  crashLogPendingDeferred();
  TEST_ASSERT_TRUE(logContains("Loop stack low: 924 bytes left, after WEB /iSpindel"));
}

// 0xFF is the module before the first checkpoint() - i.e. during setup()
static void test_stack_low_during_setup_is_named_setup(void) {
  espTestSetResetReason(REASON_EXCEPTION_RST);
  stageCrashRecord(CP_FERM);
  CrashRecord rec = readCrashRecord();
  rec.stackModule   = 0xFF;
  rec.stackWhere[0] = '\0';
  ESP.rtcUserMemoryWrite(CRASH_OFFSET, reinterpret_cast<uint32_t*>(&rec), sizeof(rec));
  crashCaptureBoot();
  crashLogPendingDeferred();
  TEST_ASSERT_TRUE(logContains("Loop stack low: 924 bytes left, after setup"));
  TEST_ASSERT_EQUAL_STRING("setup", g_lastCrash.stackAt);
}

// After a bad crash the RTC copy of the URL could be anything: no NUL, and
// characters the website would reject (it refuses the whole report then).
// It must come out bounded, with only the characters the website accepts.
static void test_stack_low_from_a_corrupt_record_is_made_safe(void) {
  espTestSetResetReason(REASON_EXCEPTION_RST);
  stageCrashRecord(CP_FERM);
  CrashRecord rec = readCrashRecord();
  memset(rec.stackWhere, 0xFF, sizeof(rec.stackWhere));   // no NUL anywhere
  memcpy(rec.stackWhere, "<b>", 3);                        // printable, but not allowed
  ESP.rtcUserMemoryWrite(CRASH_OFFSET, reinterpret_cast<uint32_t*>(&rec), sizeof(rec));
  crashCaptureBoot();
  crashLogPendingDeferred();
  TEST_ASSERT_EQUAL_STRING("WEB ?b?????????????????????", g_lastCrash.stackAt);   // 23 chars, "b" kept
}

// The magic is cleared once reported, so the same crash isn't re-logged on
// every subsequent boot - RTC survives a reset, and without this the record
// would look fresh forever.
static void test_reported_crash_is_cleared_so_it_is_not_logged_twice(void) {
  espTestSetResetReason(REASON_EXCEPTION_RST);
  stageCrashRecord(CP_FERM);
  crashCaptureBoot();
  crashLogPendingDeferred();
  TEST_ASSERT_TRUE(logContains("Crash detail"));

  s_logCount = 0;
  crashCaptureBoot();
  crashLogPendingDeferred();
  TEST_ASSERT_FALSE(logContains("Crash detail"));
}

// ============================================================
// g_lastCrash - what the crash report (CrashReport.cpp) sends
// ============================================================

static void test_crash_record_is_kept_for_the_crash_report(void) {
  espTestSetResetReason(REASON_EXCEPTION_RST);
  stageCrashRecord(CP_CLOUD);
  crashCaptureBoot();
  crashLogPendingDeferred();
  TEST_ASSERT_TRUE(g_lastCrash.valid);
  TEST_ASSERT_TRUE(g_lastCrash.haveRegisters);
  TEST_ASSERT_EQUAL_UINT8(REASON_EXCEPTION_RST, g_lastCrash.resetCode);
  TEST_ASSERT_EQUAL_UINT8(CP_CLOUD, g_lastCrash.lastModule);
  TEST_ASSERT_EQUAL_HEX32(0x40201234, g_lastCrash.epc1);
  TEST_ASSERT_EQUAL_HEX32(0x4020DEF0, g_lastCrash.depc);
  TEST_ASSERT_EQUAL_HEX32(0x3FFFFC00, g_lastCrash.sp);
  TEST_ASSERT_EQUAL_UINT32(28, g_lastCrash.exccause);
  TEST_ASSERT_EQUAL_UINT32(924, g_lastCrash.stackFree);
  TEST_ASSERT_EQUAL_STRING("WEB /iSpindel", g_lastCrash.stackAt);
  TEST_ASSERT_EQUAL_UINT32(7260, g_lastCrash.uptimeSec);
  TEST_ASSERT_EQUAL_UINT32(17480, g_lastCrash.freeHeap);
  TEST_ASSERT_EQUAL_INT32(-63, g_lastCrash.rssi);
  TEST_ASSERT_TRUE(logContains("At the crash: uptime 7260 s, free heap 17480 bytes, WiFi RSSI -63 dBm"));
}

// A panic (e.g. a heap-check hit) reboots as a soft restart but leaves a record
static void test_panic_after_a_soft_restart_is_kept_for_the_crash_report(void) {
  espTestSetResetReason(REASON_SOFT_RESTART);
  stageCrashRecord(CP_MQTT_PEND);
  crashCaptureBoot();
  crashLogPendingDeferred();
  TEST_ASSERT_TRUE(g_lastCrash.valid);
  TEST_ASSERT_TRUE(g_lastCrash.haveRegisters);
  TEST_ASSERT_EQUAL_UINT8(REASON_SOFT_RESTART, g_lastCrash.resetCode);
}

// The crash handler never runs for a hardware watchdog: only the checkpoint
static void test_hardware_watchdog_is_kept_without_registers(void) {
  espTestSetResetReason(REASON_WDT_RST);
  checkpoint(CP_MDNS);
  crashCaptureBoot();
  crashLogPendingDeferred();
  TEST_ASSERT_TRUE(g_lastCrash.valid);
  TEST_ASSERT_FALSE(g_lastCrash.haveRegisters);
  TEST_ASSERT_EQUAL_UINT8(REASON_WDT_RST, g_lastCrash.resetCode);
  TEST_ASSERT_EQUAL_UINT8(CP_MDNS, g_lastCrash.lastModule);
}

static void test_watchdog_without_a_checkpoint_has_an_unknown_subsystem(void) {
  espTestSetResetReason(REASON_SOFT_WDT_RST);
  crashCaptureBoot();
  crashLogPendingDeferred();
  TEST_ASSERT_TRUE(g_lastCrash.valid);
  TEST_ASSERT_EQUAL_UINT8(0xFF, g_lastCrash.lastModule);
}

// OTA, /reboot and the like: a soft restart with no crash record is never reported
static void test_intentional_restart_is_not_reported(void) {
  espTestSetResetReason(REASON_SOFT_RESTART);
  checkpoint(CP_WEB);
  crashCaptureBoot();
  crashLogPendingDeferred();
  TEST_ASSERT_FALSE(g_lastCrash.valid);
}

static void test_power_on_is_not_reported(void) {
  espTestSetResetReason(REASON_DEFAULT_RST);
  stageCrashRecord(CP_CLOUD);   // even with a leftover record
  crashCaptureBoot();
  crashLogPendingDeferred();
  TEST_ASSERT_FALSE(g_lastCrash.valid);
}

static void test_stale_magic_falls_through_to_the_checkpoint_path(void) {
  espTestSetResetReason(REASON_WDT_RST);
  stageCrashRecord(CP_CLOUD, 0xDEADBEEF);   // wrong magic = no usable record
  checkpoint(CP_PROBE_SCAN);
  crashCaptureBoot();
  crashLogPendingDeferred();
  TEST_ASSERT_FALSE(logContains("Crash detail"));
  TEST_ASSERT_TRUE(logContains("last subsystem = PROBE_SCAN"));
}

// The hardware-watchdog case: the exception callback never ran, so the
// breadcrumb is the only evidence there is.
static void test_checkpoint_only_path_names_the_subsystem_and_its_id(void) {
  espTestSetResetReason(REASON_WDT_RST);
  checkpoint(CP_MDNS);
  crashCaptureBoot();
  crashLogPendingDeferred();
  TEST_ASSERT_TRUE(logContains("last subsystem = MDNS (3)"));
}

static void test_no_records_at_all_still_reports_the_reset_reason(void) {
  espTestSetResetReason(REASON_WDT_RST);
  crashCaptureBoot();
  crashLogPendingDeferred();
  TEST_ASSERT_TRUE(logContains("Hardware Watchdog"));
  TEST_ASSERT_TRUE(logContains("no checkpoint recorded"));
}

// ============================================================
// custom_crash_callback — runs in exception context
// ============================================================

// A stand-in for the crashing task's stack.
//
// custom_crash_callback takes the stack pointer as a uint32_t, which is exact
// on the ESP8266 - every address there fits in 32 bits. The host is 64-bit, so
// an ordinary static buffer (address ~0x00007FF6_xxxxxxxx) cannot survive that
// round trip: truncating it to 32 bits and dereferencing the result reads a
// wild address and faults. The copy loop is therefore only reachable natively
// from memory reserved below the 4 GB line.
//
// The base is the ESP8266's own DRAM stack range, so addresses printed in a
// failure message look like the ones a real crash dump carries.
#define FAKE_STACK_BASE  0x3FFF0000u
#define FAKE_STACK_WORDS 32

static uint32_t* s_fakeStack = nullptr;

static bool reserveFakeStack() {
  if (s_fakeStack) return true;
#ifdef _WIN32
  void* p = VirtualAlloc((LPVOID)(uintptr_t)FAKE_STACK_BASE, 4096,
                         MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
#else
  void* p = mmap((void*)(uintptr_t)FAKE_STACK_BASE, 4096,
                 PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (p == MAP_FAILED) p = nullptr;
#endif
  // On POSIX the address is only a hint, so confirm it really landed low -
  // anywhere above 4 GB and the truncation problem is still present.
  if (p && (uintptr_t)p <= 0xFFFFFFFFu) {
    s_fakeStack = (uint32_t*)p;
    return true;
  }
  return false;
}

// Skip rather than fail if the reservation is refused: an occupied address
// range is an environment problem, not a defect in the code under test.
#define REQUIRE_FAKE_STACK() \
  if (!reserveFakeStack()) TEST_IGNORE_MESSAGE("no free memory below 4GB for a fake stack")

static void fillFakeStack() {
  for (int i = 0; i < FAKE_STACK_WORDS; i++) s_fakeStack[i] = 0xAA000000u + i;
}

static uint32_t fakeStackAddr(int wordOffset) {
  return (uint32_t)(uintptr_t)(s_fakeStack + wordOffset);
}

static rst_info makeInfo() {
  rst_info info = {};
  info.reason   = REASON_EXCEPTION_RST;
  info.exccause = 9;
  info.epc1     = 0x40201111;
  info.epc2     = 0x40202222;
  info.epc3     = 0x40203333;
  info.excvaddr = 0x3FFF0000;
  info.depc     = 0x40204444;
  return info;
}

static void test_callback_captures_the_register_frame_and_checkpoint(void) {
  REQUIRE_FAKE_STACK();
  fillFakeStack();
  checkpoint(CP_TEMP_READ);
  rst_info info = makeInfo();
  custom_crash_callback(&info, fakeStackAddr(0), fakeStackAddr(FAKE_STACK_WORDS));

  CrashRecord rec = readCrashRecord();
  TEST_ASSERT_EQUAL_HEX32(CRASH_MAGIC, rec.magic);
  TEST_ASSERT_EQUAL_UINT32(9, rec.exccause);
  TEST_ASSERT_EQUAL_HEX32(0x40201111, rec.epc1);
  TEST_ASSERT_EQUAL_HEX32(0x40204444, rec.depc);
  TEST_ASSERT_EQUAL_UINT32(CP_TEMP_READ, rec.lastCheckpoint);
}

static void test_callback_captures_the_stack_slice(void) {
  REQUIRE_FAKE_STACK();
  fillFakeStack();
  rst_info info = makeInfo();
  custom_crash_callback(&info, fakeStackAddr(0), fakeStackAddr(FAKE_STACK_WORDS));

  CrashRecord rec = readCrashRecord();
  TEST_ASSERT_EQUAL_HEX32(0xAA000000, rec.stack[0]);
  TEST_ASSERT_EQUAL_HEX32(0xAA000017, rec.stack[STACK_WORDS - 1]);
}

// A misaligned SP would fault on the very first load - an Exception 28 raised
// from inside the exception handler, which loses the diagnostic completely.
// The frame must still be recorded; only the stack slice is skipped.
static void test_misaligned_stack_pointer_skips_the_slice_but_keeps_the_frame(void) {
  REQUIRE_FAKE_STACK();
  fillFakeStack();
  rst_info info = makeInfo();
  custom_crash_callback(&info, fakeStackAddr(0) + 1, fakeStackAddr(FAKE_STACK_WORDS));

  CrashRecord rec = readCrashRecord();
  TEST_ASSERT_EQUAL_HEX32(CRASH_MAGIC, rec.magic);
  TEST_ASSERT_EQUAL_HEX32(0x40201111, rec.epc1);
  TEST_ASSERT_EQUAL_HEX32(0, rec.stack[0]);   // nothing copied
}

static void test_inverted_stack_bounds_skip_the_slice(void) {
  REQUIRE_FAKE_STACK();
  fillFakeStack();
  rst_info info = makeInfo();
  custom_crash_callback(&info, fakeStackAddr(FAKE_STACK_WORDS), fakeStackAddr(0));

  CrashRecord rec = readCrashRecord();
  TEST_ASSERT_EQUAL_HEX32(CRASH_MAGIC, rec.magic);
  TEST_ASSERT_EQUAL_HEX32(0, rec.stack[0]);
}

// Near the top of the stack there may be fewer than STACK_WORDS words left;
// copying the full 24 would read past stack_end into whatever follows.
static void test_short_stack_is_clamped_to_what_is_available(void) {
  REQUIRE_FAKE_STACK();
  fillFakeStack();
  rst_info info = makeInfo();
  custom_crash_callback(&info, fakeStackAddr(0), fakeStackAddr(4));   // only 4 words

  CrashRecord rec = readCrashRecord();
  TEST_ASSERT_EQUAL_HEX32(0xAA000000, rec.stack[0]);
  TEST_ASSERT_EQUAL_HEX32(0xAA000003, rec.stack[3]);
  TEST_ASSERT_EQUAL_HEX32(0, rec.stack[4]);   // untouched, not over-read
}

// The callback saves the lowest point from before the crash and where it was.
// It must NOT check the stack again: the crash handlers are running on the
// loop stack at that moment, and counting them made v0.6.2 crash reports show
// ~1.3 KB less stack than the program had really used.
static void test_callback_captures_the_loop_stack_low(void) {
  REQUIRE_FAKE_STACK();
  fillFakeStack();
  s_stubStackFree   = 1348;
  s_stubStackModule = CP_WEB;
  s_stubStackWhere  = "/fermenters";
  s_stackCheckCalls = 0;
  rst_info info = makeInfo();
  custom_crash_callback(&info, fakeStackAddr(0), fakeStackAddr(FAKE_STACK_WORDS));

  CrashRecord rec = readCrashRecord();
  TEST_ASSERT_EQUAL_INT(0, s_stackCheckCalls);
  TEST_ASSERT_EQUAL_UINT32(1348, rec.stackFree);
  TEST_ASSERT_EQUAL_UINT32(CP_WEB, rec.stackModule);
  TEST_ASSERT_EQUAL_STRING("/fermenters", rec.stackWhere);
}

static void test_callback_captures_uptime_heap_and_the_last_rssi(void) {
  REQUIRE_FAKE_STACK();
  fillFakeStack();
  s_millis      = 7260999;   // 7,260.999 s - whole seconds are kept
  g_espFreeHeap = 17480;
  crashNoteRssi(-71);
  rst_info info = makeInfo();
  custom_crash_callback(&info, fakeStackAddr(0), fakeStackAddr(FAKE_STACK_WORDS));

  CrashRecord rec = readCrashRecord();
  TEST_ASSERT_EQUAL_UINT32(7260, rec.uptimeSec);
  TEST_ASSERT_EQUAL_UINT32(17480, rec.freeHeap);
  TEST_ASSERT_EQUAL_INT32(-71, rec.rssi);
}

// The exception that started the crash, when FirstFault.cpp caught it - the
// register frame can be a second fault inside the SDK's crash handling
static void test_callback_saves_the_first_fault(void) {
  REQUIRE_FAKE_STACK();
  fillFakeStack();
  s_stubHaveFirstFault = true;
  s_stubFirstFault = { 9, 0x40216A42, 0x00000030, 0x4020B182, 0x3FFFFF50, 0x40106196 };
  rst_info info = makeInfo();
  custom_crash_callback(&info, fakeStackAddr(0), fakeStackAddr(FAKE_STACK_WORDS));

  CrashRecord rec = readCrashRecord();
  TEST_ASSERT_EQUAL_UINT32(1, rec.haveFirstFault);
  TEST_ASSERT_EQUAL_UINT32(9, rec.firstFault.cause);
  TEST_ASSERT_EQUAL_HEX32(0x40216A42, rec.firstFault.epc);
  TEST_ASSERT_EQUAL_HEX32(0x00000030, rec.firstFault.ps);
  TEST_ASSERT_EQUAL_HEX32(0x4020B182, rec.firstFault.a0);
  TEST_ASSERT_EQUAL_HEX32(0x3FFFFF50, rec.firstFault.sp);
  TEST_ASSERT_EQUAL_HEX32(0x40106196, rec.firstFault.excvaddr);
}

static void test_callback_without_a_first_fault_leaves_it_out(void) {
  REQUIRE_FAKE_STACK();
  fillFakeStack();
  rst_info info = makeInfo();
  custom_crash_callback(&info, fakeStackAddr(0), fakeStackAddr(FAKE_STACK_WORDS));

  CrashRecord rec = readCrashRecord();
  TEST_ASSERT_EQUAL_UINT32(0, rec.haveFirstFault);
}

// End to end: a first fault saved by the callback is logged and kept for the
// crash report on the next boot
static void test_first_fault_is_logged_and_kept_for_the_crash_report(void) {
  REQUIRE_FAKE_STACK();
  fillFakeStack();
  s_stubHaveFirstFault = true;
  s_stubFirstFault = { 0, 0x40216A42, 0x00000030, 0x4020B182, 0x3FFFFF50, 0 };
  rst_info info = makeInfo();
  custom_crash_callback(&info, fakeStackAddr(0), fakeStackAddr(FAKE_STACK_WORDS));

  espTestSetResetReason(REASON_EXCEPTION_RST);
  s_logCount = 0;
  crashCaptureBoot();
  crashLogPendingDeferred();
  TEST_ASSERT_TRUE(logContains("First fault: cause 0 at 0x40216a42, a0 0x4020b182, SP 0x3fffff50"));
  TEST_ASSERT_TRUE(g_lastCrash.haveFirstFault);
  TEST_ASSERT_EQUAL_HEX32(0x40216A42, g_lastCrash.firstFault.epc);
}

// Before loop() has passed a signal strength in, the record says "unknown"
static void test_callback_records_rssi_as_unknown_until_one_is_noted(void) {
  REQUIRE_FAKE_STACK();
  fillFakeStack();
  rst_info info = makeInfo();
  custom_crash_callback(&info, fakeStackAddr(0), fakeStackAddr(FAKE_STACK_WORDS));

  CrashRecord rec = readCrashRecord();
  TEST_ASSERT_EQUAL_INT32(0, rec.rssi);
}

// End to end: what the callback writes is what the next boot reports.
static void test_callback_output_is_readable_by_the_reporting_path(void) {
  REQUIRE_FAKE_STACK();
  fillFakeStack();
  checkpoint(CP_MQTT_PUB);
  rst_info info = makeInfo();
  custom_crash_callback(&info, fakeStackAddr(0), fakeStackAddr(FAKE_STACK_WORDS));

  espTestSetResetReason(REASON_EXCEPTION_RST);
  s_logCount = 0;
  crashCaptureBoot();
  crashLogPendingDeferred();
  TEST_ASSERT_TRUE(logContains("last=MQTT_PUB"));
  TEST_ASSERT_TRUE(logContains("0x40202222"));   // EPC2 from the callback
  TEST_ASSERT_TRUE(logContains("Loop stack low:"));
}

// ============================================================

int main(int, char**) {
  UNITY_BEGIN();

  RUN_TEST(test_boot_captures_before_new_checkpoints);
  RUN_TEST(test_watchdog_at_each_loop_boundary);
  RUN_TEST(test_module_table_has_an_entry_for_every_checkpoint_id);
  RUN_TEST(test_every_module_name_matches_its_enum_ordinal);
  RUN_TEST(test_unknown_module_id_degrades_to_a_placeholder);

  RUN_TEST(test_health_sample_interval_wrap_and_corruption);
  RUN_TEST(test_health_sample_never_walks_the_heap);
  RUN_TEST(test_one_write_per_transition_including_init);
  RUN_TEST(test_ring_wrap_preserves_neighbours_and_time_deltas);
  RUN_TEST(test_torn_event_does_not_bridge_gap);
  RUN_TEST(test_failed_first_write_and_mixed_generations);
  RUN_TEST(test_ambiguous_sequence_is_not_attributed_to_a_bus);
  RUN_TEST(test_invalid_header_and_legacy_migration);
  RUN_TEST(test_checkpoint_write_does_not_disturb_the_crash_record);

  RUN_TEST(test_power_on_reset_logs_nothing);
  RUN_TEST(test_external_reset_logs_nothing);
  RUN_TEST(test_deep_sleep_wake_logs_nothing);
  RUN_TEST(test_hardware_watchdog_reset_is_reported);
  RUN_TEST(test_soft_watchdog_reset_is_reported);
  RUN_TEST(test_plain_restart_logs_only_one_info_line);
  RUN_TEST(test_plain_restart_without_marker_is_also_informational);
  RUN_TEST(test_exception_reset_is_reported);

  RUN_TEST(test_register_crashes_log_history_and_keep_callback_checkpoint);
  RUN_TEST(test_register_crash_ignores_history_from_before_rollback_or_init);
  RUN_TEST(test_crash_record_reports_the_full_register_frame);
  RUN_TEST(test_crash_record_reports_a_panic_reason_after_a_soft_restart);
  RUN_TEST(test_crash_record_dumps_the_whole_stack_slice);
  RUN_TEST(test_crash_record_reports_the_loop_stack_low);
  RUN_TEST(test_stack_low_during_setup_is_named_setup);
  RUN_TEST(test_stack_low_from_a_corrupt_record_is_made_safe);
  RUN_TEST(test_reported_crash_is_cleared_so_it_is_not_logged_twice);
  RUN_TEST(test_crash_record_is_kept_for_the_crash_report);
  RUN_TEST(test_panic_after_a_soft_restart_is_kept_for_the_crash_report);
  RUN_TEST(test_hardware_watchdog_is_kept_without_registers);
  RUN_TEST(test_watchdog_without_a_checkpoint_has_an_unknown_subsystem);
  RUN_TEST(test_intentional_restart_is_not_reported);
  RUN_TEST(test_power_on_is_not_reported);
  RUN_TEST(test_stale_magic_falls_through_to_the_checkpoint_path);
  RUN_TEST(test_checkpoint_only_path_names_the_subsystem_and_its_id);
  RUN_TEST(test_no_records_at_all_still_reports_the_reset_reason);

  RUN_TEST(test_callback_captures_the_register_frame_and_checkpoint);
  RUN_TEST(test_callback_captures_the_stack_slice);
  RUN_TEST(test_misaligned_stack_pointer_skips_the_slice_but_keeps_the_frame);
  RUN_TEST(test_inverted_stack_bounds_skip_the_slice);
  RUN_TEST(test_short_stack_is_clamped_to_what_is_available);
  RUN_TEST(test_callback_captures_the_loop_stack_low);
  RUN_TEST(test_callback_captures_uptime_heap_and_the_last_rssi);
  RUN_TEST(test_callback_records_rssi_as_unknown_until_one_is_noted);
  RUN_TEST(test_callback_saves_the_first_fault);
  RUN_TEST(test_callback_without_a_first_fault_leaves_it_out);
  RUN_TEST(test_first_fault_is_logged_and_kept_for_the_crash_report);
  RUN_TEST(test_callback_output_is_readable_by_the_reporting_path);

  return UNITY_END();
}
