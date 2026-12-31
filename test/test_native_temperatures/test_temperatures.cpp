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

// Native (host) tests for OurBrewbot/Temperatures.cpp: the DS18B20 probe
// stack (address encoding, bus scanning, duplicate cleanup, the two-phase
// poll) and the beer/ambient/control priority chains and unit conversions.
//
// Temperatures.cpp is #included directly (not linked) so the real,
// unmodified production source is what's under test - see test/stubs/ for
// the minimal Arduino-core stand-ins, and below for the storage the rest of
// the firmware would normally provide.
//
// The probe half of this file only became reachable once
// test/stubs/DallasTemperature.h gained a scripted device table; before
// that, getDeviceCount() was hardcoded to 0 and getTempC() to -127, so
// scanBuses(), readTempResults() and periodicProbeScan()
// compiled without ever executing a meaningful line. Everything they do -
// registering probes, renaming them when they move bus, upgrading addresses
// persisted in a truncated form, falling back to the other bus, retrying a
// first failed read, counting failures to the inactive threshold - mutates
// config that then gets written to flash, so a silent bug there is
// persistent rather than transient.

#include <unity.h>
#include <cstdint>

#include "../../OurBrewbot/Config.h"

// ---- storage Config.h declares extern, normally defined in Config.cpp ----
ProbeConfig      g_probes[MAX_PROBES];
TiltConfig       g_tilts[MAX_TILTS];
iSpindelConfig   g_iSpindels[MAX_ISPINDELS];
GlobalConfig     g_globalConfig;
bool g_fermenterDebugMode = false;
FermenterDebugOverride g_fermenterDebugOverrides[MAX_FERMENTERS];

// ---- millis(), settable per test (temperaturesLoop() is timed by it) ----
static uint32_t s_millis = 0;
uint32_t millis() { return s_millis; }
void test_setMillis(uint32_t ms) { s_millis = ms; }

// temperaturesLoop() drops a checkpoint for each phase (Crash.cpp isn't
// compiled here)
static uint8_t events[3];
static unsigned eventCount;
void checkpoint(uint8_t id) {
  if (eventCount < 3) events[eventCount++] = id;
}

// ---- the uptime clock (Uptime.cpp), driven by the same settable millis() ----
uint32_t uptimeSeconds() { return s_millis / 1000; }
uint32_t uptimeSince(uint32_t stamp) { uint32_t now = uptimeSeconds(); return (now > stamp) ? now - stamp : 0; }

// ---- no-op stubs ----
// Warnings are counted so the probe-failure tests can check how often a
// missing probe is reported
static int s_warnings = 0;
void logMsgImpl(uint8_t level, PGM_P, ...) { if (level == 4 /* SYSLOG_WARNING */) s_warnings++; }

// A call counter rather than a no-op: periodicProbeScan() is supposed to
// write to flash only when the scan actually changed something, and no
// value assertion would ever notice a save on every single pass.
static int s_saveProbeConfigCalls = 0;
bool saveProbeConfig() { s_saveProbeConfigCalls++; return true; }

// The functions under test, plus everything else in Temperatures.cpp.
#include <NotifyStub.h>   // records what Temperatures.cpp reports to the notifications
#include "../../OurBrewbot/Temperatures.cpp"

// ---- test fixture ----

static const uint8_t F = 0;  // fermenter index used by every test

// Real DS18B20 addresses always start 0x28 (the DS18B20 family code). B is A
// with a different serial; C is a different family byte layout entirely.
static const char* const ADDR_A = "28ff641f8b2c0011";
static const char* const ADDR_B = "28ff641f8b2c0022";
static const char* const ADDR_C = "28aabbccddee0033";

// Mirrors initDefaultProbeConfig() in Config.cpp, which is the state the
// firmware boots into. Deliberately NOT ProbeConfig{}: that zeroes function
// and fermenter, and 0 is not the "unassigned" marker - PROBE_UNASSIGNED is
// 99. cleanupDuplicateProbes() branches on exactly that comparison, so a
// zero-initialised fixture would make every slot look assigned.
static void resetProbesToDefaults() {
  for (int i = 0; i < MAX_PROBES; i++) {
    g_probes[i] = ProbeConfig{};
    strlcpy(g_probes[i].probeName, "Probe", sizeof(g_probes[i].probeName));
    g_probes[i].address[0] = '\0';
    g_probes[i].function   = PROBE_UNASSIGNED;
    g_probes[i].fermenter  = PROBE_UNASSIGNED;
    g_probes[i].temperature    = TEMP_NONE;   // no reading until read
    g_probes[i].rawTemperature = TEMP_NONE;
    g_probes[i].busId      = 0;   // 0 = never seen on a scan
    g_probes[i].failCount  = 0;
  }
}

// Put a known probe in a slot as though a previous scan had registered it.
static void configureProbe(int slot, const char* addr, const char* name, uint8_t busId) {
  strlcpy(g_probes[slot].address, addr, sizeof(g_probes[slot].address));
  strlcpy(g_probes[slot].probeName, name, sizeof(g_probes[slot].probeName));
  g_probes[slot].busId = busId;
}

void setUp(void) {
  eventCount = 0;
  resetProbesToDefaults();
  for (int i = 0; i < MAX_TILTS; i++)     g_tilts[i]     = TiltConfig{};
  for (int i = 0; i < MAX_ISPINDELS; i++) g_iSpindels[i] = iSpindelConfig{};
  g_fermenterDebugMode = false;
  for (int i = 0; i < MAX_FERMENTERS; i++) g_fermenterDebugOverrides[i] = FermenterDebugOverride{};
  g_globalConfig = GlobalConfig{};
  g_globalConfig.resolution = 11;   // Config.cpp's default

  g_sensors1.testReset();
  g_sensors2.testReset();
  s_saveProbeConfigCalls = 0;
  notifyStubReset();
}

void tearDown(void) {}

// ============================================================
// ADDRESS UTILITIES
// ============================================================

void test_addressToString_formats_all_eight_bytes_lowercase(void) {
  DeviceAddress addr = {0x28, 0xff, 0x64, 0x1f, 0x8b, 0x2c, 0x00, 0x11};
  TEST_ASSERT_EQUAL_STRING(ADDR_A, addressToString(addr).c_str());
}

void test_addressToString_zero_pads_each_byte(void) {
  // A byte below 0x10 must still occupy two characters, or the string
  // shortens and stops matching the persisted address.
  DeviceAddress addr = {0x28, 0x08, 0x00, 0x0a, 0x00, 0x00, 0x00, 0x01};
  TEST_ASSERT_EQUAL_STRING("2808000a00000001", addressToString(addr).c_str());
}

void test_stringToAddress_round_trips(void) {
  DeviceAddress addr;
  TEST_ASSERT_TRUE(stringToAddress(ADDR_A, addr));
  TEST_ASSERT_EQUAL_STRING(ADDR_A, addressToString(addr).c_str());
}

void test_stringToAddress_decodes_the_expected_bytes(void) {
  DeviceAddress addr;
  TEST_ASSERT_TRUE(stringToAddress("28ff641f8b2c0011", addr));
  TEST_ASSERT_EQUAL_UINT8(0x28, addr[0]);
  TEST_ASSERT_EQUAL_UINT8(0xff, addr[1]);
  TEST_ASSERT_EQUAL_UINT8(0x8b, addr[4]);
  TEST_ASSERT_EQUAL_UINT8(0x11, addr[7]);
}

void test_stringToAddress_accepts_uppercase(void) {
  DeviceAddress upper, lower;
  TEST_ASSERT_TRUE(stringToAddress("28FF641F8B2C0011", upper));
  TEST_ASSERT_TRUE(stringToAddress(ADDR_A, lower));
  TEST_ASSERT_EQUAL_UINT8_ARRAY(lower, upper, 8);
}

void test_stringToAddress_rejects_null(void) {
  DeviceAddress addr;
  TEST_ASSERT_FALSE(stringToAddress(nullptr, addr));
}

void test_stringToAddress_rejects_a_truncated_address(void) {
  // The 15-character form is exactly what the old firmware persisted, and
  // scanBuses() upgrades it rather than reading it - see the upgrade test.
  DeviceAddress addr;
  TEST_ASSERT_FALSE(stringToAddress("28ff641f8b2c001", addr));
}

void test_stringToAddress_ignores_trailing_characters(void) {
  DeviceAddress withTail, plain;
  TEST_ASSERT_TRUE(stringToAddress("28ff641f8b2c0011ZZZZ", withTail));
  TEST_ASSERT_TRUE(stringToAddress(ADDR_A, plain));
  TEST_ASSERT_EQUAL_UINT8_ARRAY(plain, withTail, 8);
}

// ============================================================
// scanBuses
// ============================================================

void test_scanBuses_reports_no_change_with_no_probes(void) {
  TEST_ASSERT_FALSE(scanBuses());
  TEST_ASSERT_EQUAL_STRING("", g_probes[0].address);
}

void test_scanBuses_begins_both_buses(void) {
  scanBuses();
  TEST_ASSERT_EQUAL_INT(1, g_sensors1.testBeginCount());
  TEST_ASSERT_EQUAL_INT(1, g_sensors2.testBeginCount());
}

void test_scanBuses_registers_a_new_probe_on_bus1(void) {
  g_sensors1.testAddDevice(ADDR_A, 20.0f);

  TEST_ASSERT_TRUE(scanBuses());
  TEST_ASSERT_EQUAL_STRING(ADDR_A, g_probes[0].address);
  TEST_ASSERT_EQUAL_STRING("Probe Bus1-1", g_probes[0].probeName);
  TEST_ASSERT_EQUAL_UINT8(1, g_probes[0].busId);
}

void test_scanBuses_leaves_a_new_probe_unassigned(void) {
  // A newly discovered probe must not start controlling anything.
  g_sensors1.testAddDevice(ADDR_A, 20.0f);
  scanBuses();
  TEST_ASSERT_EQUAL_UINT8(PROBE_UNASSIGNED, g_probes[0].function);
  TEST_ASSERT_EQUAL_UINT8(PROBE_UNASSIGNED, g_probes[0].fermenter);
}

void test_scanBuses_names_probes_by_position(void) {
  g_sensors1.testAddDevice(ADDR_A, 20.0f);
  g_sensors1.testAddDevice(ADDR_B, 21.0f);

  scanBuses();
  TEST_ASSERT_EQUAL_STRING("Probe Bus1-1", g_probes[0].probeName);
  TEST_ASSERT_EQUAL_STRING("Probe Bus1-2", g_probes[1].probeName);
}

void test_scanBuses_names_and_tags_bus2_probes_separately(void) {
  g_sensors2.testAddDevice(ADDR_C, 5.0f);

  TEST_ASSERT_TRUE(scanBuses());
  TEST_ASSERT_EQUAL_STRING(ADDR_C, g_probes[0].address);
  TEST_ASSERT_EQUAL_STRING("Probe Bus2-1", g_probes[0].probeName);
  TEST_ASSERT_EQUAL_UINT8(2, g_probes[0].busId);
}

void test_scanBuses_registers_both_buses_in_one_pass(void) {
  g_sensors1.testAddDevice(ADDR_A, 20.0f);
  g_sensors1.testAddDevice(ADDR_B, 21.0f);
  g_sensors2.testAddDevice(ADDR_C, 5.0f);

  TEST_ASSERT_TRUE(scanBuses());
  TEST_ASSERT_EQUAL_STRING(ADDR_A, g_probes[0].address);
  TEST_ASSERT_EQUAL_STRING(ADDR_B, g_probes[1].address);
  TEST_ASSERT_EQUAL_STRING(ADDR_C, g_probes[2].address);
  TEST_ASSERT_EQUAL_UINT8(2, g_probes[2].busId);
}

void test_scanBuses_reports_no_change_for_an_unchanged_probe(void) {
  // Already registered under the name this position produces - a rescan must
  // not report a change, or every scan would rewrite flash.
  configureProbe(0, ADDR_A, "Probe Bus1-1", 1);
  g_sensors1.testAddDevice(ADDR_A, 20.0f);

  TEST_ASSERT_FALSE(scanBuses());
  TEST_ASSERT_EQUAL_INT(1, g_probes[0].busId);
}

void test_scanBuses_renames_and_retags_a_probe_moved_to_the_other_bus(void) {
  configureProbe(0, ADDR_A, "Probe Bus1-1", 1);
  g_sensors2.testAddDevice(ADDR_A, 20.0f);   // same probe, now on bus 2

  TEST_ASSERT_TRUE(scanBuses());
  TEST_ASSERT_EQUAL_STRING("Probe Bus2-1", g_probes[0].probeName);
  TEST_ASSERT_EQUAL_UINT8(2, g_probes[0].busId);
}

void test_scanBuses_keeps_the_assignment_when_it_renames(void) {
  // Moving a probe between jacks must not silently unassign it from its
  // fermenter - only the positional name changes.
  configureProbe(0, ADDR_A, "Probe Bus1-1", 1);
  g_probes[0].function  = PROBE_FN_BEER;
  g_probes[0].fermenter = F;
  g_sensors2.testAddDevice(ADDR_A, 20.0f);

  scanBuses();
  TEST_ASSERT_EQUAL_UINT8(PROBE_FN_BEER, g_probes[0].function);
  TEST_ASSERT_EQUAL_UINT8(F, g_probes[0].fermenter);
}

void test_scanBuses_upgrades_a_truncated_address(void) {
  // Older firmware persisted a 15-character address. The scan recognises it
  // as a prefix of the real one and rewrites it in full.
  configureProbe(0, "28ff641f8b2c001", "Probe Bus1-1", 1);
  g_sensors1.testAddDevice(ADDR_A, 20.0f);

  TEST_ASSERT_TRUE(scanBuses());
  TEST_ASSERT_EQUAL_STRING(ADDR_A, g_probes[0].address);
}

void test_scanBuses_upgrade_keeps_the_assignment(void) {
  configureProbe(0, "28ff641f8b2c001", "Probe Bus1-1", 1);
  g_probes[0].function   = PROBE_FN_AMBIENT;
  g_probes[0].fermenter  = F;
  g_probes[0].tempAdjust = 0.4f;
  g_sensors1.testAddDevice(ADDR_A, 20.0f);

  scanBuses();
  TEST_ASSERT_EQUAL_UINT8(PROBE_FN_AMBIENT, g_probes[0].function);
  TEST_ASSERT_EQUAL_UINT8(F, g_probes[0].fermenter);
  TEST_ASSERT_EQUAL_FLOAT(0.4f, g_probes[0].tempAdjust);
}

void test_scanBuses_does_not_register_a_second_copy_after_an_upgrade(void) {
  configureProbe(0, "28ff641f8b2c001", "Probe Bus1-1", 1);
  g_sensors1.testAddDevice(ADDR_A, 20.0f);

  scanBuses();
  TEST_ASSERT_EQUAL_STRING("", g_probes[1].address);
}

// The desk controller's two probes, as the original MyBrewbot firmware saved
// them (no leading zero on each byte) and as they really are
static const char* const ORIG_ADDR_BEER    = "28805555a0080";
static const char* const REAL_ADDR_BEER    = "288055550a000080";
static const char* const ORIG_ADDR_AMBIENT = "28ce2555a008b";
static const char* const REAL_ADDR_AMBIENT = "28ce25550a00008b";

void test_isUnpaddedAddress_matches_the_original_firmwares_form(void) {
  DeviceAddress addr;
  stringToAddress(REAL_ADDR_BEER, addr);
  TEST_ASSERT_TRUE(isUnpaddedAddress(ORIG_ADDR_BEER, addr));
  stringToAddress(REAL_ADDR_AMBIENT, addr);
  TEST_ASSERT_TRUE(isUnpaddedAddress(ORIG_ADDR_AMBIENT, addr));
}

void test_isUnpaddedAddress_rejects_another_probe(void) {
  DeviceAddress addr;
  stringToAddress(REAL_ADDR_AMBIENT, addr);
  TEST_ASSERT_FALSE(isUnpaddedAddress(ORIG_ADDR_BEER, addr));
}

void test_isUnpaddedAddress_rejects_a_full_address(void) {
  // A full address is matched as it is, not by this rule
  DeviceAddress addr;
  stringToAddress(ADDR_A, addr);
  TEST_ASSERT_FALSE(isUnpaddedAddress(ADDR_A, addr));
}

void test_scanBuses_upgrades_an_original_firmware_address(void) {
  // A zero byte before the end breaks the "starts with" rule above, which is
  // why the original's probes used to be registered again as new probes
  configureProbe(0, ORIG_ADDR_BEER, "Beer Temp", 1);
  g_probes[0].function  = PROBE_FN_BEER;
  g_probes[0].fermenter = 0;
  g_sensors1.testAddDevice(REAL_ADDR_BEER, 20.0f);

  TEST_ASSERT_TRUE(scanBuses());
  TEST_ASSERT_EQUAL_STRING(REAL_ADDR_BEER, g_probes[0].address);
  TEST_ASSERT_EQUAL_UINT8(PROBE_FN_BEER, g_probes[0].function);
  TEST_ASSERT_EQUAL_STRING("", g_probes[1].address);   // not registered again
}

void test_scanBuses_ignores_probes_beyond_the_slot_limit(void) {
  // Every slot already taken by a probe that isn't on either bus, so the new
  // one has nowhere to go. It must be dropped, not written past the array.
  for (int i = 0; i < MAX_PROBES; i++) {
    char addr[20];
    snprintf(addr, sizeof(addr), "28000000000000%02x", i + 1);
    configureProbe(i, addr, "Probe", 1);
  }
  g_sensors1.testAddDevice(ADDR_A, 20.0f);

  TEST_ASSERT_FALSE(scanBuses());
  for (int i = 0; i < MAX_PROBES; i++) {
    TEST_ASSERT_FALSE(strcasecmp(g_probes[i].address, ADDR_A) == 0);
  }
}

// ============================================================
// requestTempConversion - phase 1 of the async poll
// ============================================================

void test_requestTempConversion_requests_on_both_buses(void) {
  requestTempConversion();
  TEST_ASSERT_EQUAL_UINT(3, eventCount);
  TEST_ASSERT_EQUAL_UINT8(CP_TEMP_REQ_A, events[0]);
  TEST_ASSERT_EQUAL_UINT8(CP_TEMP_REQ_B, events[1]);
  TEST_ASSERT_EQUAL_UINT8(CP_TEMP_REQ_DONE, events[2]);
  TEST_ASSERT_EQUAL_INT(1, g_sensors1.testRequestCount());
  TEST_ASSERT_EQUAL_INT(1, g_sensors2.testRequestCount());
}

void test_requestTempConversion_does_not_block(void) {
  // The whole point of the two-phase split: loop() must not stall for the
  // ~750 ms conversion. A blocking request here would stall every cycle.
  requestTempConversion();
  TEST_ASSERT_FALSE(g_sensors1.testLastRequestBlocking());
  TEST_ASSERT_FALSE(g_sensors2.testLastRequestBlocking());
}

// ============================================================
// readTempResults - phase 2 of the async poll
// ============================================================

void test_readTempResults_stores_the_reading(void) {
  configureProbe(0, ADDR_A, "Probe Bus1-1", 1);
  g_sensors1.testAddDevice(ADDR_A, 20.5f);

  readTempResults();
  TEST_ASSERT_EQUAL_FLOAT(20.5f, g_probes[0].rawTemperature);
  TEST_ASSERT_EQUAL_FLOAT(20.5f, g_probes[0].temperature);
}

void test_readTempResults_applies_the_calibration_offset(void) {
  // rawTemperature is what the probe said; temperature is what the firmware
  // acts on. The offset must land on one and not the other.
  configureProbe(0, ADDR_A, "Probe Bus1-1", 1);
  g_probes[0].tempAdjust = -0.7f;
  g_sensors1.testAddDevice(ADDR_A, 20.0f);

  readTempResults();
  TEST_ASSERT_EQUAL_FLOAT(20.0f, g_probes[0].rawTemperature);
  TEST_ASSERT_EQUAL_FLOAT(19.3f, g_probes[0].temperature);
}

void test_readTempResults_skips_empty_slots(void) {
  g_sensors1.testAddDevice(ADDR_A, 20.5f);
  readTempResults();
  TEST_ASSERT_EQUAL_INT(0, g_sensors1.testReadCount());
}

void test_readTempResults_skips_an_unparseable_address(void) {
  configureProbe(0, "28ff64", "Probe Bus1-1", 1);
  g_sensors1.testAddDevice(ADDR_A, 20.5f);

  readTempResults();
  TEST_ASSERT_EQUAL_INT(0, g_sensors1.testReadCount());
  TEST_ASSERT_EQUAL_UINT8(0, g_probes[0].failCount);
}

void test_readTempResults_reads_a_bus2_probe_from_bus2(void) {
  configureProbe(0, ADDR_C, "Probe Bus2-1", 2);
  g_sensors2.testAddDevice(ADDR_C, 5.0f);

  readTempResults();
  TEST_ASSERT_EQUAL_FLOAT(5.0f, g_probes[0].temperature);
  TEST_ASSERT_EQUAL_INT(0, g_sensors1.testReadCount());
}

void test_readTempResults_falls_back_to_bus2_when_never_scanned(void) {
  // busId 0 means no scan has placed this probe yet - the read has to try
  // both buses rather than assume bus 1.
  configureProbe(0, ADDR_C, "Probe", 0);
  g_sensors2.testAddDevice(ADDR_C, 5.0f);

  readTempResults();
  TEST_ASSERT_EQUAL_FLOAT(5.0f, g_probes[0].temperature);
}

void test_readTempResults_remembers_the_bus_that_answered(void) {
  // Without the write-back, every later cycle would pay the failed bus-1
  // read again.
  configureProbe(0, ADDR_C, "Probe", 0);
  g_sensors2.testAddDevice(ADDR_C, 5.0f);

  readTempResults();
  TEST_ASSERT_EQUAL_UINT8(2, g_probes[0].busId);
}

void test_readTempResults_retries_a_first_failure_and_recovers(void) {
  // One transient miss on a marginal connection must not count as a failure.
  configureProbe(0, ADDR_A, "Probe Bus1-1", 1);
  g_sensors1.testAddDevice(ADDR_A, 20.5f);
  g_sensors1.testSetFailures(ADDR_A, 1);

  readTempResults();
  TEST_ASSERT_EQUAL_FLOAT(20.5f, g_probes[0].temperature);
  TEST_ASSERT_EQUAL_UINT8(0, g_probes[0].failCount);
  TEST_ASSERT_EQUAL_INT(2, g_sensors1.testReadCount());
}

void test_readTempResults_retry_requests_a_fresh_blocking_conversion(void) {
  // Re-reading the same stale scratchpad would return the same failure, so
  // the retry has to request a conversion and wait for it.
  configureProbe(0, ADDR_A, "Probe Bus1-1", 1);
  g_sensors1.testAddDevice(ADDR_A, 20.5f);
  g_sensors1.testSetFailures(ADDR_A, 1);

  readTempResults();
  TEST_ASSERT_EQUAL_INT(1, g_sensors1.testRequestCount());
  TEST_ASSERT_TRUE(g_sensors1.testLastRequestBlocking());
}

void test_readTempResults_leaves_the_bus_non_blocking_after_a_retry(void) {
  // If the retry left waitForConversion set, the next requestTempConversion()
  // would stall the main loop for the full conversion time.
  configureProbe(0, ADDR_A, "Probe Bus1-1", 1);
  g_sensors1.testAddDevice(ADDR_A, 20.5f);
  g_sensors1.testSetFailures(ADDR_A, 1);

  readTempResults();
  TEST_ASSERT_FALSE(g_sensors1.testWaitForConversion());
}

void test_readTempResults_only_retries_the_first_failure(void) {
  // failCount already non-zero: the probe is known bad, so the cycle must
  // not spend another 750 ms on it.
  configureProbe(0, ADDR_A, "Probe Bus1-1", 1);
  g_probes[0].failCount = 1;
  g_sensors1.testAddDevice(ADDR_A, 20.5f);
  g_sensors1.testSetFailures(ADDR_A, 99);

  readTempResults();
  TEST_ASSERT_EQUAL_INT(1, g_sensors1.testReadCount());
  TEST_ASSERT_EQUAL_INT(0, g_sensors1.testRequestCount());
}

// Before 0.6.4 the count was a uint8_t and went back to 0 after 255 failed
// reads (~21 min): the warnings and the 750 ms blocking retry then repeated
// ---- readTempResults: what it tells the notifications (see Notify.h) ----

void test_readTempResults_reports_a_probe_in_use_as_lost_at_the_fail_threshold(void) {
  configureProbe(0, ADDR_A, "Probe Bus1-1", 1);
  g_probes[0].fermenter = 1;
  g_probes[0].failCount = PROBE_FAIL_THRESHOLD - 2;
  g_sensors1.testAddDevice(ADDR_A, 20.5f);
  g_sensors1.testSetFailures(ADDR_A, 99);
  NotifyStubSensor& sensor = g_notifyStubSensor[NOTIFY_SENSOR_PROBE][0];

  readTempResults();   // one short of the threshold: its last reading is still in use
  TEST_ASSERT_EQUAL_INT(1, sensor.count);
  TEST_ASSERT_FALSE(sensor.lost);

  readTempResults();   // threshold reached: the reading is dropped
  TEST_ASSERT_EQUAL_FLOAT(TEMP_NONE, g_probes[0].temperature);
  TEST_ASSERT_TRUE(sensor.lost);
}

void test_readTempResults_reports_a_probe_that_reads_again(void) {
  configureProbe(0, ADDR_A, "Probe Bus1-1", 1);
  g_probes[0].fermenter = 1;
  g_probes[0].failCount = 50;
  g_sensors1.testAddDevice(ADDR_A, 20.5f);

  readTempResults();
  TEST_ASSERT_EQUAL_INT(1, g_notifyStubSensor[NOTIFY_SENSOR_PROBE][0].count);
  TEST_ASSERT_FALSE(g_notifyStubSensor[NOTIFY_SENSOR_PROBE][0].lost);
}

void test_readTempResults_says_nothing_about_a_probe_no_fermenter_uses(void) {
  configureProbe(0, ADDR_A, "Probe Bus1-1", 1);
  g_probes[0].fermenter = PROBE_UNASSIGNED;
  g_probes[0].failCount = 50;
  g_sensors1.testAddDevice(ADDR_A, 20.5f);
  g_sensors1.testSetFailures(ADDR_A, 99);

  readTempResults();
  TEST_ASSERT_EQUAL_INT(0, g_notifyStubSensor[NOTIFY_SENSOR_PROBE][0].count);
}

void test_readTempResults_fail_count_does_not_wrap(void) {
  configureProbe(0, ADDR_A, "Probe Bus1-1", 1);
  g_probes[0].failCount = 255;
  g_sensors1.testAddDevice(ADDR_A, 20.5f);
  g_sensors1.testSetFailures(ADDR_A, 99);
  s_warnings = 0;

  readTempResults();
  TEST_ASSERT_EQUAL_UINT32(256, g_probes[0].failCount);
  TEST_ASSERT_EQUAL_INT(0, g_sensors1.testRequestCount());   // no blocking retry
  TEST_ASSERT_EQUAL_INT(0, s_warnings);                      // no repeat warning
}

// While the probe stays missing, one plain reminder an hour (720 reads at 5 s)
void test_readTempResults_reminds_hourly_while_a_probe_is_missing(void) {
  configureProbe(0, ADDR_A, "Probe Bus1-1", 1);
  g_probes[0].failCount = PROBE_REMINDER_FAILS - 1;
  g_sensors1.testAddDevice(ADDR_A, 20.5f);
  g_sensors1.testSetFailures(ADDR_A, 9999);
  s_warnings = 0;

  readTempResults();                       // the 720th failed read
  TEST_ASSERT_EQUAL_INT(1, s_warnings);
  for (int i = 0; i < PROBE_REMINDER_FAILS - 1; i++) readTempResults();
  TEST_ASSERT_EQUAL_INT(1, s_warnings);    // nothing more in the next hour
  readTempResults();                       // the 1440th
  TEST_ASSERT_EQUAL_INT(2, s_warnings);
}

void test_readTempResults_counts_a_persistent_failure(void) {
  configureProbe(0, ADDR_A, "Probe Bus1-1", 1);
  g_probes[0].failCount = 2;
  g_sensors1.testAddDevice(ADDR_A, 20.5f);
  g_sensors1.testSetFailures(ADDR_A, 99);

  readTempResults();
  TEST_ASSERT_EQUAL_UINT8(3, g_probes[0].failCount);
}

void test_readTempResults_keeps_the_last_reading_below_the_threshold(void) {
  // A brief dropout shouldn't blank the reading the controller is acting on.
  configureProbe(0, ADDR_A, "Probe Bus1-1", 1);
  g_probes[0].failCount   = 1;
  g_probes[0].temperature = 20.5f;
  g_sensors1.testAddDevice(ADDR_A, 20.5f);
  g_sensors1.testSetFailures(ADDR_A, 99);

  readTempResults();
  TEST_ASSERT_EQUAL_UINT8(2, g_probes[0].failCount);
  TEST_ASSERT_EQUAL_FLOAT(20.5f, g_probes[0].temperature);
}

void test_readTempResults_marks_the_probe_inactive_at_the_threshold(void) {
  configureProbe(0, ADDR_A, "Probe Bus1-1", 1);
  g_probes[0].failCount   = PROBE_FAIL_THRESHOLD - 1;
  g_probes[0].temperature = 20.5f;
  g_sensors1.testAddDevice(ADDR_A, 20.5f);
  g_sensors1.testSetFailures(ADDR_A, 99);

  readTempResults();
  TEST_ASSERT_EQUAL_UINT8(PROBE_FAIL_THRESHOLD, g_probes[0].failCount);
  TEST_ASSERT_EQUAL_FLOAT(TEMP_NONE, g_probes[0].temperature);
  TEST_ASSERT_EQUAL_FLOAT(TEMP_NONE, g_probes[0].rawTemperature);
}

void test_readTempResults_clears_the_fail_count_on_recovery(void) {
  configureProbe(0, ADDR_A, "Probe Bus1-1", 1);
  g_probes[0].failCount = PROBE_FAIL_THRESHOLD;
  g_sensors1.testAddDevice(ADDR_A, 20.5f);

  readTempResults();
  TEST_ASSERT_EQUAL_UINT8(0, g_probes[0].failCount);
  TEST_ASSERT_EQUAL_FLOAT(20.5f, g_probes[0].temperature);
}

void test_readTempResults_handles_every_configured_probe(void) {
  configureProbe(0, ADDR_A, "Probe Bus1-1", 1);
  configureProbe(1, ADDR_C, "Probe Bus2-1", 2);
  g_sensors1.testAddDevice(ADDR_A, 20.5f);
  g_sensors2.testAddDevice(ADDR_C, 5.0f);

  readTempResults();
  TEST_ASSERT_EQUAL_FLOAT(20.5f, g_probes[0].temperature);
  TEST_ASSERT_EQUAL_FLOAT(5.0f, g_probes[1].temperature);
}

// 85.0 C is the DS18B20's power-on value: the probe reset and has not
// converted since, so it must never reach control as a beer temperature.
void test_readTempResults_retries_a_power_on_reading_and_recovers(void) {
  configureProbe(0, ADDR_A, "Probe Bus1-1", 1);
  g_sensors1.testAddDevice(ADDR_A, 20.5f);
  g_sensors1.testSetPowerOnReads(ADDR_A, 1);
  s_warnings = 0;

  readTempResults();
  TEST_ASSERT_EQUAL_FLOAT(20.5f, g_probes[0].temperature);
  TEST_ASSERT_EQUAL_UINT8(0, g_probes[0].failCount);
  TEST_ASSERT_EQUAL_INT(1, g_sensors1.testRequestCount());   // fresh conversion asked for
  TEST_ASSERT_EQUAL_INT(1, s_warnings);                      // the 85.0 C is logged
}

void test_readTempResults_counts_a_repeated_power_on_reading_as_a_failure(void) {
  configureProbe(0, ADDR_A, "Probe Bus1-1", 1);
  g_probes[0].temperature = 19.0f;
  g_sensors1.testAddDevice(ADDR_A, 20.5f);
  g_sensors1.testSetPowerOnReads(ADDR_A, 2);

  readTempResults();
  TEST_ASSERT_EQUAL_UINT8(1, g_probes[0].failCount);
  TEST_ASSERT_EQUAL_FLOAT(19.0f, g_probes[0].temperature);   // last good reading kept
}

void test_readTempResults_accepts_a_reading_just_below_85(void) {
  configureProbe(0, ADDR_A, "Probe Bus1-1", 1);
  g_sensors1.testAddDevice(ADDR_A, 84.9375f);   // one 12-bit step below 85.0

  readTempResults();
  TEST_ASSERT_EQUAL_FLOAT(84.9375f, g_probes[0].temperature);
  TEST_ASSERT_EQUAL_UINT8(0, g_probes[0].failCount);
}

// ============================================================
// periodicProbeScan
// ============================================================

void test_periodicProbeScan_reapplies_the_resolution(void) {
  // scanBuses() calls begin(), which resets the library's resolution. If it
  // isn't re-applied, every probe silently drops to the 9-bit default.
  g_globalConfig.resolution = 11;
  periodicProbeScan();
  TEST_ASSERT_EQUAL_UINT8(11, g_sensors1.testResolution());
  TEST_ASSERT_EQUAL_UINT8(11, g_sensors2.testResolution());
}

void test_periodicProbeScan_saves_when_a_probe_was_added(void) {
  g_sensors1.testAddDevice(ADDR_A, 20.0f);
  periodicProbeScan();
  TEST_ASSERT_EQUAL_INT(1, s_saveProbeConfigCalls);
}

void test_periodicProbeScan_does_not_save_when_nothing_changed(void) {
  // This runs on a timer forever - a save per pass would write flash for the
  // life of the device.
  configureProbe(0, ADDR_A, "Probe Bus1-1", 1);
  g_sensors1.testAddDevice(ADDR_A, 20.0f);

  periodicProbeScan();
  TEST_ASSERT_EQUAL_INT(0, s_saveProbeConfigCalls);
}

// ============================================================
// readTemperaturesNow - the one read setup() does before the first control
// pass. Every probe starts with no reading after a boot (loadProbeConfig).
// ============================================================

void test_read_now_gives_a_present_probe_its_reading(void) {
  configureProbe(0, ADDR_A, "Beer", 1);
  g_probes[0].tempAdjust = 0.5f;
  g_sensors1.testAddDevice(ADDR_A, 20.5f);

  readTemperaturesNow();

  TEST_ASSERT_EQUAL_FLOAT(21.0f, g_probes[0].temperature);
  TEST_ASSERT_EQUAL_FLOAT(20.5f, g_probes[0].rawTemperature);
  TEST_ASSERT_EQUAL_UINT32(0, g_probes[0].failCount);
}

// The point of B2: a probe missing at boot has no reading from the very first
// pass, instead of the old saved value for its first 6 failed reads
void test_read_now_leaves_a_missing_probe_with_no_reading(void) {
  configureProbe(0, ADDR_A, "Beer", 1);   // registered, but not on the bus

  readTemperaturesNow();

  TEST_ASSERT_EQUAL_FLOAT(TEMP_NONE, g_probes[0].temperature);
  TEST_ASSERT_EQUAL_FLOAT(TEMP_NONE, g_probes[0].rawTemperature);
  TEST_ASSERT_EQUAL_UINT32(1, g_probes[0].failCount);
}

// It waits the conversion time for the resolution before reading
void test_read_now_waits_the_conversion_time(void) {
  g_globalConfig.resolution = 12;
  uint32_t before = delayTestTotal();
  readTemperaturesNow();
  TEST_ASSERT_EQUAL_UINT32(752, delayTestTotal() - before);   // 94 << 3, just over the datasheet's 750

  g_globalConfig.resolution = 9;
  before = delayTestTotal();
  readTemperaturesNow();
  TEST_ASSERT_EQUAL_UINT32(94, delayTestTotal() - before);
}

// ============================================================
// temperaturesLoop - the read / scan / request cycle loop() runs every pass
// ============================================================

// Puts temperaturesLoop()'s timers back to how they are at boot
static void resetTemperaturesLoop() {
  s_lastRequestMs     = 0;
  s_requestedAtMs     = 0;
  s_lastProbeScanMs   = 0;
  s_conversionPending = false;
}

// One pass of loop() at the given millis()
static void loopPassAt(uint32_t ms) {
  s_millis = ms;
  temperaturesLoop();
}

// The bug this order fixes: with passes 5 s or more apart (the loop held up
// by a network wait), a new conversion was started every pass before the
// pending one was read, so no reading ever arrived
void test_loop_reads_every_conversion_when_passes_are_5_s_apart(void) {
  resetTemperaturesLoop();
  configureProbe(0, ADDR_A, "Beer", 1);
  g_sensors1.testAddDevice(ADDR_A, 16.0f);

  for (uint32_t t = 5000; t <= 120000; t += 5000) {
    if (t == 60000) g_sensors1.testSetTemp(ADDR_A, 23.0f);
    loopPassAt(t);
  }

  // 24 passes: a conversion started on every one, and every one but the
  // last read on the pass after it
  TEST_ASSERT_EQUAL_INT(24, g_sensors1.testRequestCount());
  TEST_ASSERT_EQUAL_INT(23, g_sensors1.testReadCount());
  TEST_ASSERT_EQUAL_FLOAT(23.0f, g_probes[0].temperature);   // the new temperature arrived
}

// The probe scan must not be skipped for good by slow passes either (it
// waits while a conversion is pending, and one used to be pending on every
// pass)
void test_loop_still_scans_for_probes_when_passes_are_5_s_apart(void) {
  resetTemperaturesLoop();
  for (uint32_t t = 5000; t <= 120000; t += 5000) loopPassAt(t);
  // 30, 60, 90 and 120 s - begin() is called once per bus per scan
  TEST_ASSERT_EQUAL_INT(4, g_sensors1.testBeginCount());
}

// Normal running: passes milliseconds apart
void test_loop_starts_a_conversion_every_5_s(void) {
  resetTemperaturesLoop();
  configureProbe(0, ADDR_A, "Beer", 1);
  g_sensors1.testAddDevice(ADDR_A, 20.0f);

  for (uint32_t t = 0; t <= 20000; t += 100) loopPassAt(t);

  // Started at 5, 10, 15 and 20 s; the 20 s one hasn't had its time yet
  TEST_ASSERT_EQUAL_INT(4, g_sensors1.testRequestCount());
  TEST_ASSERT_EQUAL_INT(3, g_sensors1.testReadCount());
  TEST_ASSERT_FALSE(g_sensors1.testLastRequestBlocking());   // never waits for a conversion
}

// A conversion is read once its time is up, not before
void test_loop_reads_once_the_conversion_time_is_up(void) {
  resetTemperaturesLoop();
  configureProbe(0, ADDR_A, "Beer", 1);
  g_sensors1.testAddDevice(ADDR_A, 20.0f);

  loopPassAt(5000);                                  // 11-bit: 376 ms
  loopPassAt(5375);
  TEST_ASSERT_EQUAL_INT(0, g_sensors1.testReadCount());
  loopPassAt(5376);
  TEST_ASSERT_EQUAL_INT(1, g_sensors1.testReadCount());
  TEST_ASSERT_EQUAL_FLOAT(20.0f, g_probes[0].temperature);
}

// Each resolution waits its own conversion time
void test_loop_waits_the_conversion_time_for_each_resolution(void) {
  const uint8_t  res[]  = { 9, 10, 11, 12 };
  const uint32_t wait[] = { 94, 188, 376, 752 };
  configureProbe(0, ADDR_A, "Beer", 1);
  g_sensors1.testAddDevice(ADDR_A, 20.0f);

  for (int i = 0; i < 4; i++) {
    resetTemperaturesLoop();
    g_globalConfig.resolution = res[i];
    int readsBefore = g_sensors1.testReadCount();

    loopPassAt(5000);
    loopPassAt(5000 + wait[i] - 1);
    TEST_ASSERT_EQUAL_INT_MESSAGE(readsBefore, g_sensors1.testReadCount(), "read too early");
    loopPassAt(5000 + wait[i]);
    TEST_ASSERT_EQUAL_INT_MESSAGE(readsBefore + 1, g_sensors1.testReadCount(), "not read on time");
  }
}

// The scan calls begin(), which would cancel a conversion in progress
void test_loop_never_scans_while_a_conversion_is_pending(void) {
  resetTemperaturesLoop();
  g_globalConfig.resolution = 12;
  loopPassAt(29500);                  // conversion started, due at 30,252
  loopPassAt(30000);                  // scan due, but the conversion is pending
  TEST_ASSERT_EQUAL_INT(0, g_sensors1.testBeginCount());
  loopPassAt(30252);                  // read, then the scan runs
  TEST_ASSERT_EQUAL_INT(1, g_sensors1.testBeginCount());
}

// When the read and the next conversion are both due on one pass, the read
// comes first, then the new conversion starts and is timed from now
void test_loop_reads_before_starting_the_next_conversion(void) {
  resetTemperaturesLoop();
  configureProbe(0, ADDR_A, "Beer", 1);
  g_sensors1.testAddDevice(ADDR_A, 20.0f);
  g_globalConfig.resolution = 12;

  loopPassAt(5000);
  TEST_ASSERT_EQUAL_INT(1, g_sensors1.testRequestCount());
  TEST_ASSERT_EQUAL_INT(0, g_sensors1.testReadCount());

  loopPassAt(10000);
  TEST_ASSERT_EQUAL_INT(1, g_sensors1.testReadCount());
  TEST_ASSERT_EQUAL_INT(2, g_sensors1.testRequestCount());
  TEST_ASSERT_TRUE(s_conversionPending);
  TEST_ASSERT_EQUAL_UINT32(10000, s_requestedAtMs);
}

// The conversion time still counts correctly across the millis() wrap
void test_loop_conversion_time_survives_the_millis_wrap(void) {
  resetTemperaturesLoop();
  configureProbe(0, ADDR_A, "Beer", 1);
  g_sensors1.testAddDevice(ADDR_A, 20.0f);
  s_lastRequestMs = 0xFFFFFF00u - 5000u;

  loopPassAt(0xFFFFFF00u);                       // 256 ms before the wrap
  TEST_ASSERT_EQUAL_INT(1, g_sensors1.testRequestCount());
  loopPassAt(0xFFFFFF00u + 375u);                // wrapped, 375 ms later
  TEST_ASSERT_EQUAL_INT(0, g_sensors1.testReadCount());
  loopPassAt(0xFFFFFF00u + 376u);
  TEST_ASSERT_EQUAL_INT(1, g_sensors1.testReadCount());
}

// ============================================================
// cleanupDuplicateProbes
// ============================================================

void test_cleanup_removes_an_exact_duplicate(void) {
  configureProbe(0, ADDR_A, "Probe Bus1-1", 1);
  configureProbe(1, ADDR_A, "Probe Bus1-2", 1);

  cleanupDuplicateProbes();
  TEST_ASSERT_EQUAL_STRING(ADDR_A, g_probes[0].address);
  TEST_ASSERT_EQUAL_STRING("", g_probes[1].address);
}

void test_cleanup_keeps_the_full_address_over_the_truncated_one(void) {
  // The truncated entry is the stale one, even though it sits in the lower
  // slot - keeping it would lose four characters of the address.
  configureProbe(0, "28ff641f8b2c001", "Probe Bus1-1", 1);
  configureProbe(1, ADDR_A, "Probe Bus1-2", 1);

  cleanupDuplicateProbes();
  TEST_ASSERT_EQUAL_STRING("", g_probes[0].address);
  TEST_ASSERT_EQUAL_STRING(ADDR_A, g_probes[1].address);
}

void test_cleanup_transfers_the_assignment_from_the_removed_entry(void) {
  // The stale truncated entry is the one the user configured, so its
  // assignment has to move across or the fermenter loses its probe.
  configureProbe(0, "28ff641f8b2c001", "Beer Temp", 1);
  g_probes[0].function   = PROBE_FN_BEER;
  g_probes[0].fermenter  = F;
  g_probes[0].tempAdjust = 0.3f;
  configureProbe(1, ADDR_A, "Probe Bus1-2", 1);

  cleanupDuplicateProbes();
  TEST_ASSERT_EQUAL_UINT8(PROBE_FN_BEER, g_probes[1].function);
  TEST_ASSERT_EQUAL_UINT8(F, g_probes[1].fermenter);
  TEST_ASSERT_EQUAL_FLOAT(0.3f, g_probes[1].tempAdjust);
  TEST_ASSERT_EQUAL_STRING("Beer Temp", g_probes[1].probeName);
}

void test_cleanup_leaves_an_unassigned_duplicate_alone(void) {
  // Nothing to transfer, so the surviving entry keeps its own settings.
  configureProbe(0, ADDR_A, "Beer Temp", 1);
  g_probes[0].function  = PROBE_FN_BEER;
  g_probes[0].fermenter = F;
  configureProbe(1, ADDR_A, "Probe Bus1-2", 1);

  cleanupDuplicateProbes();
  TEST_ASSERT_EQUAL_UINT8(PROBE_FN_BEER, g_probes[0].function);
  TEST_ASSERT_EQUAL_STRING("Beer Temp", g_probes[0].probeName);
}

void test_cleanup_resets_the_removed_slot_to_unassigned(void) {
  // memset would leave function 0, which is not the "unassigned" marker.
  configureProbe(0, ADDR_A, "Probe Bus1-1", 1);
  configureProbe(1, ADDR_A, "Probe Bus1-2", 1);

  cleanupDuplicateProbes();
  TEST_ASSERT_EQUAL_UINT8(PROBE_UNASSIGNED, g_probes[1].function);
  TEST_ASSERT_EQUAL_UINT8(PROBE_UNASSIGNED, g_probes[1].fermenter);
}

void test_cleanup_leaves_distinct_probes_untouched(void) {
  configureProbe(0, ADDR_A, "Probe Bus1-1", 1);
  configureProbe(1, ADDR_B, "Probe Bus1-2", 1);
  configureProbe(2, ADDR_C, "Probe Bus2-1", 2);

  cleanupDuplicateProbes();
  TEST_ASSERT_EQUAL_STRING(ADDR_A, g_probes[0].address);
  TEST_ASSERT_EQUAL_STRING(ADDR_B, g_probes[1].address);
  TEST_ASSERT_EQUAL_STRING(ADDR_C, g_probes[2].address);
}

// ============================================================
// getBeerTemp / getBeerTempSource: Tilt > Probe > iSpindel > None
// ============================================================

// An iSpindel assigned as fermenter F's beer temperature, that has just
// reported (iSpindelIsFresh() needs a report since boot)
static void assignReportingIspindel(uint8_t slot, float tempC) {
  test_setMillis(1000000);
  g_iSpindels[slot].collectData = true;
  g_iSpindels[slot].fermenter   = F;
  g_iSpindels[slot].function    = PROBE_FN_BEER;
  g_iSpindels[slot].temperature = tempC;
  g_iSpindels[slot].lastSeen    = 1000;   // uptime seconds - the clock reads 1000 s
  g_iSpindels[slot].interval    = 900;
}

void test_getBeerTemp_none_when_nothing_assigned(void) {
  TEST_ASSERT_EQUAL_FLOAT(TEMP_NONE, getBeerTemp(F));
  TEST_ASSERT_EQUAL_STRING("None", getBeerTempSource(F));
}

void test_getBeerTemp_uses_ispindel_when_assigned(void) {
  assignReportingIspindel(0, 19.5f);
  TEST_ASSERT_EQUAL_FLOAT(19.5f, getBeerTemp(F));
  TEST_ASSERT_EQUAL_STRING("iSpindel", getBeerTempSource(F));
}

void test_getBeerTemp_probe_beats_ispindel(void) {
  g_iSpindels[0].collectData = true;
  g_iSpindels[0].fermenter   = F;
  g_iSpindels[0].function    = PROBE_FN_BEER;
  g_iSpindels[0].temperature = 19.5f;

  strlcpy(g_probes[0].address, "0000000000000001", sizeof(g_probes[0].address));
  g_probes[0].fermenter   = F;
  g_probes[0].function    = PROBE_FN_BEER;
  g_probes[0].temperature = 20.1f;

  TEST_ASSERT_EQUAL_FLOAT(20.1f, getBeerTemp(F));
  TEST_ASSERT_EQUAL_STRING("Probe", getBeerTempSource(F));
}

// ---- each source only while it has a reading (0.6.4) ----

// An iSpindel not heard from for over 60 min (3 x its 15 min interval is less,
// so the 60 min minimum applies) is no longer used
void test_getBeerTemp_skips_a_stale_ispindel(void) {
  assignReportingIspindel(0, 19.5f);
  test_setMillis(1000000 + 3601000);   // 60 min and 1 s later
  TEST_ASSERT_EQUAL_FLOAT(TEMP_NONE, getBeerTemp(F));
  TEST_ASSERT_EQUAL_STRING("None", getBeerTempSource(F));
}

// After a reboot nothing has reported yet - lastSeen is 0
void test_getBeerTemp_skips_an_ispindel_not_heard_since_boot(void) {
  assignReportingIspindel(0, 19.5f);
  g_iSpindels[0].lastSeen = 0;
  TEST_ASSERT_EQUAL_STRING("None", getBeerTempSource(F));
}

void test_getBeerTemp_skips_an_ispindel_with_no_temperature(void) {
  assignReportingIspindel(0, TEMP_NONE);
  TEST_ASSERT_EQUAL_STRING("None", getBeerTempSource(F));
}

// A beer probe that has failed falls through to a working iSpindel, rather
// than straight to the ambient probe
void test_getBeerTemp_failed_beer_probe_falls_back_to_the_ispindel(void) {
  assignReportingIspindel(0, 19.5f);
  strlcpy(g_probes[0].address, "0000000000000001", sizeof(g_probes[0].address));
  g_probes[0].fermenter   = F;
  g_probes[0].function    = PROBE_FN_BEER;
  g_probes[0].temperature = TEMP_NONE;   // failed
  TEST_ASSERT_EQUAL_FLOAT(19.5f, getBeerTemp(F));
  TEST_ASSERT_EQUAL_STRING("iSpindel", getBeerTempSource(F));
}

void test_getBeerTemp_tilt_without_a_temperature_falls_back_to_the_probe(void) {
  g_tilts[0].active      = true;
  g_tilts[0].fermenter   = F;
  g_tilts[0].function    = PROBE_FN_BEER;
  g_tilts[0].temperature = TEMP_NONE;
  strlcpy(g_probes[0].address, "0000000000000001", sizeof(g_probes[0].address));
  g_probes[0].fermenter   = F;
  g_probes[0].function    = PROBE_FN_BEER;
  g_probes[0].temperature = 20.1f;
  TEST_ASSERT_EQUAL_STRING("Probe", getBeerTempSource(F));
}

void test_getBeerTemp_tilt_beats_probe(void) {
  strlcpy(g_probes[0].address, "0000000000000001", sizeof(g_probes[0].address));
  g_probes[0].fermenter   = F;
  g_probes[0].function    = PROBE_FN_BEER;
  g_probes[0].temperature = 20.1f;

  g_tilts[0].active      = true;
  g_tilts[0].fermenter    = F;
  g_tilts[0].function     = PROBE_FN_BEER;
  g_tilts[0].temperature  = 18.7f;

  TEST_ASSERT_EQUAL_FLOAT(18.7f, getBeerTemp(F));
  TEST_ASSERT_EQUAL_STRING("Tilt", getBeerTempSource(F));
}

void test_getBeerTemp_debug_override_beats_everything(void) {
  g_tilts[0].active      = true;
  g_tilts[0].fermenter    = F;
  g_tilts[0].function     = PROBE_FN_BEER;
  g_tilts[0].temperature  = 18.7f;

  g_fermenterDebugMode = true;
  g_fermenterDebugOverrides[F].enabled  = true;
  g_fermenterDebugOverrides[F].beerTemp = 25.0f;

  TEST_ASSERT_EQUAL_FLOAT(25.0f, getBeerTemp(F));
  TEST_ASSERT_EQUAL_STRING("Debug", getBeerTempSource(F));
}

// ---- getAmbientTemp ----

void test_getAmbientTemp_none_when_nothing_assigned(void) {
  TEST_ASSERT_EQUAL_FLOAT(TEMP_NONE, getAmbientTemp(F));
}

void test_getAmbientTemp_uses_assigned_probe(void) {
  strlcpy(g_probes[0].address, "0000000000000002", sizeof(g_probes[0].address));
  g_probes[0].fermenter   = F;
  g_probes[0].function    = PROBE_FN_AMBIENT;
  g_probes[0].temperature = 4.2f;
  TEST_ASSERT_EQUAL_FLOAT(4.2f, getAmbientTemp(F));
}

void test_getAmbientTemp_debug_override_beats_probe(void) {
  strlcpy(g_probes[0].address, "0000000000000002", sizeof(g_probes[0].address));
  g_probes[0].fermenter   = F;
  g_probes[0].function    = PROBE_FN_AMBIENT;
  g_probes[0].temperature = 4.2f;

  g_fermenterDebugMode = true;
  g_fermenterDebugOverrides[F].enabled     = true;
  g_fermenterDebugOverrides[F].ambientTemp = 6.6f;

  TEST_ASSERT_EQUAL_FLOAT(6.6f, getAmbientTemp(F));
}

// ---- getControlTemp: beer preferred, ambient fallback ----

void test_getControlTemp_prefers_beer_when_usable(void) {
  strlcpy(g_probes[0].address, "0000000000000001", sizeof(g_probes[0].address));
  g_probes[0].fermenter   = F;
  g_probes[0].function    = PROBE_FN_BEER;
  g_probes[0].temperature = 20.1f;

  strlcpy(g_probes[1].address, "0000000000000002", sizeof(g_probes[1].address));
  g_probes[1].fermenter   = F;
  g_probes[1].function    = PROBE_FN_AMBIENT;
  g_probes[1].temperature = 4.2f;

  TEST_ASSERT_EQUAL_FLOAT(20.1f, getControlTemp(F));
}

void test_getControlTemp_falls_back_to_ambient(void) {
  strlcpy(g_probes[0].address, "0000000000000002", sizeof(g_probes[0].address));
  g_probes[0].fermenter   = F;
  g_probes[0].function    = PROBE_FN_AMBIENT;
  g_probes[0].temperature = 4.2f;
  // No beer source assigned - beer resolves to TEMP_NONE.
  TEST_ASSERT_EQUAL_FLOAT(4.2f, getControlTemp(F));
}

// The source label follows control onto the ambient probe, instead of "None"
void test_getBeerTempSource_says_ambient_when_control_falls_back_to_it(void) {
  strlcpy(g_probes[0].address, "0000000000000002", sizeof(g_probes[0].address));
  g_probes[0].fermenter   = F;
  g_probes[0].function    = PROBE_FN_AMBIENT;
  g_probes[0].temperature = 4.2f;
  TEST_ASSERT_EQUAL_STRING("Ambient", getBeerTempSource(F));
  TEST_ASSERT_EQUAL_FLOAT(TEMP_NONE, getBeerTemp(F));   // still no beer reading
}

// An ambient probe with no reading isn't controlling anything either
void test_getBeerTempSource_says_none_when_the_ambient_probe_has_no_reading(void) {
  strlcpy(g_probes[0].address, "0000000000000002", sizeof(g_probes[0].address));
  g_probes[0].fermenter   = F;
  g_probes[0].function    = PROBE_FN_AMBIENT;
  g_probes[0].temperature = TEMP_NONE;
  TEST_ASSERT_EQUAL_STRING("None", getBeerTempSource(F));
}

// A working beer probe is still named, ambient probe or not
void test_getBeerTempSource_prefers_the_beer_probe_over_ambient(void) {
  strlcpy(g_probes[0].address, "0000000000000002", sizeof(g_probes[0].address));
  g_probes[0].fermenter   = F;
  g_probes[0].function    = PROBE_FN_AMBIENT;
  g_probes[0].temperature = 4.2f;
  strlcpy(g_probes[1].address, "0000000000000001", sizeof(g_probes[1].address));
  g_probes[1].fermenter   = F;
  g_probes[1].function    = PROBE_FN_BEER;
  g_probes[1].temperature = 20.1f;
  TEST_ASSERT_EQUAL_STRING("Probe", getBeerTempSource(F));
}

// ---- unit conversions ----

void test_toDisplayTemp_identity_in_celsius(void) {
  g_globalConfig.unit = UNIT_CELSIUS;
  TEST_ASSERT_EQUAL_FLOAT(20.0f, toDisplayTemp(20.0f));
}

void test_toDisplayTemp_scales_in_fahrenheit(void) {
  g_globalConfig.unit = UNIT_FAHRENHEIT;
  TEST_ASSERT_EQUAL_FLOAT(68.0f, toDisplayTemp(20.0f));
}

void test_toCelsius_identity_in_celsius(void) {
  g_globalConfig.unit = UNIT_CELSIUS;
  TEST_ASSERT_EQUAL_FLOAT(20.0f, toCelsius(20.0f));
}

void test_toCelsius_scales_in_fahrenheit(void) {
  g_globalConfig.unit = UNIT_FAHRENHEIT;
  TEST_ASSERT_EQUAL_FLOAT(20.0f, toCelsius(68.0f));
}

void test_temp_roundtrip_in_fahrenheit(void) {
  g_globalConfig.unit = UNIT_FAHRENHEIT;
  TEST_ASSERT_FLOAT_WITHIN(0.001f, 20.0f, toCelsius(toDisplayTemp(20.0f)));
}

void test_tempDelta_scales_without_offset_in_fahrenheit(void) {
  g_globalConfig.unit = UNIT_FAHRENHEIT;
  TEST_ASSERT_EQUAL_FLOAT(1.8f, toDisplayTempDelta(1.0f));
  TEST_ASSERT_FLOAT_WITHIN(0.001f, 1.0f, toCelsiusTempDelta(1.8f));
}

void test_tempDelta_identity_in_celsius(void) {
  g_globalConfig.unit = UNIT_CELSIUS;
  TEST_ASSERT_EQUAL_FLOAT(1.0f, toDisplayTempDelta(1.0f));
  TEST_ASSERT_EQUAL_FLOAT(1.0f, toCelsiusTempDelta(1.0f));
}

int main(int argc, char** argv) {
  UNITY_BEGIN();

  RUN_TEST(test_addressToString_formats_all_eight_bytes_lowercase);
  RUN_TEST(test_addressToString_zero_pads_each_byte);
  RUN_TEST(test_stringToAddress_round_trips);
  RUN_TEST(test_stringToAddress_decodes_the_expected_bytes);
  RUN_TEST(test_stringToAddress_accepts_uppercase);
  RUN_TEST(test_stringToAddress_rejects_null);
  RUN_TEST(test_stringToAddress_rejects_a_truncated_address);
  RUN_TEST(test_stringToAddress_ignores_trailing_characters);

  RUN_TEST(test_scanBuses_reports_no_change_with_no_probes);
  RUN_TEST(test_scanBuses_begins_both_buses);
  RUN_TEST(test_scanBuses_registers_a_new_probe_on_bus1);
  RUN_TEST(test_scanBuses_leaves_a_new_probe_unassigned);
  RUN_TEST(test_scanBuses_names_probes_by_position);
  RUN_TEST(test_scanBuses_names_and_tags_bus2_probes_separately);
  RUN_TEST(test_scanBuses_registers_both_buses_in_one_pass);
  RUN_TEST(test_scanBuses_reports_no_change_for_an_unchanged_probe);
  RUN_TEST(test_scanBuses_renames_and_retags_a_probe_moved_to_the_other_bus);
  RUN_TEST(test_scanBuses_keeps_the_assignment_when_it_renames);
  RUN_TEST(test_scanBuses_upgrades_a_truncated_address);
  RUN_TEST(test_scanBuses_upgrade_keeps_the_assignment);
  RUN_TEST(test_scanBuses_does_not_register_a_second_copy_after_an_upgrade);
  RUN_TEST(test_isUnpaddedAddress_matches_the_original_firmwares_form);
  RUN_TEST(test_isUnpaddedAddress_rejects_another_probe);
  RUN_TEST(test_isUnpaddedAddress_rejects_a_full_address);
  RUN_TEST(test_scanBuses_upgrades_an_original_firmware_address);
  RUN_TEST(test_scanBuses_ignores_probes_beyond_the_slot_limit);

  RUN_TEST(test_requestTempConversion_requests_on_both_buses);
  RUN_TEST(test_requestTempConversion_does_not_block);

  RUN_TEST(test_readTempResults_stores_the_reading);
  RUN_TEST(test_readTempResults_applies_the_calibration_offset);
  RUN_TEST(test_readTempResults_skips_empty_slots);
  RUN_TEST(test_readTempResults_skips_an_unparseable_address);
  RUN_TEST(test_readTempResults_reads_a_bus2_probe_from_bus2);
  RUN_TEST(test_readTempResults_falls_back_to_bus2_when_never_scanned);
  RUN_TEST(test_readTempResults_remembers_the_bus_that_answered);
  RUN_TEST(test_readTempResults_retries_a_first_failure_and_recovers);
  RUN_TEST(test_readTempResults_retry_requests_a_fresh_blocking_conversion);
  RUN_TEST(test_readTempResults_leaves_the_bus_non_blocking_after_a_retry);
  RUN_TEST(test_readTempResults_only_retries_the_first_failure);
  RUN_TEST(test_readTempResults_counts_a_persistent_failure);
  RUN_TEST(test_readTempResults_reports_a_probe_in_use_as_lost_at_the_fail_threshold);
  RUN_TEST(test_readTempResults_reports_a_probe_that_reads_again);
  RUN_TEST(test_readTempResults_says_nothing_about_a_probe_no_fermenter_uses);
  RUN_TEST(test_readTempResults_fail_count_does_not_wrap);
  RUN_TEST(test_readTempResults_reminds_hourly_while_a_probe_is_missing);
  RUN_TEST(test_readTempResults_keeps_the_last_reading_below_the_threshold);
  RUN_TEST(test_readTempResults_marks_the_probe_inactive_at_the_threshold);
  RUN_TEST(test_readTempResults_clears_the_fail_count_on_recovery);
  RUN_TEST(test_readTempResults_handles_every_configured_probe);
  RUN_TEST(test_readTempResults_retries_a_power_on_reading_and_recovers);
  RUN_TEST(test_readTempResults_counts_a_repeated_power_on_reading_as_a_failure);
  RUN_TEST(test_readTempResults_accepts_a_reading_just_below_85);

  RUN_TEST(test_periodicProbeScan_reapplies_the_resolution);
  RUN_TEST(test_periodicProbeScan_saves_when_a_probe_was_added);
  RUN_TEST(test_periodicProbeScan_does_not_save_when_nothing_changed);

  RUN_TEST(test_read_now_gives_a_present_probe_its_reading);
  RUN_TEST(test_read_now_leaves_a_missing_probe_with_no_reading);
  RUN_TEST(test_read_now_waits_the_conversion_time);

  RUN_TEST(test_loop_reads_every_conversion_when_passes_are_5_s_apart);
  RUN_TEST(test_loop_still_scans_for_probes_when_passes_are_5_s_apart);
  RUN_TEST(test_loop_starts_a_conversion_every_5_s);
  RUN_TEST(test_loop_reads_once_the_conversion_time_is_up);
  RUN_TEST(test_loop_waits_the_conversion_time_for_each_resolution);
  RUN_TEST(test_loop_never_scans_while_a_conversion_is_pending);
  RUN_TEST(test_loop_reads_before_starting_the_next_conversion);
  RUN_TEST(test_loop_conversion_time_survives_the_millis_wrap);

  RUN_TEST(test_cleanup_removes_an_exact_duplicate);
  RUN_TEST(test_cleanup_keeps_the_full_address_over_the_truncated_one);
  RUN_TEST(test_cleanup_transfers_the_assignment_from_the_removed_entry);
  RUN_TEST(test_cleanup_leaves_an_unassigned_duplicate_alone);
  RUN_TEST(test_cleanup_resets_the_removed_slot_to_unassigned);
  RUN_TEST(test_cleanup_leaves_distinct_probes_untouched);

  RUN_TEST(test_getBeerTemp_none_when_nothing_assigned);
  RUN_TEST(test_getBeerTemp_uses_ispindel_when_assigned);
  RUN_TEST(test_getBeerTemp_probe_beats_ispindel);
  RUN_TEST(test_getBeerTemp_tilt_beats_probe);
  RUN_TEST(test_getBeerTemp_debug_override_beats_everything);
  RUN_TEST(test_getBeerTemp_skips_a_stale_ispindel);
  RUN_TEST(test_getBeerTemp_skips_an_ispindel_not_heard_since_boot);
  RUN_TEST(test_getBeerTemp_skips_an_ispindel_with_no_temperature);
  RUN_TEST(test_getBeerTemp_failed_beer_probe_falls_back_to_the_ispindel);
  RUN_TEST(test_getBeerTemp_tilt_without_a_temperature_falls_back_to_the_probe);

  RUN_TEST(test_getAmbientTemp_none_when_nothing_assigned);
  RUN_TEST(test_getAmbientTemp_uses_assigned_probe);
  RUN_TEST(test_getAmbientTemp_debug_override_beats_probe);

  RUN_TEST(test_getControlTemp_prefers_beer_when_usable);
  RUN_TEST(test_getControlTemp_falls_back_to_ambient);
  RUN_TEST(test_getBeerTempSource_says_ambient_when_control_falls_back_to_it);
  RUN_TEST(test_getBeerTempSource_says_none_when_the_ambient_probe_has_no_reading);
  RUN_TEST(test_getBeerTempSource_prefers_the_beer_probe_over_ambient);

  RUN_TEST(test_toDisplayTemp_identity_in_celsius);
  RUN_TEST(test_toDisplayTemp_scales_in_fahrenheit);
  RUN_TEST(test_toCelsius_identity_in_celsius);
  RUN_TEST(test_toCelsius_scales_in_fahrenheit);
  RUN_TEST(test_temp_roundtrip_in_fahrenheit);
  RUN_TEST(test_tempDelta_scales_without_offset_in_fahrenheit);
  RUN_TEST(test_tempDelta_identity_in_celsius);

  return UNITY_END();
}
