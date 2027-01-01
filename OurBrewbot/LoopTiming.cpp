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
 * LoopTiming.cpp — Measure how fast loop() runs and how long a heap walk takes.
 *
 * Loop passes: timed from the start of one pass to the start of the next, so
 * the WiFi SDK's work between passes is included. The fastest pass is the one
 * to compare between builds: it is a pass where nothing was due, so it shows
 * the fixed cost of every pass, such as the checkpoint() writes.
 *
 * Heap walk: ESP.getMaxFreeBlockSize() visits every block in the heap with
 * interrupts off. ESPHome found that keeping them off for about 200 us can
 * make the WiFi driver hang until a watchdog resets the device, so the length
 * of ours matters. ESP.getHeapFragmentation() does the same walk.
 *
 * Both are logged as [TIMING] lines with the ten-minute [HEALTH] line. Built
 * only with LOOP_TIMING defined - see LoopTiming.h.
 */

#ifdef LOOP_TIMING

#include "LoopTiming.h"
#include "Log.h"
#include <Arduino.h>
#include <interrupts.h>   // esp8266::InterruptLock

static bool     s_started    = false;   // s_lastPassUs holds the start of a pass
static uint32_t s_lastPassUs = 0;
static uint32_t s_passes     = 0;
static uint32_t s_totalUs    = 0;       // about 600,000,000 in ten minutes, so it fits
static uint32_t s_fastestUs  = UINT32_MAX;
static uint32_t s_longestUs  = 0;

// Called at the very start of loop() in OurBrewbot.cpp.
// cppcheck-suppress unusedFunction
void loopTimingPass() {
  uint32_t nowUs = micros();
  if (s_started) {
    uint32_t passUs = nowUs - s_lastPassUs;
    s_passes++;
    s_totalUs += passUs;
    if (passUs < s_fastestUs) s_fastestUs = passUs;
    if (passUs > s_longestUs) s_longestUs = passUs;
  }
  s_started    = true;
  s_lastPassUs = nowUs;
}

// Interrupts are already off during the walk. Keeping them off around the
// clock reads too stops one that was waiting from being counted as well.
static uint32_t timeHeapWalk() {
  esp8266::InterruptLock lock;
  uint32_t startUs = micros();
  ESP.getMaxFreeBlockSize();
  return micros() - startUs;
}

// Called from onTenMinuteTimer() in OurBrewbot.cpp. The loop figures cover
// the time since the last call, and start again after it.
// cppcheck-suppress unusedFunction
void loopTimingLog() {
  uint32_t walkUs = timeHeapWalk();
  if (s_passes > 0) {
    logMsg("[TIMING] Loop: %u passes, average %u us, fastest %u us, longest %u us",
           s_passes, s_totalUs / s_passes, s_fastestUs, s_longestUs);
  }
  logMsg("[TIMING] Heap walk: %u us with interrupts off", walkUs);

  s_passes    = 0;
  s_totalUs   = 0;
  s_fastestUs = UINT32_MAX;
  s_longestUs = 0;
}

#endif  // LOOP_TIMING
