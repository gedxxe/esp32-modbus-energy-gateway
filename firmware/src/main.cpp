// SPDX-License-Identifier: GPL-3.0-only
// Heltec WiFi LoRa 32 V3.4 gateway. The build environment selects exactly one
// SX1262 owner: Energy Station wire v1 (heltec_v3) or the Adaptive-LoRa wire v7
// Gateway (heltec_v3_adaptive / heltec_v3_adaptive_rotation).
#include "app/runtime.h"
#if defined(GATEWAY_STACK_ADAPTIVE)
#include "adaptive/runtime.h"
#endif
#if defined(GATEWAY_STRESS)
namespace gw { void startStressHarness(); }
#endif
void setup() {
  Serial.begin(115200);
#if defined(GATEWAY_STACK_ADAPTIVE)
  // The access point starts first: Adaptive-LoRa session numbers and
  // challenges need the hardware RNG with RF entropy.
  gw::startWeb();
  if (!gw::adaptive::start())
    Serial.println("OUTPUT: Adaptive runtime allocation failed; radio stopped");
#if defined(GATEWAY_STRESS)
  gw::startStressHarness();
#endif
#else
  if (!gw::startRuntime()) {
    Serial.println("OUTPUT: Runtime allocation failed; radio stopped");
    return;
  }
  gw::startWeb();
#endif
}
void loop() {
  gw::serviceWeb();
  delay(5);
}
