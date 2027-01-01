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

#pragma once
/*
 * Crash.h — Persist exception detail + last-known subsystem across reboot.
 *
 * Two complementary post-mortem mechanisms:
 *
 *  1. Exception trap (cause 2 / REASON_EXCEPTION_RST). The ESP8266 Arduino
 *     core invokes `custom_crash_callback` from the exception handler before
 *     resetting. Crash.cpp captures the saved register frame plus a slice of
 *     the stack into RTC user memory.
 *
 *  2. Hardware-watchdog trap (cause 1 / REASON_WDT_RST). The exception
 *     callback does NOT fire for hw-watchdog resets — the chip just resets
 *     when the loop fails to service the WDT for ~6s. To recover *some*
 *     post-mortem info, checkpoint() records recent transitions in RTC memory.
 *
 * Both records are mirrored via the standard DEFERRED syslog path by
 * crashLogPendingDeferred(), gated on an unexpected reset reason so clean
 * power/software reboots stay quiet.
 *
 * Decode stack words offline with:
 *   xtensa-lx106-elf-addr2line -e firmware.elf -pfiaC <addr>...
 * passing any STACK value in the code range 0x40100000-0x40300000.
 */

#include <stdint.h>
#include "FirstFault.h"

// Subsystem IDs for the main-loop checkpoint breadcrumb. New entries MUST
// be appended (existing values are persisted in RTC across a reset and
// referenced by post-mortem logs). Keep the website Worker TRACE_NAMES in sync.
enum : uint8_t {
  CP_INIT       = 0,
  CP_WEB        = 1,
  CP_BLE        = 2,
  CP_MDNS       = 3,
  CP_MQTT       = 4,
  CP_MQTT_PEND  = 5,
  CP_HOOK       = 6,
  CP_TEMP_REQ   = 7,
  CP_TEMP_READ  = 8,
  CP_PROBE_SCAN = 9,
  CP_TILT       = 10,
  CP_FERM       = 11,
  CP_CLOUD      = 12,
  CP_MQTT_PUB   = 13,
  CP_TEN_MIN    = 14,
  CP_UPDATE     = 15,
  CP_CRASH_RPT  = 16,
  CP_NOTIFY     = 17,
  CP_INIT_FS, CP_INIT_CONFIG, CP_INIT_PROBES, CP_INIT_READ,
  CP_INIT_BLE, CP_INIT_WIFI, CP_INIT_WEB, CP_INIT_MQTT,
  CP_TEMP_REQ_A, CP_TEMP_REQ_B, CP_TEMP_REQ_DONE,
  CP_LOOP_START, CP_POST_TEMP, CP_LOOP_END,
};

#define CRASH_STACK_WORDS 24   // stack words captured by the crash handler

constexpr uint8_t TRACE_COUNT = 16;
struct TraceEvent {
  uint32_t ms;
  uint16_t sequence;
  uint8_t module;
  uint8_t check;
};

struct HealthSample {
  uint32_t ms, uptimeSec, heap, largest, stackFree, maxLoopMs;
  int32_t rssi;
  uint32_t check;
};

// A crash found at boot, kept for the crash report upload (CrashReport.cpp).
// Filled in by crashCaptureBoot(). `valid` stays false after a normal
// boot or an intentional restart (OTA, /reboot), so only real faults are sent.
struct CrashInfo {
  HealthSample sample;
  bool haveSample;
  TraceEvent trace[TRACE_COUNT];  // newest first, contiguous suffix only
  uint8_t traceCount;
  bool traceGap;                  // missing, corrupt or ambiguous evidence
  bool     valid;
  bool     haveRegisters;   // false when no exception frame was recovered
  uint8_t  resetCode;       // the boot's reset reason (REASON_*)
  uint8_t  lastModule;      // last observed CP_* marker, 0xFF if unknown
  uint32_t reason;          // what the crash handler saw (254 = panic / heap-check hit)
  uint32_t exccause;
  uint32_t epc1, epc2, epc3, excvaddr, depc;
  uint32_t sp, spEnd;
  uint32_t stack[CRASH_STACK_WORDS];
  uint32_t stackFree;        // least loop stack left before the crash, in bytes
  char     stackAt[40];      // where that happened, e.g. "WEB /iSpindel"
  uint32_t uptimeSec;        // how long the device had been running, in seconds
  uint32_t freeHeap;         // free heap at the moment of the crash, in bytes
  int32_t  rssi;             // WiFi signal in dBm shortly before the crash, 0 if unknown
  bool       haveFirstFault; // firstFault is filled in (see FirstFault.h)
  FirstFault firstFault;     // the CPU exception that started the crash
};

extern CrashInfo g_lastCrash;

// Remember the WiFi signal strength for the crash record. The crash handler
// can't safely ask the WiFi driver itself, so loop() hands it over once a
// minute. Pass 0 when not connected.
void crashNoteRssi(int32_t rssi);

// Remember the largest free heap block for the health sample. Finding it means
// walking the whole heap with interrupts off, which can upset the WiFi driver,
// so it is measured at the end of setup() and then with the ten-minute
// [HEALTH] line - never for each sample.
void crashNoteLargestBlock(uint32_t bytes);

// Pass the existing loop start time. The interval includes SDK work between passes.
void crashSampleLoop(uint32_t now);

// Mark `module` as the currently-running subsystem. Cheap: skips the RTC
// write when the module hasn't changed since the previous call. Call before
// each subsystem invocation in loop().
void checkpoint(uint8_t module);

// Name of a checkpoint id, e.g. "MQTT_PEND" - "?" if unknown.
const char* checkpointName(uint32_t module);

// The CP_* id last passed to checkpoint() - the subsystem running now.
uint8_t checkpointCurrent();

// Consume previous evidence before the first checkpoint of this boot.
void crashCaptureBoot();
// Log the captured copy once syslog is available.
void crashLogPendingDeferred();
