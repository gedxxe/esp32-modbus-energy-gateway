// SPDX-License-Identifier: GPL-3.0-only
// Bench-only self-stress, built only by env heltec_v3_adaptive_stress
// (-D GATEWAY_STRESS=1). Every value below can be overridden from the build,
// for example: PLATFORMIO_BUILD_FLAGS="-D STRESS_STALL_MS=20000".
#if defined(GATEWAY_STRESS)
#include <Arduino.h>
#include "app/self_http_stress.h"

#ifndef STRESS_MASK
#define STRESS_MASK 0x3F            // all scenarios (see self_stress::Scenario)
#endif
#ifndef STRESS_GAP_MS
#define STRESS_GAP_MS 1500
#endif
#ifndef STRESS_STALL_MS
#define STRESS_STALL_MS 12000
#endif
#ifndef STRESS_BURST
#define STRESS_BURST 6
#endif
#ifndef STRESS_FLOOD
#define STRESS_FLOOD 10             // above the server's 7 sockets: exercises LRU purge
#endif
#ifndef STRESS_SQUEEZE_BYTES
#define STRESS_SQUEEZE_BYTES 40000
#endif
#ifndef STRESS_START_DELAY_MS
#define STRESS_START_DELAY_MS 20000  // let Wi-Fi, the radio worker and storage settle
#endif
#ifndef STRESS_ACCESS_CODE
#define STRESS_ACCESS_CODE ""        // set when the dashboard access code is configured
#endif

namespace gw {
namespace {
// Heavy endpoints of the Adaptive Gateway: streamed status, the gzip page,
// a LittleFS record page and an NVS-backed pairing inventory.
const char *const kPaths[] = {"/api/status", "/", "/api/records?after=0", "/api/pairing"};
char header[96];

void task(void *) {
  vTaskDelay(pdMS_TO_TICKS(STRESS_START_DELAY_MS));
  self_stress::Config c;
  c.paths = kPaths;
  c.pathCount = sizeof(kPaths) / sizeof(kPaths[0]);
  if (*STRESS_ACCESS_CODE) {
    snprintf(header, sizeof(header), "X-Commissioning-Token: %s\r\n", STRESS_ACCESS_CODE);
    c.extraHeader = header;
  }
  c.enabledMask = STRESS_MASK;
  c.gapMs = STRESS_GAP_MS;
  c.stallMs = STRESS_STALL_MS;
  c.burstCount = STRESS_BURST;
  c.floodSockets = STRESS_FLOOD;
  c.squeezeBytes = STRESS_SQUEEZE_BYTES;
  static self_stress::Engine engine(c);
  Serial.println("[Stress] self HTTP stress running (bench build, not for installation)");
  engine.run();
}
} // namespace

void startStressHarness() {
  // Core 1 beside the radio worker on purpose: a real dashboard competes with it.
  xTaskCreatePinnedToCore(task, "stress", 6144, nullptr, 1, nullptr, 1);
}
} // namespace gw
#endif
