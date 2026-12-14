// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Gateway group selection policies behind one interface (ADR-075). The
// rotation of Rotation::select stays the reproducible baseline. The
// freshness policy ranks registry positions by the expected reduction of
// information age, learned from what polls return, packs them under the
// exact frame reservation and keeps a hard revisit bound. Both policies see the same calendar,
// security, airtime and frame limits: every group passes reservationUs()
// before it is announced. Model and results:
// docs/research/FRESHNESS_SCHEDULING.md.
#include "multiclient_protocol.h"

namespace adaptive_lora::multiclient {
enum class SchedulerRule : uint8_t { ROTATION = 0, FRESHNESS = 1 };
const char* schedulerRuleName(SchedulerRule rule);
// Build option (docs/en/BUILD_OPTIONS.md): the rule the firmware's Gateway uses.
#if !defined(ADAPTIVE_LORA_SCHEDULER)
#define ADAPTIVE_LORA_SCHEDULER 0
#endif
static_assert(ADAPTIVE_LORA_SCHEDULER == 0 || ADAPTIVE_LORA_SCHEDULER == 1, "ADAPTIVE_LORA_SCHEDULER must be 0 or 1");
constexpr auto kFirmwareSchedulerRule = static_cast<SchedulerRule>(ADAPTIVE_LORA_SCHEDULER);

// What the Gateway learned about one registry position. Frames are lattice
// frames of the current session (ADR-069), so a frame difference is time.
// Turns count the frames whose Beacon the Gateway saw complete on air. Statistics decay by
// kHistoryDecay per turn, so they follow a change of reporting rate.
struct PositionHistory {
    uint32_t lastTurn = 0;           // Turn of the last roster place; 0 = never polled.
    uint32_t lastPollFrame = 0;      // Lattice frame of that turn.
    uint32_t lastDeliveryFrame = 0;  // Lattice frame of the last accepted DATA; 0 = never.
    float polls = 0;                 // Weighted roster turns.
    float productive = 0;            // Weighted turns that brought a valid Request.
    float gapFrames = 0;             // Weighted frames between consecutive turns.
    float requests = 0;              // Weighted valid Requests.
    float delivered = 0;             // Weighted deliveries after a Request.

    void turn(uint32_t frame, uint32_t turnNumber);
    void request();
    void delivery(uint32_t frame);
};
constexpr float kHistoryDecay = 1.0f / 16;

enum class GatewayDutyPricing : uint8_t { OFF, SQUARED_AGE, LINEAR_AGE };

struct FreshnessParams {
    // A position is forced into the group once this many turns passed since
    // its last one: revisitFactor times the rotation sweep length.
    uint8_t revisitFactor = 2;
    // Weight of a position: its learned reporting rate (true) or 1 (false).
    bool rateWeights = true;
    // Divide the index by the position's calendar cost. Off: in the model,
    // over 48 scenarios with seeds 1-10 and again with seeds 11-20, the
    // divisor raised the mean age in 33 and 31 (8 and 6 beyond the 95 %
    // interval, 1 and 0 the other way) and the worst Client's age in 38
    // and 35, and lowered the share of time above twice the period beyond
    // the interval in 6 and 4 (iteration 058). The calendar still limits
    // every group through packInOrder.
    bool airtimeNormalized = false;
    // Learn demand from poll outcomes (true) or assume data is always waiting.
    bool learnDemand = true;
    // Prior mean gap in frames for a position without history: optimistic,
    // so a new position is polled early and its rate is learned.
    float priorGapFrames = 1.0f;
    // Clamp the gap of the rate inversion at the rotation sweep length. A
    // position polled less often than once per sweep is mostly productive
    // when it is polled, and lost Beacons or Requests look like idle polls,
    // so the inversion at its own long gap gives a rate that falls as the
    // position is polled less: a feedback loop that starves it. With the
    // guard, such a position is weighted as if polled once per sweep.
    bool saturationGuard = true;
    // Multiply the index by the learned delivery probability.
    bool deliveryWeights = true;
    // Compare roster prefixes by expected age gain per Gateway TX time
    // when the duty budget binds.
    GatewayDutyPricing gatewayDutyPricing = GatewayDutyPricing::OFF;
};
constexpr FreshnessParams kFreshnessParams{};

struct GatewayDutyBudget {
    uint64_t availableUs = UINT64_MAX;  // Headroom under every access rule.
    bool binding = false;              // Duty headroom is scarce.
};
GatewayDutyBudget gatewayDutyBudget(uint64_t availableUs, uint64_t dutyLimitUs, uint64_t dutyUsedUs,
                                    uint64_t windowUs, uint64_t bucketUs);

// The estimates behind one position's index, exposed for tests and models.
struct FreshnessEstimate {
    float ratePerFrame = 0;     // Learned rate of productive polls (Poisson inversion).
    float pending = 0;          // Probability that a poll now brings a valid Request.
    float delivery = 0;         // Probability that a Request ends in an accepted DATA.
    float ageFrames = 0;        // Frames since the last accepted DATA.
    float packetAgeFrames = 0;  // Expected age of the freshest waiting sample.
    float costUs = 0;           // Request slot plus primary DATA slot.
    float index = 0;            // Ranking value; larger is served first.
    bool forced = false;        // Revisit bound reached.
    bool saturated = false;     // Mean gap above the sweep: rate taken at the sweep (saturationGuard).
};
// sweepFrames is the rotation sweep length, the reference gap of a
// saturated position; revisitTurns is the forced-revisit bound.
FreshnessEstimate freshnessEstimate(const PositionHistory& history, uint8_t dataSf, uint8_t requestSf,
                                    uint8_t budget, uint32_t frame, uint32_t turn, uint32_t revisitTurns,
                                    uint32_t sweepFrames, const FreshnessParams& params = kFreshnessParams);

// Sent frames one rotation sweep needs with these DATA SFs and Request SFs.
uint32_t rotationSweepFrames(uint16_t gateway, uint8_t budget, const uint8_t* profiles, const uint8_t* requestSfs,
                             uint16_t registry);

// Each position's Request SF: requestSfs[p] if it raises the SF, else
// requestSfFor(profiles[p]). False for an invalid DATA SF or Request SF.
bool resolveRequestSfs(const uint8_t* profiles, const uint8_t* requestSfs, uint16_t registry, uint8_t* out);

// The packing every ranked policy shares: walks `order` (registry positions,
// most wanted first) and adds each position whose Request slot and DATA slot
// still fit the frame under the exact reservationUs(). requestSf holds the
// resolved Request SFs. `order` must hold each of the positions 0..count-1
// exactly once; any other order gives no group. The result is sorted by ID,
// as a Beacon carries it.
Roster packInOrder(uint16_t gateway, uint8_t budget, const uint8_t* profiles, const uint8_t* requestSf,
                   const uint8_t* order, uint16_t count);

// One group for the frame that becomes turn number `turn`. Forced positions
// come first, most overdue first, then the others by index. Each candidate
// joins only if the group still fits a frame; the result is sorted by ID.
// O(N log N + N * G^2) for N registered positions and groups of G <= 8.
Roster selectFreshness(uint16_t gateway, uint8_t budget, const uint8_t* profiles, const uint8_t* requestSfs,
                       const PositionHistory* history, uint16_t registry, uint32_t frame, uint32_t turn,
                       const FreshnessParams& params = kFreshnessParams, GatewayDutyBudget duty = {});
}  // namespace adaptive_lora::multiclient
