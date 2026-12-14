// SPDX-License-Identifier: GPL-3.0-only
#include "adr_policy.h"
#include <algorithm>
#include <cmath>

namespace adaptive_lora {
namespace {
void clearEvidence(AdrState& state) {
    state.degradedHistory = 0;
    state.missedHistory = 0;
    state.score = 0;
}

bool probingHigher(const AdrState& state) {
    return state.probeReturn && state.desired > state.probeReturn;
}

void clearProbe(AdrState& state) {
    state.probeReturn = 0;
    state.probeStartedFrame = 0;
    state.trialLosses = 0;
}

void rollbackProbe(AdrState& state, uint32_t frame, const AdrParams& params) {
    if (probingHigher(state)) {
        state.reservedSf = std::min(state.reservedSf, state.probeReturn);
        state.recoveryFailedFrame = frame;
    }
    state.desired = state.probeReturn;
    clearProbe(state);
    state.consecutiveFirst = 0;
    clearEvidence(state);
    state.hold = params.rollbackHold;
}

bool startRecoveryProbe(AdrState& state, uint8_t candidate, uint32_t frame, const AdrParams& params) {
    if (candidate <= state.desired || candidate > phy::maxDataSf ||
        (state.recoveryFailedFrame && frame - state.recoveryFailedFrame < params.recoveryCooldown))
        return false;
    state.probeReturn = state.desired;
    state.probeStartedFrame = frame;
    state.trialLosses = 0;
    state.desired = candidate;
    state.locked = false;
    clearEvidence(state);
    return true;
}

uint8_t countMisses(uint8_t mask) {
    uint8_t count = 0;
    for (; mask; mask &= uint8_t(mask - 1)) ++count;
    return count;
}
}

void AdrEstimate::update(AdrRule rule, float sample, const AdrParams& p) {
    const bool measured = std::isfinite(sample);
    if (!ready) {
        if (measured) {
            ready = true;
            level = sample;
            variance = p.measurementVariance;
            slopeVariance = p.initialSlopeVariance;
        }
        return;
    }
    if (rule == AdrRule::MARGIN_EWMA) {
        if (measured) {
            const float residual = sample - level;
            level += p.alpha * residual;
            variance = (1 - p.alpha) * (variance + p.alpha * residual * residual);
        }
        return;
    }
    // Local linear trend with one step per eligible report and a level-only measurement.
    level += slope;
    variance += 2 * covariance + slopeVariance + p.qLevel;
    covariance += slopeVariance;
    slopeVariance += p.qSlope;
    if (!measured) return;
    const float residual = sample - level;
    const float innovationVariance = variance + p.measurementVariance;
    const float ratio = p.measurementVariance / innovationVariance;
    level += (variance / innovationVariance) * residual;
    slope += (covariance / innovationVariance) * residual;
    slopeVariance = std::max(0.0f, slopeVariance - covariance * covariance / innovationVariance);
    variance *= ratio;
    covariance *= ratio;
}

float AdrEstimate::sigma(AdrRule rule, const AdrParams& p) const {
    const float nextVariance = rule == AdrRule::MARGIN_KALMAN ?
        variance + 2 * covariance + slopeVariance + p.qLevel : variance;
    return ready ? std::sqrt(std::max(0.0f, nextVariance)) : kAdrMissingSnr;
}

float AdrEstimate::margin(AdrRule rule, uint8_t sf, const AdrParams& p) const {
    if (sf < phy::dataSf || sf > phy::maxDataSf) return kAdrMissingSnr;
    const auto index = sf - phy::dataSf;
    const float predicted = rule == AdrRule::MARGIN_KALMAN ? level + slope : level;
    return ready ? predicted + p.dataOffsetDb[index] - p.requiredSnrDb[index] - p.uncertaintyZ * sigma(rule, p) : kAdrMissingSnr;
}

AdrOutcome classifyAdr(bool requested, bool usable, bool accepted, bool retried) {
    if (!requested) return AdrOutcome::ABSENT;
    if (!usable) return AdrOutcome::EXCLUDED;
    if (!accepted) return AdrOutcome::LOST_ALL;
    return retried ? AdrOutcome::RESCUED_SAME_SF : AdrOutcome::OK_FIRST;
}

void resumeAdrAfterIdle(AdrState& state, uint32_t frame, const AdrParams& p) {
    state.desired = state.recoverySf;
    // The most recent accepted DATA is a useful candidate even if its ACK was lost.
    startRecoveryProbe(state, state.deliveredSf, frame, p);
}

bool startAdrFromRequest(AdrState& state, float requestSnr, uint32_t frame, const AdrParams& p) {
    // A session with an earlier delivery resumes from that SF instead.
    if (!p.requestStart || !std::isfinite(requestSnr) || state.probeReturn || state.deliveredSf) return false;
    uint8_t sf = phy::dataSf;
    while (sf < phy::maxDataSf && requestSnr + p.dataOffsetDb[sf - phy::dataSf] -
           p.requiredSnrDb[sf - phy::dataSf] < p.requestStartMarginDb) ++sf;
    // The trial stays temporary until a receipt confirms it, like any higher SF.
    return startRecoveryProbe(state, sf, frame, p);
}

bool hasSf9RequestMargin(float requestSnr, const AdrParams& p) {
    return std::isfinite(requestSnr) && requestSnr >= p.requiredSnrDb[phy::controlSf - phy::dataSf] + p.downMarginDb;
}

bool startAdrFromBoostedRequest(AdrState& state, float requestSnr, uint32_t frame, const AdrParams& p) {
    // Only a session without a delivery: one that delivered has an SF to
    // return to and keeps the ordinary recovery (ADR-070).
    if (state.deliveredSf || state.desired >= phy::maxDataSf) return false;
    // SNR does not depend on the SF, so this margin shows that the silent
    // turns were idle ones (ERR-121, ADR-081).
    if (hasSf9RequestMargin(requestSnr, p)) return false;
    if (probingHigher(state)) {
        // A climb already under way goes straight to the highest SF, with a
        // fresh deadline for the trial.
        state.desired = phy::maxDataSf;
        state.probeStartedFrame = frame;
        state.trialLosses = 0;
        state.locked = false;
        clearEvidence(state);
        return true;
    }
    return startRecoveryProbe(state, phy::maxDataSf, frame, p);
}

bool applyAdrReceipt(AdrState& state, uint32_t receipt) {
    state.acknowledgedSf = receipt && receipt == state.deliveredFrame ? state.deliveredSf : 0;
    // A higher acknowledged SF is safe to remember. Lowering the hint requires a lock.
    state.recoverySf = std::max(state.recoverySf, state.acknowledgedSf);
    const auto deliveredOpportunity = state.deliveredOpportunity;
    if (!probingHigher(state) || state.acknowledgedSf != state.desired || deliveredOpportunity < state.probeStartedFrame)
        return false;
    clearProbe(state);
    return true;
}

bool expireAdrProbe(AdrState& state, uint32_t frame, const AdrParams& p) {
    if (!state.probeReturn || frame - state.probeStartedFrame <= p.probeReceiptLimit) return false;
    rollbackProbe(state, frame, p);
    return true;
}

AdrReview reviewAdr(AdrState& state, AdrRule rule, uint8_t sf, uint32_t frame,
                    const AdrObservation& obs, const AdrParams& p) {
    if (obs.outcome == AdrOutcome::ABSENT || obs.outcome == AdrOutcome::EXCLUDED) return {"observe"};
    if (sf < phy::dataSf || sf > phy::maxDataSf) return {"invalid_sf"};
    const bool legacy = rule == AdrRule::LEGACY;
    const bool first = obs.outcome == AdrOutcome::OK_FIRST;
    const bool primaryMiss = obs.outcome == AdrOutcome::PRIMARY_MISS;
    const bool lost = primaryMiss || obs.outcome == AdrOutcome::LOST_ALL;
    const auto index = sf - phy::dataSf;
    // The Gateway cannot tell whether the Client received a Grant or transmitted DATA.
    const bool weakRequest = std::isfinite(obs.requestSnr) &&
        obs.requestSnr + p.dataOffsetDb[index] - p.requiredSnrDb[index] < p.upMarginDb;
    const bool unconfirmedLoss = lost && (primaryMiss || !weakRequest);
    const bool clientConfirmed = state.acknowledgedSf == sf;
    if (state.observedSf != sf) {
        state.observedSf = sf;
        state.consecutiveFirst = 0;
        state.filteredSnr = kAdrMissingSnr;
        clearEvidence(state);
    }
    if (!legacy) {
        const float sample = std::isfinite(obs.requestSnr) ? obs.requestSnr : obs.dataSnr - p.dataOffsetDb[index];
        state.estimate.update(rule, sample, p);
        const float weight = first || unconfirmedLoss ? 0.0f : lost ? p.lostWeight : p.rescuedWeight;
        state.score = p.decay * state.score + weight;
    }
    const bool higherTrial = probingHigher(state);
    if (higherTrial) {
        const bool admitted = sf == state.desired;
        const bool expired = frame - state.probeStartedFrame >= p.probeReceiptLimit;
        // The rotation forms the next group around the desired SF, so a Grant
        // limited by this group's budget is not a failed trial (ERR-095). Keep
        // the trial without a cooldown until its deadline.
        if (!admitted && !expired) return {"recovery_budget"};
        // The Gateway cannot tell a lost Grant from lost DATA. At the highest
        // SF, keep the trial while the Request margin supports that SF. A
        // session that never delivered has no lower SF to return to, so it
        // keeps the trial until the deadline (ERR-095).
        const bool retryMax = admitted && lost && sf == phy::maxDataSf && unconfirmedLoss &&
            (!state.deliveredSf || ++state.trialLosses < p.maxSfTrialLosses);
        if (!admitted || expired || (lost && sf == phy::maxDataSf && !retryMax)) {
            rollbackProbe(state, frame, p);
            return {admitted ? "recovery_failed" : "recovery_budget", AdrDecision::ROLLBACK};
        }
        if (retryMax) return {"recovery_retry"};
        if (lost) {
            ++state.desired;
            return {"recovery_next", AdrDecision::UP};
        }
    }
    if (sf != state.desired) {
        if (!first) state.consecutiveFirst = 0;
        else {
            if (state.consecutiveFirst < p.confirmations) ++state.consecutiveFirst;
            if (state.consecutiveFirst >= p.confirmations && clientConfirmed) {
                state.desired = sf;
                state.recoverySf = sf;
                state.locked = true;
                return {"locked_within_budget"};
            }
        }
        return {"budget_limited"};
    }
    if (!higherTrial && state.probeReturn && (!first ||
        (!clientConfirmed && frame - state.probeStartedFrame >= p.probeReceiptLimit))) {
        const float score = state.score;
        rollbackProbe(state, frame, p);
        return {first ? "probe_no_receipt" : "rollback", AdrDecision::ROLLBACK, score};
    }
    const unsigned mask = (1u << p.legacyWindow) - 1u;
    if (legacy)
        state.degradedHistory = uint8_t(((state.degradedHistory << 1) | (!first && !unconfirmedLoss)) & mask);
    state.missedHistory = uint8_t(((state.missedHistory << 1) | lost) & mask);
    if (!first) {
        state.consecutiveFirst = 0;
        if (higherTrial) return {"recovery_wait_ack"};
        const bool weak = !unconfirmedLoss && (legacy ? countMisses(state.degradedHistory) >= p.legacyMisses :
            state.score >= p.upScore && state.estimate.margin(rule, sf, p) < p.upMarginDb);
        // Until the session delivers once, one usable miss starts the climb
        // unless the Request margin is good enough to try a lower SF. Under
        // rotation each review is one sweep, and a Request SNR that overstates
        // the DATA reach would otherwise cost two sweeps (ERR-095).
        const bool thinMargin = !std::isfinite(obs.requestSnr) ||
            obs.requestSnr + p.dataOffsetDb[index] - p.requiredSnrDb[index] < p.downMarginDb;
        const unsigned needed = state.deliveredSf || !thinMargin ? p.legacyMisses : p.freshMisses;
        const bool missing = lost && countMisses(state.missedHistory) >= needed;
        if (weak || missing) {
            const float score = state.score;
            if (sf == phy::maxDataSf) {
                state.locked = false;
                clearEvidence(state);
                return {"ceiling", AdrDecision::HOLD, score};
            }
            if (startRecoveryProbe(state, uint8_t(sf + 1), frame, p))
                return {weak ? "step_up" : "recovery_probe", AdrDecision::UP, score};
            return {"recovery_cooldown"};
        }
        if (primaryMiss) return {"primary_loss"};
        return {unconfirmedLoss ? "loss_unconfirmed" : "observe"};
    }

    if (legacy && std::isfinite(obs.dataSnr)) {
        state.filteredSnr = std::isfinite(state.filteredSnr) ?
            (1 - p.alpha) * state.filteredSnr + p.alpha * obs.dataSnr : obs.dataSnr;
    }
    if (state.consecutiveFirst < p.firstBeforeProbe) ++state.consecutiveFirst;
    if (higherTrial) return {"recovery_wait_ack"};
    const char* action = "observe";
    if (state.consecutiveFirst >= p.confirmations && !state.locked && clientConfirmed) {
        clearProbe(state);
        state.reservedSf = state.desired;
        state.recoverySf = sf;
        state.locked = true;
        action = "locked";
    }
    if (state.hold) --state.hold;
    else if (state.locked && clientConfirmed && sf > phy::dataSf && state.consecutiveFirst >= p.firstBeforeProbe) {
        const bool enoughMargin = legacy ? state.filteredSnr >= p.legacyProbeSnrDb[sf - phy::dataSf - 1] :
            state.estimate.margin(rule, uint8_t(sf - 1), p) >= p.downMarginDb;
        if (enoughMargin) {
            state.probeReturn = state.desired--;
            state.probeStartedFrame = frame;
            state.consecutiveFirst = 0;
            state.locked = false;
            return {"probe_lower", AdrDecision::DOWN};
        }
    }
    return {action};
}

const char* adrRuleName(AdrRule rule) {
    switch (rule) {
        case AdrRule::LEGACY: return "LEGACY";
        case AdrRule::MARGIN_EWMA: return "MARGIN_EWMA";
        case AdrRule::MARGIN_KALMAN: return "MARGIN_KALMAN";
    }
    return "UNKNOWN";
}

const char* adrOutcomeName(AdrOutcome outcome) {
    switch (outcome) {
        case AdrOutcome::ABSENT: return "ABSENT";
        case AdrOutcome::OK_FIRST: return "OK_FIRST";
        case AdrOutcome::RESCUED_SAME_SF: return "RESCUED_SAME_SF";
        case AdrOutcome::LOST_ALL: return "LOST_ALL";
        case AdrOutcome::PRIMARY_MISS: return "PRIMARY_MISS";
        case AdrOutcome::EXCLUDED: return "EXCLUDED";
    }
    return "UNKNOWN";
}

const char* adrDecisionName(AdrDecision decision) {
    switch (decision) {
        case AdrDecision::HOLD: return "hold";
        case AdrDecision::UP: return "up";
        case AdrDecision::DOWN: return "down";
        case AdrDecision::ROLLBACK: return "rollback";
    }
    return "unknown";
}

const char* adrOptionsName() {
    static constexpr const char* names[] = {
        "none", "request_sf_start", "early_downshift", "request_sf_start+early_downshift", "sf10_retry",
        "request_sf_start+sf10_retry", "early_downshift+sf10_retry", "request_sf_start+early_downshift+sf10_retry"};
    return names[ADAPTIVE_LORA_REQUEST_SF_START | ADAPTIVE_LORA_EARLY_DOWNSHIFT << 1 | ADAPTIVE_LORA_SF10_RETRY << 2];
}
}
