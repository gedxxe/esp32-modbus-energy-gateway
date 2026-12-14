// SPDX-License-Identifier: GPL-3.0-only
#include "multiclient_link.h"
#include "common/radio/radio_driver.h"
#include <algorithm>
#include <esp_timer.h>
#include "radio_config.h"
#include <cinttypes>
#include <cmath>
#include <cstdio>

namespace adaptive_lora {
using namespace multiclient;
namespace {
#ifndef ADAPTIVE_LORA_GATEWAY_DUTY_PRICING
#define ADAPTIVE_LORA_GATEWAY_DUTY_PRICING 0
#endif
static_assert(ADAPTIVE_LORA_GATEWAY_DUTY_PRICING >= 0 && ADAPTIVE_LORA_GATEWAY_DUTY_PRICING <= 2,
              "ADAPTIVE_LORA_GATEWAY_DUTY_PRICING must be 0, 1 or 2");
constexpr auto kDutyPricing = static_cast<GatewayDutyPricing>(ADAPTIVE_LORA_GATEWAY_DUTY_PRICING);
constexpr uint8_t kAdrIdleFrames = kAdrParams.idleFrames;
constexpr uint32_t kRetuneRetryUs = 5000;
// The start of a Beacon that ended at end, from its airtime.
uint64_t beaconStart(uint64_t end, uint8_t count) {
    const uint64_t air = beaconAir(count);
    return end > air ? end - air : 0;
}

void formatAdrNumber(char (&buffer)[16], float value) {
    if (std::isfinite(value)) std::snprintf(buffer, sizeof(buffer), "%.4g", value);
    else std::memcpy(buffer, "N/A", sizeof("N/A"));
}
}

MulticlientLink::MulticlientLink(const DeviceConfig& c, RadioTransport& radio, SerialLogger& log,
                                 PayloadPort& payload, uint16_t registered, uint8_t payloadCeiling,
                                 SecureLink& security, bool adaptDataSf, AdrRule adrRule,
                                 SchedulerRule scheduler)
    : security_(security), config_(c), radio_(radio), log_(log), payload_(payload), adaptDataSf_(adaptDataSf), adrRule_(adrRule), rotation_{registered}, payloadCeiling_(payloadCeiling), scheduler_(scheduler) {
    validConfig_ = !validateConfig(c) && registered && registered <= kPopulationLimit &&
        payloadCeiling <= kMaxData &&
        (c.role == DeviceRole::GATEWAY || registeredClient(c.nodeId, c.gatewayId, registered));
    roster_.periodUs = kAdaptivePeriodUs;
}

MulticlientLink::MulticlientLink(const DeviceConfig& c, RadioDriver& radio, SerialLogger& log,
                               PayloadPort& payload, uint16_t registered, uint8_t payloadCeiling,
                               SecureLink& security, bool adaptDataSf, AdrRule adrRule, SchedulerRule scheduler)
    : MulticlientLink(c, static_cast<RadioTransport&>(radio), log, payload, registered, payloadCeiling, security,
                      adaptDataSf, adrRule, scheduler) {
    if (kDutyPricing != GatewayDutyPricing::OFF) gatewayAirtime_ = &radio.airtime();
}

size_t MulticlientLink::adrIndex(uint8_t slot) const {
    return registryPosition(roster_.nodes[slot].id, config_.gatewayId);
}

uint32_t MulticlientLink::opportunity(uint8_t slot) const {
    return opportunities_[adrIndex(slot)];
}

void MulticlientLink::noteSinkResult(SinkResult stage, uint64_t startedAt) {
    const auto elapsed = static_cast<uint64_t>(esp_timer_get_time()) - startedAt;
    const uint32_t bounded = elapsed > UINT32_MAX ? uint32_t(UINT32_MAX) : static_cast<uint32_t>(elapsed);
    telemetry_.worstSinkUs = std::max(telemetry_.worstSinkUs, bounded);
    if (stage == SinkResult::PERSISTED) ++telemetry_.persisted;
    if (stage == SinkResult::DUPLICATE) ++telemetry_.recordDuplicates;
}

// Health only: a roster turn whose Beacon went on air and brought no valid
// Request. A Gateway failure before the Beacon never counts against a Client.
void MulticlientLink::reviewReachability() {
    if (requestWindowOpen_) {
        for (uint8_t i = 0; i < roster_.count && i < plan_.count; ++i) {
            auto& silent = silentTurns_[adrIndex(i)];
            if (plan_.slots[i].boot) silent = 0;
            else if (silent < UINT8_MAX) ++silent;
        }
    }
    requestWindowOpen_ = false;
    uint16_t count = 0, first = 0;
    for (uint16_t p = 0; p < rotation_.count; ++p) {
        if (silentTurns_[p] < kUnreachableTurns) continue;
        if (!count) first = registeredId(p, config_.gatewayId);
        ++count;
    }
    telemetry_.unreachableClients = count;
    telemetry_.firstUnreachable = first;
}

void MulticlientLink::radioRestarted() {
    // RadioDriver::begin leaves the radio idle at the base DATA SF.
    radioSf_ = kBaseSf;
    phyReadinessPending_ = false;
    nextRetune_ = 0;
    nextRecovery_ = 0;
    frameTimingOk_ = false;
}

// The group for lattice frame `frame`, which becomes turn turns_ + 1. Both
// rules see the same DATA SFs, Request SFs, payload ceiling and frame limit.
Roster MulticlientLink::nextGroup(Rotation& rotation, uint32_t frame, uint64_t now) const {
    uint8_t profiles[kPopulationLimit];
    uint8_t requestSfs[kPopulationLimit];
    for (uint16_t i = 0; i < rotation.count; ++i) {
        profiles[i] = std::max(adr_[i].desired, adr_[i].reservedSf);
        requestSfs[i] = boostRequest(silentTurns_[i]) || requestHold_[i] ? phy::maxDataSf : kControlSf;
    }
    if (scheduler_ == SchedulerRule::FRESHNESS) {
        auto params = kFreshnessParams;
        GatewayDutyBudget duty;
        if (gatewayAirtime_ && gatewayAirtime_->windowUs(0)) {
            const auto window = gatewayAirtime_->windowUs(0);
            const auto available = gatewayAirtime_->availableUs(now);
            const auto frameCredit = available > kTxTimeoutUs ? available - kTxTimeoutUs : 0;
            duty = gatewayDutyBudget(frameCredit, gatewayAirtime_->limitUs(0),
                                     gatewayAirtime_->usedUs(0, now), window, regulatory::airtimeBucketUs(window));
            params.gatewayDutyPricing = kDutyPricing;
        }
        return selectFreshness(config_.gatewayId, payloadCeiling_, profiles, requestSfs, history_, rotation.count,
                               frame, turns_ + 1, params, duty);
    }
    return rotation.select(config_.gatewayId, payloadCeiling_, profiles, requestSfs);
}

// Only an on-time Beacon completion counts toward a position's revisit
// bound, Request hold and ADR deadline (ADR-075, ERR-120).
void MulticlientLink::commitGroupTurn() {
    rotation_.next = sealedNext_;
    ++turns_;
    for (uint8_t i = 0; i < roster_.count; ++i) {
        const auto position = adrIndex(i);
        const auto turn = ++opportunities_[position];
        auto& hold = requestHold_[position];
        if (hold) --hold;
        history_[position].turn(frameId_, turns_);
        if (adaptDataSf_ && expireAdrProbe(adr_[position], turn)) {
            char line[96];
            std::snprintf(line, sizeof(line), "event=ADR_PROBE,frame_id=%" PRIu32
                ",node_id=%u,result=expired", frameId_, unsigned(roster_.nodes[i].id));
            log_.text(line);
        }
    }
}

MulticlientTelemetry MulticlientLink::telemetry() const {
    auto snapshot = telemetry_;
    snapshot.frame = frameId_;
    snapshot.periodUs = roster_.periodUs;
    snapshot.session = config_.role == DeviceRole::GATEWAY ? boot_ : gatewayBoot_;
    return snapshot;
}

// Frame N of a session starts (N - anchorFrame) periods after the anchor
// Beacon, within the launch spread and the clock drift over that gap
// (ADR-069). An anchor older than kBeaconAnchorLifetimeUs no longer bounds
// the time, so a newer frame ID alone suffices.
bool MulticlientLink::beaconOnLattice(uint64_t start, uint32_t frame, uint64_t anchorStart, uint32_t anchorFrame,
                                      uint64_t anchorAt, uint64_t now) {
    if (frame <= anchorFrame) return false;
    if (now >= anchorAt && now - anchorAt >= kBeaconAnchorLifetimeUs) return true;
    const uint64_t gap = uint64_t(frame - anchorFrame) * kAdaptivePeriodUs;
    const uint64_t expected = anchorStart + gap;
    const uint64_t deviation = start > expected ? start - expected : expected - start;
    return deviation <= beaconToleranceUs(gap);
}

bool MulticlientLink::searchingForBeacon(uint64_t now) const {
    return config_.role == DeviceRole::CLIENT &&
        (!gatewayBoot_ || now >= beaconAt_ + roster_.periodUs + kSlotGuardUs / 2 + kSignedDelayUs);
}

bool MulticlientLink::safeToRefreshDisplay(uint64_t now, uint32_t stepBudgetUs) const {
    if (phase_ != Phase::WAIT || radio_.transmitting()) return false;
    // In search, RX stays armed and there are no local TX slots to protect.
    // FirmwareRuntime polls the radio between the bounded display steps.
    if (!boot_ || searchingForBeacon(now)) return true;
    // Local completion does not make peer slots available for display work.
    return now >= displayQuietAt_ && now < displayQuietUntil_ &&
        displayQuietUntil_ - now >= uint64_t(stepBudgetUs) + kSlotGuardUs / 2;
}

void MulticlientLink::observePeer(uint64_t now, uint16_t peer, const RadioEvent& event) {
    telemetry_.peer = {true, event.metrics, peer, now, event.rssi, event.snr};
    telemetry_.peerPeriodUs = roster_.periodUs;
}

void MulticlientLink::logLinkSamples(bool timingOk) {
    for (uint8_t i = 0; i < plan_.count; ++i) {
        const auto& slot = plan_.slots[i];
        const auto& rx = received_[i];
        const char* outcome = rx.result == Reception::NONE ? "missed" : rx.retried ? "retry" : "first";
        const char* application = rx.result == Reception::NONE ? "n/a" :
            rx.result == Reception::ACCEPTED ? "accepted" : "refused";
        char metrics[48] = "rssi_dbm=N/A,snr_db=N/A";
        if (rx.metrics && std::isfinite(rx.rssi) && std::isfinite(rx.snr))
            std::snprintf(metrics, sizeof(metrics), "rssi_dbm=%.4g,snr_db=%.4g", rx.rssi, rx.snr);
        // A line that fills this buffer was cut by snprintf. SerialLogger
        // needs one more byte for the newline, so it counts such a line as
        // dropped instead of queueing a partial record (ERR-094).
        char line[kLogLineBytes];
        const bool sampleTimingOk = timingOk && !rx.rxWindowUnobserved;
        // Later timing faults cannot erase a completed observation of the primary slot.
        const bool primaryOnly = !sampleTimingOk && rx.primaryMiss && rx.result == Reception::NONE;
        const AdrObservation obs{primaryOnly ? AdrOutcome::PRIMARY_MISS :
                                 classifyAdr(slot.boot != 0, sampleTimingOk && rx.result != Reception::REFUSED,
                                             rx.result == Reception::ACCEPTED, rx.retried),
                                 rx.requestSnr, rx.metrics && rx.result == Reception::ACCEPTED ? rx.snr : kAdrMissingSnr};
        AdrReview review{"observe"};
        if (!slot.boot) review.action = "absent";
        else if (!timingOk && !primaryOnly) review.action = "timing_invalid";
        else if (rx.rxWindowUnobserved && !primaryOnly) review.action = "rx_window_unobserved";
        else if (!adaptDataSf_) review.action = "fixed_sf";
        else if (rx.result == Reception::REFUSED) review.action = "app_refused";
        else review = reviewAdr(adr_[adrIndex(i)], adrRule_, slot.sf, opportunity(i), obs);
        if (rx.recoveryConfirmed && review.decision == AdrDecision::HOLD)
            review.action = "recovery_confirmed";
        const auto& adr = adr_[adrIndex(i)];
        std::snprintf(line, sizeof(line), "event=V3_LINK_SAMPLE,network_id=%u,gateway_id=%u,gateway_boot=%" PRIu32
            ",frame_id=%" PRIu32 ",source_id=%u,client_boot=%" PRIu32 ",sf=%u,outcome=%s,app=%s,%s",
            unsigned(config_.networkId), unsigned(config_.nodeId), boot_, frameId_, unsigned(roster_.nodes[i].id),
            plan_.slots[i].boot, unsigned(plan_.slots[i].sf), outcome, application, metrics);
        auto prefix = std::strlen(line);
        std::snprintf(line + prefix, sizeof(line) - prefix, ",next_sf=%u,locked=%u,adr=%s",
            unsigned(adr.desired), unsigned(adr.locked), review.action);
        prefix = std::strlen(line);
        char rxTime[24] = "N/A";
        if (rx.result != Reception::NONE)
            std::snprintf(rxTime, sizeof(rxTime), "%" PRIu64, rx.completedAt);
        std::snprintf(line + prefix, sizeof(line) - prefix, ",timing=%s,payload_bytes=%u,rx_us=%s",
            sampleTimingOk ? "ok" : "invalid", unsigned(plan_.slots[i].bytes), rxTime);
        const auto end = std::strlen(line);
        logAdrFields(line + end, sizeof(line) - end, i, obs, review);
        log_.text(line);
    }
}

void MulticlientLink::logAdrFields(char* buffer, size_t size, uint8_t i, const AdrObservation& obs,
                                 const AdrReview& review) const {
    const auto& state = adr_[adrIndex(i)];
    const bool present = obs.outcome != AdrOutcome::ABSENT;
    const bool marginRule = adaptDataSf_ && adrRule_ != AdrRule::LEGACY;
    const auto& estimate = state.estimate;
    char request[16], data[16], level[16], slope[16], sigma[16], margin[16], score[16];
    formatAdrNumber(request, obs.requestSnr);
    formatAdrNumber(data, obs.dataSnr);
    formatAdrNumber(level, present && adaptDataSf_ ?
        (marginRule && estimate.ready ? estimate.level : state.filteredSnr) : kAdrMissingSnr);
    formatAdrNumber(slope, present && marginRule && estimate.ready ? estimate.slope : kAdrMissingSnr);
    formatAdrNumber(sigma, present && marginRule ? estimate.sigma(adrRule_, kAdrParams) : kAdrMissingSnr);
    formatAdrNumber(margin, present && marginRule ? estimate.margin(adrRule_, plan_.slots[i].sf, kAdrParams) : kAdrMissingSnr);
    formatAdrNumber(score, present && marginRule ?
        (std::isfinite(review.decisionScore) ? review.decisionScore : state.score) : kAdrMissingSnr);
    std::snprintf(buffer, size,
        ",node_id=%u,class=%s,snr_req=%s,snr_data=%s,level=%s,slope=%s,sigma=%s,margin=%s,score=%s,decision=%s,rule=%s,params_version=%u",
        unsigned(roster_.nodes[i].id), adrOutcomeName(obs.outcome), request, data, level, slope, sigma, margin,
        score, adrDecisionName(review.decision), adaptDataSf_ ? adrRuleName(adrRule_) : "FIXED_SF", unsigned(kAdrParams.version));
}

bool MulticlientLink::prepareSf(uint8_t sf, uint64_t now) {
    if (radioSf_ == sf) return true;
    if (radio_.transmitting() || now < nextRetune_) return false;
    const int16_t code = radio_.setSpreadingFactor(sf);
    radioSf_ = code ? 0 : sf;
    phyReadinessPending_ = !code;
    phyRequestedAt_ = now;
    if (!code) ++telemetry_.retunes;
    if (code) {
        nextRetune_ = now + kRetuneRetryUs;
        frameTimingOk_ = false;
        ++telemetry_.radioErrors;
        log_.event("ADR_RADIO", "retune_error", nullptr, nullptr, code);
    }
    // Radio SPI and RX rearm take time. Launch decisions use the next loop clock.
    return false;
}

// Outside DATA the radio stays at the control SF, except around a Request
// slot whose position sends at SF10 (ADR-070): the Gateway listens to each
// Request slot at its SF, and a Client retunes for its own Request.
uint8_t MulticlientLink::controlPhaseSf(uint64_t now) const {
    if (phase_ != Phase::REQUEST || !roster_.count) return kControlSf;
    if (config_.role == DeviceRole::CLIENT) {
        if (index_ >= roster_.count) return kControlSf;
        return now + kRetuneLeadUs >= beaconAt_ + roster_.requestStart(index_) ? roster_.nodes[index_].requestSf
                                                                                : kControlSf;
    }
    if (now + kRetuneLeadUs >= beaconAt_ + roster_.grantStart()) return kControlSf;
    uint8_t sf = kControlSf;
    for (uint8_t i = 0; i < roster_.count; ++i) {
        if (now + kRetuneLeadUs < beaconAt_ + roster_.requestStart(i)) break;
        sf = roster_.nodes[i].requestSf;
    }
    return sf;
}

void MulticlientLink::invalidatePrimaryRx(uint64_t at) {
    if (config_.role != DeviceRole::GATEWAY || phase_ != Phase::DATA || round_) return;
    for (uint8_t i = 0; i < plan_.count; ++i) {
        const auto bit = slotBit(i);
        if (!(rxReadyMask_ & bit)) continue;
        const auto& slot = plan_.slots[i];
        const auto start = dataAt_ + plan_.dataStart(0, i, mask_);
        if (at >= start && at - start < dataAir(slot.bytes, slot.sf) + kSlotGuardUs / 2) {
            rxReadyMask_ &= uint8_t(~bit);
            return;
        }
    }
}

void MulticlientLink::trackAdrSession(uint8_t i, uint32_t clientBoot, float requestSnr) {
    auto& state = adr_[adrIndex(i)];
    if (clientBoot && state.boot != clientBoot) {
        state = {};
    } else if (state.lastRequest && opportunity(i) - state.lastRequest >= kAdrIdleFrames) {
        // Free airtime and discard old samples. Preserve the session and
        // last delivery so the next Request can still report its receipt.
        AdrState inactive;
        inactive.boot = state.boot;
        inactive.deliveredFrame = state.deliveredFrame;
        inactive.deliveredOpportunity = state.deliveredOpportunity;
        inactive.deliveredSf = state.deliveredSf;
        inactive.recoverySf = state.recoverySf;
        inactive.recoveryFailedFrame = state.recoveryFailedFrame;
        state = inactive;
    }
    if (clientBoot) {
        if (!state.lastRequest) {
            resumeAdrAfterIdle(state, opportunity(i));
            startAdrFromRequest(state, requestSnr, opportunity(i));
        }
        state.boot = clientBoot;
        state.lastRequest = opportunity(i);
    }
}

void MulticlientLink::admitProfiles() {
    // Reserve the full roster at its declared payload ceilings, including
    // inactive Clients and rollback profiles. A new probe cannot take the
    // budget reserved for a peer, even if that peer requests more bytes later.
    Plan reserved;
    reserved.count = roster_.count;
    for (uint8_t i = 0; i < plan_.count; ++i) {
        // Requesters were tracked when their Request arrived, so this call
        // changes only positions without a Request in this frame.
        trackAdrSession(i, plan_.slots[i].boot);
        reserved.slots[i] = {1, roster_.nodes[i].budget, adr_[adrIndex(i)].reservedSf};
    }
    // Rotate only the first choice among unreserved upgrades.
    for (uint8_t step = 0; step < plan_.count; ++step) {
        const auto i = uint8_t((frameId_ % plan_.count + step) % plan_.count);
        auto& slot = plan_.slots[i];
        if (!slot.boot) continue;
        auto& state = adr_[adrIndex(i)];
        while (state.reservedSf < state.desired) {
            ++reserved.slots[i].sf;
            if (!reserved.matches(roster_)) {
                --reserved.slots[i].sf;
                break;
            }
            ++state.reservedSf;
        }
        slot.sf = state.desired < state.reservedSf ? state.desired : state.reservedSf;
    }
}

Frame MulticlientLink::frame(MessageType type, uint16_t sequence) const {
    Frame f;
    f.type = type;
    f.networkId = config_.networkId;
    f.sourceId = config_.nodeId;
    f.destinationId = config_.role == DeviceRole::GATEWAY ? kGroup : config_.gatewayId;
    f.bootId = boot_;
    f.frameId = frameId_;
    f.sequence = sequence;
    f.configVersion = configVersion_;
    f.scheduleVersion = kScheduleVersion;
    return f;
}

bool MulticlientLink::seal(const Frame& f, uint8_t* bytes, size_t& length, const char* event) {
    const auto cryptoStart = static_cast<uint64_t>(esp_timer_get_time());
    if (!security_.seal(f, roster_, index_, bytes, length)) {
        log_.event(event, "security_seal_failed", &f);
        return false;
    }
    const auto end = static_cast<uint64_t>(esp_timer_get_time());
    telemetry_.worstCryptoTxUs = std::max(telemetry_.worstCryptoTxUs, uint32_t(end - cryptoStart));
    return true;
}

bool MulticlientLink::send(const Frame& f, uint64_t now, const char* event, uint64_t slotStart) {
    uint8_t bytes[kRadioPacketLimit];
    size_t length = 0;
    if (!seal(f, bytes, length, event)) return false;
    now = std::max(now, static_cast<uint64_t>(esp_timer_get_time()));
    const auto limit = config_.role == DeviceRole::GATEWAY ? kControlLaunchUs : kLaunchUs;
    if (!launchWindow(now, slotStart, limit)) {
        ++telemetry_.cryptoLate;
        log_.event(event, "security_launch_late", &f, nullptr, 0, 0, radioSf_);
        return false;
    }
    return transmit(f, bytes, length, now, event, slotStart, limit);
}

bool MulticlientLink::transmit(const Frame& f, const uint8_t* bytes, size_t length, uint64_t now,
                               const char* event, uint64_t slotStart, uint32_t limit) {
    const uint64_t launchBeforeUs = slotStart + limit;
    if (!radio_.healthy() || radio_.transmitting()) {
        ++telemetry_.radioErrors;
        log_.event(event, "radio_unavailable", &f);
        return false;
    }
    const int16_t code = radio_.transmit(bytes, length, now, launchBeforeUs);
    if (code == radio_status::txLaunchExpired) {
        log_.event(event, "radio_launch_late", &f, nullptr, code, 0, radioSf_);
        return false;
    }
    if (code == radio_status::txAirtimeRefused) {
        telemetry_.airtimeWaiting = true;
        log_.event(event, "airtime_refused", &f, nullptr, code, airAtSf(length, radioSf_), radioSf_);
        return false;
    }
    if (code) ++telemetry_.radioErrors;
    else telemetry_.airtimeWaiting = false;
    log_.event(event, code ? "tx_error" : "started", &f, nullptr, code,
               airAtSf(length, radioSf_), radioSf_);
    return !code;
}

// A Beacon never starts before its lattice point; a delay only moves a copy
// later. A newer frame that starts before the point an unconfirmed anchor
// predicts, by more than the tolerance, therefore shows that the anchor came
// from a stale copy of an older Beacon, for example the first Beacon after a
// reset. Without this every live Beacon misses that lattice until the anchor
// expires an hour later (ERR-119, ADR-079). A delayed copy still fails the
// lattice (ERR-103), and a confirmed anchor stays strict.
bool MulticlientLink::replacesUnconfirmedAnchor(uint64_t start, uint32_t frame) const {
    if (security_.candidateConfirmed() || frame <= frameId_) return false;
    const uint64_t gap = uint64_t(frame - frameId_) * kAdaptivePeriodUs;
    return start + beaconToleranceUs(gap) < anchorStart_ + gap;
}

bool MulticlientLink::expectedSecurePacket(const RadioEvent& event, uint64_t at) const {
    if (event.length < kHeaderSize || get16(event.bytes + 6) != config_.networkId ||
        get16(event.bytes + 22) != configVersion_ ||
        get16(event.bytes + 24) != kScheduleVersion) return false;
    const auto type = static_cast<MessageType>(event.bytes[3]);
    if (config_.role == DeviceRole::GATEWAY) {
        if (get32(event.bytes + 16) != frameId_ || get16(event.bytes + 10) != config_.nodeId) return false;
        const int i = roster_.indexOf(get16(event.bytes + 8));
        if (i < 0) return false;
        if (type == MessageType::PAYLOAD_REQUEST)
            return phase_ == Phase::REQUEST && !plan_.slots[i].boot &&
                receiveWindow(at, beaconAt_ + roster_.requestStart(i), requestAir(roster_.nodes[i].requestSf));
        return type == MessageType::DATA && phase_ == Phase::DATA && (mask_ & slotBit(i)) &&
            get32(event.bytes + 12) == plan_.slots[i].boot &&
            receiveWindow(at, dataAt_ + plan_.dataStart(round_, i, mask_),
                          dataAir(plan_.slots[i].bytes, plan_.slots[i].sf));
    }
    if (get16(event.bytes + 8) != config_.gatewayId) return false;
    if (type == MessageType::BEACON) {
        // A Beacon of a session older than the highest confirmed one is
        // stale (ERR-105). One that names the current session must fit its
        // lattice (ERR-103). Both checks run before the signature check.
        if (get32(event.bytes + 12) < security_.sessionFloor()) return false;
        if (gatewayBoot_ && get32(event.bytes + 12) == gatewayBoot_) {
            const uint8_t count = event.length > kHeaderSize + 4 ? event.bytes[kHeaderSize + 4] : 0;
            return count && count <= kMaxClients &&
                (beaconOnLattice(beaconStart(at, count), get32(event.bytes + 16), anchorStart_, frameId_, beaconAt_, at) ||
                 replacesUnconfirmedAnchor(beaconStart(at, count), get32(event.bytes + 16)));
        }
        return !security_.candidateConfirmed() || at + kSlotGuardUs + kSignedDelayUs >= beaconAt_ + roster_.periodUs;
    }
    if (get32(event.bytes + 12) != gatewayBoot_ || get32(event.bytes + 16) != frameId_) return false;
    if (type == MessageType::SLOT_GRANT)
        return phase_ == Phase::GRANT_TX &&
            receiveWindow(at, beaconAt_ + roster_.grantStart(), grantAir(roster_.count), kControlRxLateUs);
    // A matching Grant can authorize a retry even if the local primary TX failed.
    // acceptFeedback still requires a started DATA TX before reporting acceptance.
    return type == MessageType::ACK_BITMAP && phase_ == Phase::DATA &&
        feedbackInWindow(at, get16(event.bytes + 20));
}

void MulticlientLink::update(uint64_t now, const RadioEvent& event, bool allowTx) {
    if (!validConfig_ || !allowTx) return;
    if (phyReadinessPending_ && (radio_.receiving() || event.type == RadioEventType::RX_DONE)) {
        phyReadinessPending_ = false;
        const auto elapsed = now - phyRequestedAt_;
        if (elapsed > telemetry_.worstPhyReadyUs)
            telemetry_.worstPhyReadyUs = elapsed > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(elapsed);
    }
    const bool isGateway = config_.role == DeviceRole::GATEWAY;
    if (!started_) { started_ = true; startedAt_ = now; }
    if (!isGateway) {
        // Health only: whole periods since the last verified Beacon, or since start.
        const auto since = gatewayBoot_ ? beaconAt_ : startedAt_;
        const auto periods = now > since ? (now - since) / roster_.periodUs : 0;
        telemetry_.beaconMissedPeriods = periods > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(periods);
    }
    if (pendingBitmap_.seen && !radio_.transmitting()) {
        const auto bitmap = pendingBitmap_;
        pendingBitmap_ = {};
        const auto completedAt = event.completedAt(now);
        const bool sent = event.type == RadioEventType::TX_DONE;
        const bool timely = sent && bitmap.frame == frameId_ &&
            receiveWindow(completedAt, dataAt_ + plan_.feedbackStart(bitmap.round),
                          feedbackAir(plan_.count), kControlRxLateUs);
        if (sent) telemetry_.bitmap = bitmap;
        if (!timely) frameTimingOk_ = false;
        // A late completion cannot authorize a different round or a slot that has started.
        if (bitmap.retries) {
            if (timely && phase_ == Phase::DATA && bitmap.round + 1 == round_ &&
                now <= dataAt_ + plan_.roundStart(round_)) mask_ = bitmap.retries;
            else frameTimingOk_ = false;
        }
        if (bitmap.frame == frameId_ && bitmap.round == kAttempts - 1)
            logLinkSamples(frameTimingOk_ && completedAt < nextBeacon_);
    }
    const bool renew = isGateway && frameId_ == UINT32_MAX && now >= nextBeacon_ && !radio_.transmitting();
    if ((!boot_ || renew) && now >= nextBoot_) {
        nextBoot_ = now + kSessionRecoveryUs;
        const auto fresh = security_.newBoot(boot_);
        if (fresh && fresh != boot_) {
            if (renew) for (auto& peer : adr_) peer = {};
            if (renew) for (auto& count : opportunities_) count = 0;
            if (renew) for (auto& hold : requestHold_) hold = 0;
            if (renew) for (auto& position : history_) position = {};
            if (renew) turns_ = 0;
            boot_ = fresh;
            frameId_ = 0;
            if (isGateway) {
                char line[80];
                std::snprintf(line, sizeof(line), "event=V3_SESSION,result=started,session=%" PRIu32, boot_);
                log_.text(line);
            }
            // A new session cannot see the calendar announced before a reset.
            // Listen for one period so Clients finish that frame, and so they
            // accept the new Beacon instead of treating it as stale.
            if (isGateway) {
                // The first lattice point of the session (ADR-069).
                nextBeacon_ = now + roster_.periodUs + kSlotGuardUs;
                beaconSealed_ = false;
                // No calendar is active yet, so the display may work until the Beacon.
                displayQuietAt_ = now;
                displayQuietUntil_ = nextBeacon_ - kBeaconSealLeadUs;
            }
        }
        else log_.event("V3_SESSION", "unavailable");
    }
    Frame f;
    const Frame* incoming = nullptr;
    if (event.type == RadioEventType::RX_DONE) {
        const auto receivedAt = event.completedAt(now);
        ++telemetry_.rxPackets;
        if (expectedSecurePacket(event, receivedAt)) {
            const auto cryptoStart = static_cast<uint64_t>(esp_timer_get_time());
            const bool valid = security_.open(event.bytes, event.length, roster_, index_, f, secureAuxiliary_);
            now = std::max(now, static_cast<uint64_t>(esp_timer_get_time()));
            telemetry_.worstCryptoRxUs = std::max(telemetry_.worstCryptoRxUs, uint32_t(now - cryptoStart));
            if (valid) { incoming = &f; ++telemetry_.authenticated; }
            else {
                ++telemetry_.authDrops;
                if (isGateway) invalidatePrimaryRx(receivedAt);
            }
        } else if (isGateway) {
            invalidatePrimaryRx(receivedAt);
        }
    } else if (event.type != RadioEventType::NONE && event.type != RadioEventType::TX_DONE) {
        if (event.type == RadioEventType::ERROR) {
            frameTimingOk_ = false;
            invalidatePrimaryRx(event.completedAt(now));
        }
        ++telemetry_.radioErrors;
        log_.event("V3_RADIO", "event_error", nullptr, &event, event.code);
    }
    if (boot_) {
        const bool control = phase_ != Phase::DATA ||
            (isGateway ? now + kBeaconSealLeadUs >= nextBeacon_ : searchingForBeacon(now));
        if (!control || prepareSf(controlPhaseSf(now), now)) {
            if (isGateway) gateway(now, event, incoming);
            else client(now, incoming, event);
        }
    }
    if (radioSf_ && !radio_.transmitting() && !radio_.receiving() && now >= nextRecovery_) {
        const int16_t code = radio_.receive();
        nextRecovery_ = code ? now + kRadioRecoveryUs : now;
        if (code) {
            frameTimingOk_ = false;
            invalidatePrimaryRx(now);
            ++telemetry_.radioErrors;
            log_.event("V3_RADIO", "rx_start_error", nullptr, nullptr, code);
        }
    }
}

// The frame passes without a Beacon. Its lattice point still counts, so the
// frame ID keeps measuring session time for the Clients (ADR-069).
void MulticlientLink::skipLatticePoint(uint64_t now) {
    if (frameId_ < UINT32_MAX) ++frameId_;
    nextBeacon_ += roster_.periodUs;
    displayQuietAt_ = now;
    displayQuietUntil_ = nextBeacon_ - kBeaconSealLeadUs;
}

// Frame start work, kBeaconSealLeadUs before the lattice point: the airtime
// admission, the group and the signed Beacon, which update() then sends at
// the lattice point itself.
void MulticlientLink::sealBeacon(uint64_t now) {
    if (phase_ == Phase::DATA) logLinkSamples(false);
    phase_ = Phase::WAIT;
    if (frameId_ == UINT32_MAX) return;
    reviewReachability();
    // Start a frame only when the airtime budget holds every Gateway
    // transmission it may need. Otherwise skip this lattice point;
    // Clients search for the next Beacon meanwhile.
    // The selector runs on a copy, so a deferred frame moves no cursor.
    Rotation probe = rotation_;
    const auto next = nextGroup(probe, frameId_ + 1, now);
    const uint8_t group = next.count ? next.count : 1;
    if (!radio_.reserveFrame(now, gatewayFrameTxUs(group), roster_.periodUs)) {
        if (!telemetry_.airtimeWaiting) log_.event("V3_BEACON_TX", "airtime_wait");
        telemetry_.airtimeWaiting = true;
        ++telemetry_.airtimeDeferrals;
        skipLatticePoint(now);
        return;
    }
    if (telemetry_.airtimeWaiting) log_.event("V3_BEACON_TX", "airtime_resumed");
    telemetry_.airtimeWaiting = false;
    ++frameId_;
    if (!next.count) {
        log_.event("V3_BEACON_TX", "infeasible_group");
        --frameId_;
        skipLatticePoint(now);
        return;
    }
    sealedNext_ = probe.next;
    roster_ = next;
    plan_ = Plan{};
    plan_.count = roster_.count;
    security_.beginGatewayFrame();
    for (uint8_t i = 0; i < roster_.count; ++i) received_[i] = Received{};
    beaconFrame_ = frame(MessageType::BEACON, 0);
    writeRoster(beaconFrame_, roster_);
    if (!seal(beaconFrame_, beaconBytes_, beaconLength_, "V3_BEACON_TX")) {
        --frameId_;
        skipLatticePoint(now);
        return;
    }
    // Signing that overran the launch window cannot reach the lattice point.
    const auto sealed = std::max(now, static_cast<uint64_t>(esp_timer_get_time()));
    if (sealed >= nextBeacon_ + kBeaconLaunchUs) {
        ++telemetry_.cryptoLate;
        log_.event("V3_BEACON_TX", "security_launch_late", &beaconFrame_, nullptr, 0, 0, radioSf_);
        --frameId_;
        skipLatticePoint(sealed);
        return;
    }
    beaconSealed_ = true;
}

void MulticlientLink::gateway(uint64_t now, const RadioEvent& event, const Frame* incoming) {
    const auto completedAt = event.completedAt(now);
    if (beaconSealed_ && now >= nextBeacon_ && !radio_.transmitting()) {
        beaconSealed_ = false;
        const auto slot = nextBeacon_;
        nextBeacon_ = slot + roster_.periodUs;
        displayQuietUntil_ = nextBeacon_ - kBeaconSealLeadUs;
        // If beacon TX fails, reserve a request window in case it went on air.
        displayQuietAt_ = slot + kBeaconLaunchUs + beaconAir(roster_.count) +
            roster_.grantStart() + kSlotGuardUs / 2;
        controlStart_ = slot;
        if (!launchWindow(now, slot, kBeaconLaunchUs)) {
            log_.event("V3_BEACON_TX", "launch_late", &beaconFrame_, nullptr, 0, 0, radioSf_);
            return;
        }
        if (transmit(beaconFrame_, beaconBytes_, beaconLength_, now, "V3_BEACON_TX", slot, kBeaconLaunchUs))
            phase_ = Phase::BEACON_TX;
        return;
    }
    if (!beaconSealed_ && now + kBeaconSealLeadUs >= nextBeacon_ && !radio_.transmitting()) {
        sealBeacon(now);
        return;
    }
    if (phase_ == Phase::BEACON_TX || phase_ == Phase::GRANT_TX) {
        if (radio_.transmitting()) return;
        const bool beacon = phase_ == Phase::BEACON_TX;
        const auto air = beacon ? beaconAir(roster_.count) : grantAir(plan_.count);
        phase_ = Phase::WAIT;
        if (event.type != RadioEventType::TX_DONE ||
            !receiveWindow(completedAt, controlStart_, air, kControlRxLateUs)) {
            log_.event("V3_CONTROL", "completion_missing_or_late");
            if (!beacon) logLinkSamples(false);
            return;
        }
        if (beacon) {
            beaconAt_ = completedAt;
            phase_ = Phase::REQUEST;
            requestWindowOpen_ = true;
            commitGroupTurn();
            return;
        }
        const uint64_t lastTxEnd = completedAt + plan_.feedbackStart(kAttempts - 1) +
            feedbackAir(plan_.count) + kAfterFeedbackUs;
        if (lastTxEnd >= nextBeacon_) {
            log_.event("V3_GRANT_TX", "deadline_miss");
            logLinkSamples(false);
            return;
        }
        dataAt_ = completedAt;
        frameTimingOk_ = true;
        displayQuietAt_ = lastTxEnd;
        round_ = 0;
        rxReadyMask_ = 0;
        mask_ = plan_.activeMask();
        phase_ = Phase::DATA;
        return;
    }
    if (phase_ == Phase::REQUEST) gatewayRequest(now, completedAt, incoming, event);
    if (phase_ == Phase::DATA) gatewayData(now, incoming, event);
}

void MulticlientLink::gatewayRequest(uint64_t now, uint64_t receivedAt, const Frame* incoming, const RadioEvent& event) {
    if (incoming) {
        const auto& f = *incoming;
        const int i = roster_.indexOf(f.sourceId);
        if (f.type == MessageType::PAYLOAD_REQUEST && i >= 0 && f.frameId == frameId_ &&
            get32(f.payload) == boot_ && f.payload[4] <= roster_.nodes[i].budget &&
            radioSf_ == roster_.nodes[i].requestSf &&
            receiveWindow(receivedAt, beaconAt_ + roster_.requestStart(i), requestAir(roster_.nodes[i].requestSf)) &&
            !plan_.slots[i].boot) {
            plan_.slots[i] = {f.bootId, f.payload[4]};
            security_.acceptRequest(static_cast<uint8_t>(i), secureAuxiliary_);
            history_[adrIndex(i)].request();
            if (event.metrics && std::isfinite(event.snr)) received_[i].requestSnr = event.snr;
            auto& state = adr_[adrIndex(i)];
            const auto receipt = get32(f.payload + 5);
            // The validated Request can confirm the trial even if later frame timing fails.
            received_[i].recoveryConfirmed = applyAdrReceipt(state, state.boot == f.bootId ? receipt : 0);
            // It also proves the Client is active. A Grant that the Gateway
            // then fails to send must not age the session toward idle reset.
            if (adaptDataSf_) trackAdrSession(static_cast<uint8_t>(i), f.bootId, received_[i].requestSnr);
            // A Request that arrived in an SF10 slot opened for a silent
            // position keeps that slot while the SF policy finds the DATA SF
            // (ADR-070).
            if (roster_.nodes[i].requestSf > requestSfFor(std::max(state.desired, state.reservedSf))) {
                requestHold_[adrIndex(i)] = kRequestBoostHold;
                char line[112];
                std::snprintf(line, sizeof(line), "event=REQUEST_SF,frame_id=%" PRIu32
                    ",node_id=%u,sf=%u,hold_turns=%u", frameId_, unsigned(f.sourceId),
                    unsigned(roster_.nodes[i].requestSf), unsigned(kRequestBoostHold));
                log_.text(line);
                // Only the boosted slot carried this Request: a session that
                // never delivered tries SF10 DATA next (ERR-117, ADR-078).
                if (adaptDataSf_) startAdrFromBoostedRequest(state, received_[i].requestSnr, opportunity(i));
            }
        } else log_.event("V3_DROP", "request_identity_size_or_slot", &f);
    }
    const auto start = beaconAt_ + roster_.grantStart();
    if (now < start) return;
    phase_ = Phase::WAIT;
    displayQuietAt_ = now;
    if (!plan_.activeMask()) {
        logLinkSamples(launchWindow(now, start, kControlLaunchUs));
        return;
    }
    if (!launchWindow(now, start, kControlLaunchUs) || !plan_.matches(roster_)) {
        log_.event("V3_GRANT_TX", "schedule_unavailable");
        logLinkSamples(false);
        return;
    }
    if (adaptDataSf_) admitProfiles();
    if (!plan_.matches(roster_)) {
        log_.event("V3_GRANT_TX", "adaptive_schedule_unavailable");
        logLinkSamples(false);
        return;
    }
    auto grant = frame(MessageType::SLOT_GRANT, 0);
    writePlan(grant, plan_);
    controlStart_ = start;
    // A reported grant TX failure can still leave peers with a usable grant.
    displayQuietAt_ = now + grantAir(plan_.count) + kControlRxLateUs +
        plan_.feedbackStart(kAttempts - 1) + feedbackAir(plan_.count) + kAfterFeedbackUs;
    if (send(grant, now, "V3_GRANT_TX", start)) phase_ = Phase::GRANT_TX;
    else logLinkSamples(false);
}

void MulticlientLink::gatewayData(uint64_t now, const Frame* incoming, const RadioEvent& event) {
    if (incoming) {
        const auto receivedAt = event.completedAt(now);
        const auto& f = *incoming;
        const int i = roster_.indexOf(f.sourceId);
        if (f.type != MessageType::DATA || i < 0 || f.frameId != frameId_ || get32(f.payload) != boot_ ||
            !(mask_ & slotBit(i)) || f.bootId != plan_.slots[i].boot ||
            f.payloadLength != kPayloadPrefix + plan_.slots[i].bytes ||
            radioSf_ != plan_.slots[i].sf ||
            !receiveWindow(receivedAt, dataAt_ + plan_.dataStart(round_, i, mask_),
                           dataAir(plan_.slots[i].bytes, plan_.slots[i].sf))) {
            log_.event("V3_DROP", "data_identity_size_or_slot", &f, &event);
        } else {
            const auto* bytes = f.payload + kPayloadPrefix;
            const auto size = plan_.slots[i].bytes;
            auto& received = received_[i];
            const char* result;
            if (received.result == Reception::NONE) {
                observePeer(receivedAt, f.sourceId, event);
                telemetry_.lastDataSf = radioSf_;
                rxReadyMask_ |= slotBit(i);
                ++telemetry_.data;
                if (round_) ++telemetry_.retries;
                std::memcpy(received.bytes, bytes, size);
                received.completedAt = receivedAt;
                received.rssi = event.rssi;
                received.snr = event.snr;
                received.metrics = event.metrics;
                received.retried = round_ != 0;
                const auto sinkStart = static_cast<uint64_t>(esp_timer_get_time());
                const auto stage = payload_.deliver({f.sourceId, f.bootId, boot_, f.frameId, f.sequence, bytes, size});
                noteSinkResult(stage, sinkStart);
                // The ACK bit means the Gateway application accepted the
                // payload: ACCEPTED, PERSISTED or an earlier copy (DUPLICATE).
                const bool accepted = sinkAcknowledges(stage);
                received.result = accepted ? Reception::ACCEPTED : Reception::REFUSED;
                if (accepted) {
                    ++telemetry_.accepted;
                    auto& state = adr_[adrIndex(i)];
                    state.deliveredFrame = frameId_;
                    history_[adrIndex(i)].delivery(frameId_);
                    state.deliveredSf = plan_.slots[i].sf;
                    state.deliveredOpportunity = opportunity(i);
                } else ++telemetry_.refused;
                result = sinkResultName(stage);
            } else {
                const bool same = std::memcmp(received.bytes, bytes, size) == 0;
                if (same) ++telemetry_.duplicates;
                result = same ? "duplicate" : "conflict";
            }
            log_.event("V3_DATA_RX", result, &f, &event, 0, 0, radioSf_);
        }
    }
    const auto start = dataAt_ + plan_.feedbackStart(round_);
    uint8_t nextSf = radioSf_;
    for (uint8_t i = 0; i < plan_.count; ++i) {
        if (!(mask_ & slotBit(i))) continue;
        const auto slot = dataAt_ + plan_.dataStart(round_, i, mask_);
        if (now + kRetuneLeadUs < slot) break;
        nextSf = plan_.slots[i].sf;
        if (now <= slot && radioSf_ == nextSf && radio_.receiving()) rxReadyMask_ |= slotBit(i);
    }
    if (now + kRetuneLeadUs >= start) nextSf = kControlSf;
    if (nextSf && !prepareSf(nextSf, now) && now < start + kControlLaunchUs) return;
    if (now < start) return;
    auto ack = frame(MessageType::ACK_BITMAP, round_);
    ack.payloadLength = feedbackBytes(plan_.count);
    ack.payload[0] = plan_.count;
    uint8_t eligible = 0;
    for (uint8_t i = 0; i < plan_.count; ++i) {
        if (mask_ & slotBit(i)) {
            const bool observed = rxReadyMask_ & slotBit(i);
            if (!observed) received_[i].rxWindowUnobserved = true;
            if (!round_ && observed && received_[i].result == Reception::NONE) received_[i].primaryMiss = true;
        }
        if (received_[i].result == Reception::ACCEPTED) {
            ack.payload[1] |= slotBit(i);
            put32(ack.payload + 3 + 4 * i, plan_.slots[i].boot);
        } else if (received_[i].result == Reception::NONE && plan_.slots[i].boot) {
            eligible |= slotBit(i);
        }
    }
    // The first seat's service count advances on every visit, even when the
    // sweep length is a multiple of the group size.
    if (round_ + 1 < kAttempts) ack.payload[2] = retryMask(eligible, plan_.count, opportunity(0), round_);
    mask_ = 0;
    rxReadyMask_ = 0;
    if (launchWindow(now, start, kControlLaunchUs) && radioSf_ == kControlSf) {
        if (send(ack, now, "V3_BITMAP_TX", start)) {
            pendingBitmap_ = {true, frameId_, round_, ack.payload[1], ack.payload[2]};
        } else frameTimingOk_ = false;
    } else {
        frameTimingOk_ = false;
        log_.event("V3_BITMAP_TX", "deadline_miss", &ack);
    }
    if (++round_ == kAttempts) {
        phase_ = Phase::WAIT;
        if (!pendingBitmap_.seen) logLinkSamples(false);
    }
}

void MulticlientLink::resetClientPeer() {
    telemetry_.peer = {};
    telemetry_.bitmap = {};
    telemetry_.lastDataSf = 0;
    telemetry_.confirmedDataSf = 0;
    telemetry_.clientIssue = ClientScheduleIssue::NONE;
    acknowledgedFrame_ = 0;
}

void MulticlientLink::acceptBeacon(uint64_t now, const Frame& beacon) {
    Roster announced;
    if (!readRoster(beacon, announced)) return;
    // Since schedule revision 4 a group is any set of registered Clients in
    // increasing ID order, not only a contiguous run (ADR-075).
    if (announced.periodUs != kAdaptivePeriodUs) {
        log_.event("V3_DROP", "invalid_group", &beacon);
        return;
    }
    for (uint8_t i = 0; i < announced.count; ++i) {
        if (!registeredClient(announced.nodes[i].id, config_.gatewayId, rotation_.count) ||
            (i && announced.nodes[i].id <= announced.nodes[i - 1].id) ||
            announced.nodes[i].budget > payloadCeiling_) {
            log_.event("V3_DROP", "invalid_group", &beacon);
            return;
        }
    }
    const auto start = beaconStart(now, announced.count);
    const bool sameBoot = security_.sameEpoch(secureAuxiliary_);
    const bool known = security_.confirmedEpoch(secureAuxiliary_);
    const bool stale = security_.retiredEpoch(secureAuxiliary_) ||
        beacon.bootId < security_.sessionFloor() ||
        (known && beacon.frameId <= security_.confirmedFrame()) ||
        (sameBoot && gatewayBoot_ && beacon.frameId <= frameId_);
    const bool restoreConfirmed = known && !sameBoot;
    // A Beacon of the current or the confirmed session must start on that
    // session's lattice; a missed Beacon replayed later does not (ERR-103).
    // A new session is fresh to the Client once its current one has been
    // silent for a period and a guard (ADR-052).
    bool onTime;
    // Set when this Beacon only anchors the Client, which then sends nothing
    // until a Beacon lands on that lattice (ERR-119, ADR-079).
    bool anchorOnly = false;
    if (sameBoot && gatewayBoot_) {
        onTime = beaconOnLattice(start, beacon.frameId, anchorStart_, frameId_, beaconAt_, now);
        anchorOnly = !onTime && replacesUnconfirmedAnchor(start, beacon.frameId);
        onTime = onTime || anchorOnly;
    } else if (restoreConfirmed) {
        onTime = beaconOnLattice(start, beacon.frameId, confirmedAnchorStart_, security_.confirmedFrame(),
                                 confirmedAnchorAt_, now);
    } else {
        onTime = !gatewayBoot_ || now >= beaconAt_ + roster_.periodUs + kSlotGuardUs;
        // After a reset the Client keeps its floor but not its anchor. A Beacon
        // of the floor's own session may be a stale copy of an older frame,
        // so its calendar is not trusted for a Request yet.
        anchorOnly = !security_.candidateConfirmed() && beacon.bootId == security_.sessionFloor();
    }
    if (stale || !onTime) {
        ++telemetry_.staleBeacons;
        log_.event("V3_DROP", stale ? "stale_beacon" : "beacon_off_lattice", &beacon);
        return;
    }
    if (sentData_) clientFinish(PayloadResult::UNKNOWN);
    else payload_.committed_ = false;  // No DATA went out: a fresher sample may replace it (ERR-109).
    security_.acceptBeacon(secureAuxiliary_, beacon.frameId);
    gatewayBoot_ = beacon.bootId;
    frameId_ = beacon.frameId;
    beaconAt_ = now;
    anchorStart_ = start;
    if (security_.candidateConfirmed()) {
        confirmedAnchorStart_ = start;
        confirmedAnchorAt_ = now;
    }
    phase_ = Phase::WAIT;
    roster_ = announced;
    const auto air = beaconAir(roster_.count);
    displayQuietUntil_ = now + roster_.periodUs - air - kSignedDelayUs;
    // With no observed grant, a grant to other nodes may have been lost.
    displayQuietAt_ = displayQuietUntil_ - kAdaptiveTailUs / 2;
    // A replaced anchor, or the first Beacon of the floor's session after a
    // reset, may be a stale copy: a newer stale copy also starts early against
    // a stale anchor. The Client anchors on it but sends nothing until a
    // Beacon lands on that lattice, one period later (ERR-119, ADR-079).
    if (anchorOnly) {
        log_.event("V3_REQUEST_TX", "anchor_unconfirmed", &beacon);
        return;
    }
    const int index = roster_.indexOf(config_.nodeId);
    // A pending report stays owned by the port until its group is offered.
    if (index < 0) {
        telemetry_.clientIssue = ClientScheduleIssue::GROUP_WAIT;
        return;
    }
    if (telemetry_.clientIssue == ClientScheduleIssue::GROUP_WAIT)
        telemetry_.clientIssue = ClientScheduleIssue::NONE;
    if (!payload_.pending_) return;
    if (payload_.size_ > roster_.nodes[index].budget) {
        telemetry_.result = PayloadResult::NOT_ADMITTED;
        payload_.finish(PayloadResult::NOT_ADMITTED);
        log_.event("V3_REQUEST_TX", "payload_exceeds_roster_budget", &beacon);
        return;
    }
    index_ = uint8_t(index);
    phase_ = Phase::REQUEST;
}

void MulticlientLink::clientFinish(PayloadResult result) {
    telemetry_.result = result;
    if (result == PayloadResult::ACCEPTED) {
        ++telemetry_.accepted;
        telemetry_.confirmedDataSf = plan_.slots[index_].sf;
        acknowledgedFrame_ = frameId_;
    }
    payload_.finish(result);
    sentData_ = false;
    phase_ = Phase::WAIT;
    const char* text = result == PayloadResult::ACCEPTED ? "accepted" :
        (result == PayloadResult::MISSING ? "retry_exhausted_missing" : "retry_exhausted_unknown");
    log_.event("V3_PAYLOAD_RESULT", text, &data_, nullptr, 0, 0, plan_.slots[index_].sf);
}

bool MulticlientLink::feedbackInWindow(uint64_t receivedAt, uint16_t round) const {
    return round >= round_ && round < kAttempts &&
        receiveWindow(receivedAt, dataAt_ + plan_.feedbackStart(round),
                      feedbackAir(plan_.count), kControlRxLateUs);
}

bool MulticlientLink::processClientFeedback(uint64_t now, const Frame* control, const RadioEvent& event) {
    const Frame* ack = control && control->type == MessageType::ACK_BITMAP ? control : nullptr;
    const auto at = ack ? event.completedAt(now) : now;
    const auto ackAir = feedbackAir(plan_.count);
    while (at >= dataAt_ + plan_.feedbackStart(round_) + ackAir + kControlRxLateUs) {
        log_.event("V3_BITMAP_RX", "unknown", &data_);
        mask_ = 0;  // Without this round's grant, the retry slot cannot be inferred.
        launched_ = false;
        if (++round_ == kAttempts) {
            if (sentData_) clientFinish(PayloadResult::UNKNOWN);
            else {
                telemetry_.clientIssue = ClientScheduleIssue::NO_DATA_TX;
                phase_ = Phase::WAIT;
                payload_.committed_ = false;  // The turn ended without DATA (ERR-109).
            }
            return true;
        }
    }
    if (!ack || ack->sequence != round_ || !feedbackInWindow(at, ack->sequence)) return false;
    acceptFeedback(at, *ack, event);
    return true;
}

void MulticlientLink::acceptFeedback(uint64_t now, const Frame& ack, const RadioEvent& event) {
    const auto* p = ack.payload;
    if (p[0] != plan_.count || ((p[1] | p[2]) & ~plan_.activeMask())) return;
    uint8_t remaining = poolLimit(plan_.count);
    for (uint8_t i = 0; i < plan_.count; ++i) {
        if ((p[1] & slotBit(i)) && get32(p + 3 + 4 * i) != plan_.slots[i].boot) return;
        if (p[2] & slotBit(i)) { if (!remaining) return; --remaining; }
    }
    observePeer(now, ack.sourceId, event);
    telemetry_.bitmap = {true, frameId_, round_, p[1], p[2]};
    if (sentData_ && (p[1] & slotBit(index_))) { clientFinish(PayloadResult::ACCEPTED); return; }
    log_.event("V3_BITMAP_RX", "missing", &ack, &event, 0, 0, kControlSf);
    mask_ = p[2];
    launched_ = false;
    if (++round_ == kAttempts) {
        if (sentData_) clientFinish(PayloadResult::MISSING);
        else {
            telemetry_.clientIssue = ClientScheduleIssue::NO_DATA_TX;
            phase_ = Phase::WAIT;
            payload_.committed_ = false;  // The turn ended without DATA (ERR-109).
        }
    }
}

void MulticlientLink::client(uint64_t now, const Frame* incoming, const RadioEvent& event) {
    const auto receivedAt = event.completedAt(now);
    const Frame* control = incoming && incoming->sourceId == config_.gatewayId ? incoming : nullptr;
    if (control && control->type == MessageType::BEACON) { acceptBeacon(receivedAt, *control); return; }
    if (searchingForBeacon(control ? receivedAt : now)) {
        // Keep the old beacon identity for replay checks. Drop its TX calendar
        // but keep queued bytes which have not been transmitted.
        if (sentData_) clientFinish(PayloadResult::UNKNOWN);
        else payload_.committed_ = false;
        phase_ = Phase::WAIT;
        return;
    }
    if (control && (control->bootId != gatewayBoot_ || control->frameId != frameId_)) control = nullptr;
    Plan grant;
    if (control && control->type == MessageType::SLOT_GRANT && (phase_ == Phase::WAIT || phase_ == Phase::GRANT_TX)) {
        const auto start = beaconAt_ + roster_.grantStart();
        const auto air = grantAir(roster_.count);
        if (!receiveWindow(receivedAt, start, air, kControlRxLateUs) ||
            !readPlan(*control, grant) || !grant.matches(roster_)) {
            control = nullptr;
        } else {
            // Observe grants to peers as well, without granting ourselves a slot.
            displayQuietAt_ = receivedAt + grant.feedbackStart(kAttempts - 1) +
                feedbackAir(grant.count) + kControlRxLateUs;
        }
    }
    if (phase_ == Phase::REQUEST) {
        const auto start = beaconAt_ + roster_.requestStart(index_);
        if (now < start) return;
        phase_ = Phase::WAIT;
        if (!launchWindow(now, start)) {
            telemetry_.clientIssue = ClientScheduleIssue::REQUEST_TX;
            log_.event("V3_REQUEST_TX", "deadline_miss");
            return;
        }
        // Requests to a session that no Grant has confirmed back off, so a
        // replayed Beacon of another session cannot spend the airtime budget
        // (ERR-103). The sample stays queued.
        const bool unconfirmed = !security_.candidateConfirmed();
        if (unconfirmed && now < candidateHoldUntil_) {
            if (telemetry_.clientIssue != ClientScheduleIssue::SESSION_HOLD) log_.event("V3_REQUEST_TX", "session_hold");
            telemetry_.clientIssue = ClientScheduleIssue::SESSION_HOLD;
            return;
        }
        // A queue may have put a newer sample in the port since the Beacon
        // (ERR-109); it must still fit the roster's byte limit.
        if (payload_.size_ > roster_.nodes[index_].budget) {
            telemetry_.result = PayloadResult::NOT_ADMITTED;
            payload_.finish(PayloadResult::NOT_ADMITTED);
            log_.event("V3_REQUEST_TX", "payload_exceeds_roster_budget");
            return;
        }
        // A Request commits the Client to up to four DATA attempts. Withhold
        // it while the airtime budget cannot hold them; the sample stays queued.
        if (!radio_.reserveFrame(now, clientFrameTxUs(payload_.size_), roster_.periodUs)) {
            if (!telemetry_.airtimeWaiting) log_.event("V3_REQUEST_TX", "airtime_wait");
            telemetry_.airtimeWaiting = true;
            telemetry_.clientIssue = ClientScheduleIssue::AIRTIME_WAIT;
            ++telemetry_.airtimeDeferrals;
            return;
        }
        auto req = frame(MessageType::PAYLOAD_REQUEST, uint16_t(frameId_));
        req.payloadLength = kRequestSize;
        put32(req.payload, gatewayBoot_);
        req.payload[4] = payload_.size_;
        put32(req.payload + 5, security_.candidateConfirmed() ? acknowledgedFrame_ : 0);
        // From the Request that announces its size until the turn ends, the
        // sample cannot be replaced (ERR-109).
        payload_.committed_ = true;
        if (send(req, now, "V3_REQUEST_TX", start)) {
            phase_ = Phase::GRANT_TX;
            if (unconfirmed) {
                // Next unconfirmed Request after 1, 2, 4, 8 then 16 periods.
                const uint8_t shift = std::min(candidateProbes_, kCandidateBackoffShift);
                candidateHoldUntil_ = now + (uint64_t(kAdaptivePeriodUs) << shift) - kAdaptivePeriodUs / 2;
                if (candidateProbes_ < UINT8_MAX) ++candidateProbes_;
            }
        } else {
            telemetry_.clientIssue = ClientScheduleIssue::REQUEST_TX;
            payload_.committed_ = false;
        }
        return;
    }
    if (phase_ == Phase::GRANT_TX) {
        const auto start = beaconAt_ + roster_.grantStart();
        const auto air = grantAir(roster_.count);
        if (!control || control->type != MessageType::SLOT_GRANT || grant.slots[index_].boot != boot_ ||
            grant.slots[index_].bytes != payload_.size_) {
            if (now >= start + air + kControlRxLateUs) {
                telemetry_.clientIssue = ClientScheduleIssue::NO_GRANT;
                log_.event("V3_GRANT_RX", "no_matching_grant");
                phase_ = Phase::WAIT;
                payload_.committed_ = false;
            }
            return;
        }
        const uint32_t floor = security_.sessionFloor();
        if (security_.confirmGrant(frameId_, gatewayBoot_)) {
            resetClientPeer();
            if (security_.sessionFloor() != floor) {
                char line[96];
                std::snprintf(line, sizeof(line), "event=V3_SESSION,result=%s,session=%" PRIu32,
                              security_.floorPersisted() ? "floor_saved" : "floor_write_failed",
                              security_.sessionFloor());
                log_.text(line);
            }
            confirmedAnchorStart_ = anchorStart_;
            confirmedAnchorAt_ = beaconAt_;
            candidateProbes_ = 0;
            candidateHoldUntil_ = 0;
        }
        plan_ = grant;
        telemetry_.clientIssue = ClientScheduleIssue::NONE;
        char line[104];
        std::snprintf(line, sizeof(line), "event=ADR_APPLY,frame_id=%" PRIu32 ",node_id=%u,sf=%u",
            frameId_, unsigned(config_.nodeId), unsigned(plan_.slots[index_].sf));
        log_.text(line);
        observePeer(receivedAt, control->sourceId, event);
        dataAt_ = receivedAt;
        round_ = 0;
        mask_ = plan_.activeMask();
        launched_ = false;
        data_ = frame(MessageType::DATA, uint16_t(frameId_));
        data_.payloadLength = kPayloadPrefix + payload_.size_;
        put32(data_.payload, gatewayBoot_);
        std::memcpy(data_.payload + kPayloadPrefix, payload_.bytes_, payload_.size_);
        phase_ = Phase::DATA;
        return;
    }
    if (phase_ != Phase::DATA || processClientFeedback(now, control, event)) return;
    const auto start = dataAt_ + plan_.dataStart(round_, index_, mask_);
    const bool assigned = (mask_ & slotBit(index_)) && !launched_;
    const auto sf = assigned && now + kRetuneLeadUs >= start && now < start + kLaunchUs ?
        plan_.slots[index_].sf : kControlSf;
    if (!prepareSf(sf, now) && !(assigned && now >= start + kLaunchUs)) return;
    if (assigned && now >= start) {
        launched_ = true;
        if (!launchWindow(now, start)) { log_.event("V3_DATA_TX", "deadline_miss", &data_); return; }
        if (send(data_, now, "V3_DATA_TX", start)) {
            sentData_ = true;
            telemetry_.lastDataSf = radioSf_;
            ++telemetry_.data;
            if (round_) ++telemetry_.retries;
        }
    }
}
}
