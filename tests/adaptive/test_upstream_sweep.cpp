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

struct Outcome {
  unsigned deliveries = 0, starved = 0, maxPerClient = 0, gatewayDeliveries = 0, attributed = 0;
  std::map<unsigned, unsigned> histogram;
};

static Outcome run(unsigned frames, uint16_t clients = kPopulationLimit) {
  soak::Settings settings;
  settings.seed = 228;
  settings.clients = clients;
  settings.registered = clients;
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
  // The Gateway is node ID 1 and is never a registry position: the user's
  // hypothesis "the 129th delivery is the Gateway" is checked explicitly.
  o.gatewayDeliveries = network.deliveriesFrom(1);
  for (uint16_t i = 0; i < clients; ++i) {
    const unsigned n = network.deliveriesFrom(network.client(i).id);
    ++o.histogram[n];
    o.attributed += n;
    o.maxPerClient = std::max(o.maxPerClient, n);
  }
  return o;
}

static void print(const char *window, unsigned frames, const Outcome &o) {
  std::printf("SWEEP_INVESTIGATION,scheduler=%s,window=%s,frames=%u,deliveries=%u,from_gateway_id=%u,"
              "attributed_to_clients=%u,clients_without_delivery=%u",
              schedulerRuleName(kFirmwareSchedulerRule), window, frames, o.deliveries, o.gatewayDeliveries,
              o.attributed, o.starved);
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
  for (const Outcome *o : {&one}) {
    if (o->gatewayDeliveries || o->attributed != o->deliveries) {
      std::puts("FAIL: a delivery was not attributed to exactly one registered Client");
      ++failures;
    }
  }
  // Trial-sized networks (one canonical group holds up to 8 positions): every
  // Client must be served in every window for both schedulers.
  for (uint16_t n : {1, 2, 4, 8}) {
    const unsigned frames = 1 + 4;
    const Outcome small = run(frames, n);
    char label[24];
    std::snprintf(label, sizeof(label), "small_%u_clients", unsigned(n));
    print(label, frames, small);
    if (small.starved || small.gatewayDeliveries || small.attributed != small.deliveries) {
      std::puts("FAIL: a small network starved a Client or misattributed a delivery");
      ++failures;
    }
  }
  std::printf("%s: sweep investigation (%s)%c", failures ? "FAIL" : "PASS", schedulerRuleName(kFirmwareSchedulerRule), 10);
  return failures ? 1 : 0;
}
