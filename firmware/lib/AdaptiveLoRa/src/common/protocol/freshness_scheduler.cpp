// SPDX-License-Identifier: GPL-3.0-only
#include "freshness_scheduler.h"
#include <algorithm>
#include <cmath>

namespace adaptive_lora::multiclient {
namespace {
constexpr float kMinRatePerFrame = 1.0e-4f;
constexpr float kMaxRatePerFrame = 2.0f;

bool usableGateway(uint16_t gateway) { return gateway && gateway != kGroup; }

uint8_t requestSfOf(uint8_t dataSf, const uint8_t* requestSfs, uint16_t position) {
    const uint8_t asked = requestSfs ? requestSfs[position] : kControlSf;
    return asked > requestSfFor(dataSf) ? asked : requestSfFor(dataSf);
}

// Expected age of the freshest sample that arrived in the last `gap` frames
// of a Poisson source with this rate, given that one arrived.
float freshestAge(float rate, float gap) {
    const float x = rate * gap;
    if (x < 1.0e-4f) return gap / 2;
    const float e = std::exp(-x);
    return std::max(0.0f, 1.0f / rate - gap * e / (1.0f - e));
}

float linearAgeGain(const FreshnessEstimate& estimate, const FreshnessParams& params) {
    const float rateWeight = params.rateWeights ? estimate.ratePerFrame : 1.0f;
    const float delivery = params.deliveryWeights ? estimate.delivery : 1.0f;
    return rateWeight * estimate.pending * delivery * (estimate.ageFrames - estimate.packetAgeFrames);
}

struct GroupPacking {
    Roster roster{kAdaptivePeriodUs};
    Plan plan;

    bool append(uint16_t id, uint8_t budget, uint8_t dataSf, uint8_t requestSf) {
        const uint8_t slot = roster.count++;
        ++plan.count;
        roster.nodes[slot] = {id, budget, requestSf};
        plan.slots[slot] = {1, budget, dataSf};
        if (reservationUs(plan, roster) + kAdaptiveTailUs <= roster.periodUs) return true;
        roster.nodes[slot] = {};
        --roster.count;
        --plan.count;
        return false;
    }
};

Roster canonicalGroup(Roster roster) {
    if (!roster.count) return Roster{};
    std::sort(roster.nodes, roster.nodes + roster.count,
              [](const Candidate& a, const Candidate& b) { return a.id < b.id; });
    return roster;
}

Roster packDutyPriced(uint16_t gateway, uint8_t budget, const uint8_t* profiles, const uint8_t* requestSf,
                      const uint8_t* order, uint16_t count, const float* index, const float* pending,
                      const bool* forced, uint64_t availableUs) {
    GroupPacking group;
    uint8_t bestCount = 0, bestForced = 0, forcedCount = 0;
    float groupGain = 0, noRequest = 1, bestScore = 0;
    for (uint16_t k = 0; k < count && group.roster.count < kMaxClients; ++k) {
        const uint8_t p = order[k];
        if (!group.append(registeredId(p, gateway), budget, profiles[p], requestSf[p])) continue;
        const uint8_t n = group.roster.count;
        if (gatewayFrameTxUs(n) > availableUs) break;  // Airtime is nondecreasing in roster size.
        forcedCount += forced[p];
        groupGain += index[p];
        noRequest *= 1.0f - pending[p];
        const float expectedUs = beaconAir(n) + (1.0f - noRequest) * (grantAir(n) + kAttempts * feedbackAir(n));
        const float score = groupGain / expectedUs;
        if (!bestCount || forcedCount > bestForced || (forcedCount == bestForced && score >= bestScore)) {
            bestCount = n;
            bestForced = forcedCount;
            bestScore = score;
        }
    }
    Roster result{kAdaptivePeriodUs};
    result.count = bestCount;
    std::copy_n(group.roster.nodes, bestCount, result.nodes);
    return canonicalGroup(result);
}
}  // namespace

GatewayDutyBudget gatewayDutyBudget(uint64_t availableUs, uint64_t dutyLimitUs, uint64_t dutyUsedUs,
                                    uint64_t windowUs, uint64_t bucketUs) {
    constexpr uint64_t fullFrameUs = gatewayFrameTxUs(kMaxClients);
    const uint64_t framesPerWindow = (windowUs + kAdaptivePeriodUs - 1) / kAdaptivePeriodUs;
    const uint64_t protectedFrames = 1 + (bucketUs + kAdaptivePeriodUs - 1) / kAdaptivePeriodUs;
    const uint64_t dutyLeft = dutyLimitUs - std::min(dutyLimitUs, dutyUsedUs);
    return {availableUs, dutyLimitUs < framesPerWindow * fullFrameUs && dutyLeft < protectedFrames * fullFrameUs};
}

const char* schedulerRuleName(SchedulerRule rule) {
    switch (rule) {
        case SchedulerRule::ROTATION: return "ROTATION";
        case SchedulerRule::FRESHNESS: return "FRESHNESS";
    }
    return "UNKNOWN";
}

void PositionHistory::turn(uint32_t frame, uint32_t turnNumber) {
    const float keep = 1.0f - kHistoryDecay;
    const float gap = lastTurn && frame >= lastPollFrame ? float(frame - lastPollFrame) : float(frame ? frame : 1);
    polls = polls * keep + 1.0f;
    productive *= keep;
    gapFrames = gapFrames * keep + gap;
    lastTurn = turnNumber;
    lastPollFrame = frame;
}

void PositionHistory::request() {
    const float keep = 1.0f - kHistoryDecay;
    productive = std::min(polls, productive + 1.0f);
    requests = requests * keep + 1.0f;
    delivered *= keep;
}

void PositionHistory::delivery(uint32_t frame) {
    delivered = std::min(requests, delivered + 1.0f);
    lastDeliveryFrame = frame;
}

FreshnessEstimate freshnessEstimate(const PositionHistory& h, uint8_t dataSf, uint8_t requestSf, uint8_t budget,
                                    uint32_t frame, uint32_t turn, uint32_t revisitTurns,
                                    uint32_t sweepFrames, const FreshnessParams& params) {
    FreshnessEstimate e;
    // Productive-poll rate by inverting P(productive | gap) = 1 - exp(-rate * gap)
    // at the mean gap, with half a productive poll of prior so it stays finite.
    // A position polled less often than once per sweep takes the sweep
    // length as its gap (saturationGuard).
    const float share = (h.productive + 0.5f) / (h.polls + 1.0f);
    const float ownGap = std::max(0.25f, (h.gapFrames + params.priorGapFrames) / (h.polls + 1.0f));
    e.saturated = params.saturationGuard && h.lastTurn && sweepFrames && ownGap > float(sweepFrames);
    const float meanGap = e.saturated ? float(sweepFrames) : ownGap;
    e.ratePerFrame = std::min(kMaxRatePerFrame, std::max(kMinRatePerFrame, -std::log(1.0f - share) / meanGap));
    const float gapNow = h.lastTurn && frame >= h.lastPollFrame ? float(frame - h.lastPollFrame)
                                                                : float(frame ? frame : 1);
    e.pending = params.learnDemand ? 1.0f - std::exp(-e.ratePerFrame * gapNow) : 1.0f;
    e.delivery = (h.delivered + 1.0f) / (h.requests + 2.0f);
    e.ageFrames = h.lastDeliveryFrame && frame >= h.lastDeliveryFrame ? float(frame - h.lastDeliveryFrame)
                                                                      : float(frame) + 1.0f;
    e.packetAgeFrames = std::min(e.ageFrames, freshestAge(e.ratePerFrame, gapNow));
    e.costUs = float(requestSlotUs(requestSf) + dataAir(budget, dataSf) + kSlotGuardUs);
    const float weight = params.rateWeights ? e.ratePerFrame : 1.0f;
    const float gain = std::max(0.0f, e.ageFrames * e.ageFrames - e.packetAgeFrames * e.packetAgeFrames);
    e.index = weight * e.pending * (params.deliveryWeights ? e.delivery : 1.0f) * gain;
    if (params.airtimeNormalized) e.index /= e.costUs * 1.0e-6f;
    const uint32_t waited = h.lastTurn ? turn - h.lastTurn : turn;
    e.forced = waited >= revisitTurns;
    return e;
}

uint32_t rotationSweepFrames(uint16_t gateway, uint8_t budget, const uint8_t* profiles, const uint8_t* requestSfs,
                             uint16_t registry) {
    if (!registry || registry > kPopulationLimit) return 0;
    Rotation rotation{registry};
    uint32_t frames = 0;
    do {
        if (!rotation.select(gateway, budget, profiles, requestSfs).count) return 0;
        ++frames;
    } while (rotation.next && frames <= registry);
    return frames;
}

bool resolveRequestSfs(const uint8_t* profiles, const uint8_t* requestSfs, uint16_t registry, uint8_t* out) {
    if (!profiles || !out || registry > kPopulationLimit) return false;
    for (uint16_t p = 0; p < registry; ++p) {
        if (!validDataSf(profiles[p])) return false;
        out[p] = requestSfOf(profiles[p], requestSfs, p);
        if (out[p] != kControlSf && out[p] != phy::maxDataSf) return false;
    }
    return true;
}

Roster packInOrder(uint16_t gateway, uint8_t budget, const uint8_t* profiles, const uint8_t* requestSf,
                   const uint8_t* order, uint16_t count) {
    if (!profiles || !requestSf || !order || !usableGateway(gateway) || budget > kMaxData ||
        count > kPopulationLimit)
        return Roster{};
    bool seen[kPopulationLimit]{};
    for (uint16_t k = 0; k < count; ++k) {
        if (order[k] >= count || seen[order[k]]) return Roster{};
        seen[order[k]] = true;
    }
    GroupPacking group;
    for (uint16_t k = 0; k < count && group.roster.count < kMaxClients; ++k) {
        const uint8_t p = order[k];
        if (!validDataSf(profiles[p])) return Roster{};
        group.append(registeredId(p, gateway), budget, profiles[p], requestSf[p]);
    }
    return canonicalGroup(group.roster);
}

Roster selectFreshness(uint16_t gateway, uint8_t budget, const uint8_t* profiles, const uint8_t* requestSfs,
                       const PositionHistory* history, uint16_t registry, uint32_t frame, uint32_t turn,
                       const FreshnessParams& params, GatewayDutyBudget duty) {
    if (!registry || registry > kPopulationLimit || !profiles || !history || !usableGateway(gateway) ||
        budget > kMaxData || !params.revisitFactor)
        return Roster{};
    uint8_t requestSf[kPopulationLimit];
    if (!resolveRequestSfs(profiles, requestSfs, registry, requestSf)) return Roster{};
    const uint32_t sweep = rotationSweepFrames(gateway, budget, profiles, requestSf, registry);
    if (!sweep) return Roster{};
    const uint32_t revisit = std::max<uint32_t>(2, uint32_t(params.revisitFactor) * sweep);
    const bool priceDuty = params.gatewayDutyPricing != GatewayDutyPricing::OFF && duty.binding &&
                           duty.availableUs >= gatewayFrameTxUs(1);
    const bool linear = priceDuty && params.gatewayDutyPricing == GatewayDutyPricing::LINEAR_AGE;

    float index[kPopulationLimit];
    float pending[kPopulationLimit];
    uint32_t waited[kPopulationLimit];
    bool forced[kPopulationLimit];
    uint8_t order[kPopulationLimit];
    for (uint16_t p = 0; p < registry; ++p) {
        const auto e =
            freshnessEstimate(history[p], profiles[p], requestSf[p], budget, frame, turn, revisit, sweep, params);
        const float gain = linear ? linearAgeGain(e, params) : e.index;
        index[p] = std::isfinite(gain) ? gain : 0.0f;
        if (priceDuty) pending[p] = e.pending;
        waited[p] = history[p].lastTurn ? turn - history[p].lastTurn : turn;
        forced[p] = e.forced;
        order[p] = uint8_t(p);
    }
    // Forced positions first, most overdue first; then by index. Ties go to the
    // longer wait and then the lower position, so the order is total.
    std::sort(order, order + registry, [&](uint8_t a, uint8_t b) {
        if (forced[a] != forced[b]) return forced[a];
        if (!forced[a] && index[a] != index[b]) return index[a] > index[b];
        if (waited[a] != waited[b]) return waited[a] > waited[b];
        return a < b;
    });

    if (priceDuty)
        return packDutyPriced(gateway, budget, profiles, requestSf, order, registry, index, pending, forced,
                              duty.availableUs);
    return packInOrder(gateway, budget, profiles, requestSf, order, registry);
}
}  // namespace adaptive_lora::multiclient
