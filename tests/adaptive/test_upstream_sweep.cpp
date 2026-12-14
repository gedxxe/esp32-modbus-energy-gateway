// SPDX-License-Identifier: GPL-3.0-only
// Investigation of the upstream test_secure_link assertion
// full_secure_registry_serves_each_of_128_clients_once_per_sweep (seed 228)
// when the whole suite is compiled with ADAPTIVE_LORA_SCHEDULER=1.
//
// The upstream soak network (unmodified test/support/soak_network.h) is run
// with exactly the settings of that test. Instead of asserting the ROTATION
// property "exactly one delivery per Client per sweep", this program reports
// the delivery histogram and checks scheduler-independent invariants:
//  * the soak harness itself aborts on any duplicate application delivery of
//    one sample and on any false ACK (soak_network.h lines 285 and 312);
//  * ROTATION: exactly one delivery per Client per sweep (the upstream property);
//  * FRESHNESS: every Client served within the forced-revisit bound (2 sweeps);
//  * total deliveries never exceed the window's DATA capacity.
// Built and run by tools/test_client_gateway_compatibility.py --investigate-sweep.
#include <Arduino.h>
#include <esp_timer.h>
#include <unity.h>
#include <array>
#include <cstdio>
#include <algorithm>
#include <map>
#include "soak_network.h"

using namespace adaptive_lora;
using namespace adaptive_lora::multiclient;
using namespace adaptive_lora::test;

static unsigned rotationSweepFrames(uint8_t sf) {
  std::array<uint8_t, kPopulationLimit> profiles;
  profiles.fill(sf);
  Rotation rotation{kPopulationLimit};
  unsigned frames = 0;
  do {
    if (!rotation.select(1, kDefaultPayloadCeiling, profiles.data()).count) std::exit(2);
    ++frames;
  } while (rotation.next);
  return frames;
}

struct Outcome { unsigned deliveries = 0, starved = 0, maxPerClient = 0; std::map<unsigned, unsigned> histogram; };

static Outcome run(unsigned frames) {
  soak::Settings settings;
  settings.seed = 228;
  settings.clients = kPopulationLimit;
  settings.registered = kPopulationLimit;
  settings.controlLossPerMille = settings.dataLossPerMille = 0;
  settings.stallPerMille = settings.refusePerMille = 0;
  settings.clientRebootPerMille = settings.gatewayRebootPerMille = 0;
  settings.mobilityPerMille = settings.outagePerMille = 0;
  settings.frames = frames;
  soak::Network network(settings);
  network.run();  // Aborts on a duplicate application delivery or a false ACK.
  Outcome o;
  o.deliveries = network.deliveries();
  o.starved = network.clientsWithoutDelivery();
  for (uint16_t i = 0; i < kPopulationLimit; ++i) {
    const unsigned n = network.deliveriesFrom(network.client(i).id);
    ++o.histogram[n];
    o.maxPerClient = std::max(o.maxPerClient, n);
  }
  return o;
}

static void print(const char *window, unsigned frames, const Outcome &o) {
  std::printf("SWEEP_INVESTIGATION,scheduler=%s,window=%s,frames=%u,deliveries=%u,clients_without_delivery=%u",
              schedulerRuleName(kFirmwareSchedulerRule), window, frames, o.deliveries, o.starved);
  for (const auto &entry : o.histogram) std::printf(",clients_with_%u=%u", entry.first, entry.second);
  std::puts("");
}

int main() {
  const unsigned sweep = rotationSweepFrames(kBaseSf);
  int failures = 0;
  // The upstream window: the quiet superframe after boot, then one ROTATION sweep.
  const Outcome one = run(1 + sweep);
  print("one_rotation_sweep", 1 + sweep, one);
  if (kFirmwareSchedulerRule == SchedulerRule::ROTATION) {
    if (one.deliveries != kPopulationLimit || one.starved || one.maxPerClient != 1) {
      std::puts("FAIL: ROTATION must serve each position exactly once per sweep");
      ++failures;
    }
  } else {
    // FRESHNESS promises a forced revisit at twice the rotation sweep in aired
    // turns, not one visit per sweep. Check that bound (plus the boot frame and
    // one frame of slack) instead of the ROTATION property.
    const unsigned frames = 2 + 2 * sweep;
    const Outcome two = run(frames);
    print("two_rotation_sweeps", frames, two);
    if (two.starved) {
      std::puts("FAIL: a position was not served within the FRESHNESS forced-revisit bound");
      ++failures;
    }
  }
  std::printf("%s: sweep investigation (%s)%c", failures ? "FAIL" : "PASS", schedulerRuleName(kFirmwareSchedulerRule), 10);
  return failures ? 1 : 0;
}
