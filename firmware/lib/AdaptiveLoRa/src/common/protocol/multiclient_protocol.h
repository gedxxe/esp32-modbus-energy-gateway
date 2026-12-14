// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "frame_codec.h"
#include "radio_config.h"
#include "regional_profiles.h"
#include "secure_wire.h"

namespace adaptive_lora::multiclient {
constexpr uint8_t kWireVersion = secure::wireVersion;
constexpr uint16_t kScheduleVersion = 4;
// A versioned application contract authenticated in the existing header.
// Zero retains the legacy payload mode.
constexpr uint16_t kRecordDeliveryVersion = 0x0100;
constexpr uint8_t kBaseSf = phy::dataSf;
constexpr uint8_t kControlSf = phy::controlSf;  // Beacon, Request, Grant and bitmaps.
constexpr uint8_t kMaxClients = 8;              // Grant, bitmap and retry masks are one byte.
constexpr uint8_t kRetrySlots = 4;
constexpr uint8_t kAttempts = 4;
constexpr uint16_t kGroup = 0xFFFF;
constexpr uint8_t kAbsent = 0xFF;
constexpr uint8_t kPayloadPrefix = 4;
constexpr uint8_t kMaxData = kMaxPayloadSize - kPayloadPrefix;
constexpr uint8_t kRequestSize = kPayloadPrefix + 1 + 4;
constexpr uint32_t kAdaptivePeriodUs = 15000000;
constexpr uint32_t kAdaptiveTailUs = 300000;
constexpr uint32_t kCalendarLimitUs = kAdaptivePeriodUs;
constexpr uint32_t kRadioGuardUs = 80000;
constexpr uint32_t kRetuneLeadUs = kRadioGuardUs / 4;
constexpr uint32_t kSlotGuardUs = kRadioGuardUs + 2 * secure::cryptoTxBudgetUs;
constexpr uint32_t kLaunchUs = kRetuneLeadUs + secure::cryptoTxBudgetUs;
constexpr uint32_t kControlLaunchUs = kRetuneLeadUs + secure::signingBudgetUs;
constexpr uint32_t kSignedDelayUs = kControlLaunchUs + kRetuneLeadUs;
constexpr uint32_t kAfterControlUs = secure::verificationBudgetUs + kRadioGuardUs / 2;
// Request and first DATA are anchored to actual Beacon and Grant completion.
// Retry rounds are anchored to the nominal ACK completion and need both bounds.
constexpr uint32_t kAfterFeedbackUs = kAfterControlUs + kSignedDelayUs;
constexpr uint32_t kControlRxLateUs = kSignedDelayUs;

// Beacon lattice and freshness (schedule revision 3, ADR-069, ERR-103).
// Frame N of a Gateway session belongs to the lattice point
// first + (N - 1) * period. The frame ID advances at every lattice point,
// also when the Gateway defers the frame for airtime or finds no group.
// The Gateway signs the Beacon kBeaconSealLeadUs ahead of its lattice point
// and starts it within kLaunchUs of that point. A Client accepts a Beacon of
// its current session only if the Beacon starts within beaconToleranceUs of
// the lattice point predicted from the last accepted Beacon.
constexpr uint32_t kBeaconSealLeadUs = kControlLaunchUs;
constexpr uint32_t kBeaconLaunchUs = kLaunchUs;
// Launch spread of two Beacons plus the receive timestamp error.
constexpr uint32_t kBeaconToleranceUs = kBeaconLaunchUs + kRetuneLeadUs;
// Assumed worst relative clock error of two boards. NOT MEASURED; the bench
// validation measures it (docs/en/BENCH_RUNBOOK.md).
constexpr uint32_t kClockDriftPpm = 100;
// After this long without an accepted Beacon of its session a Client drops
// the anchor, so a clock error above kClockDriftPpm cannot lock it out.
constexpr uint64_t kBeaconAnchorLifetimeUs = 3600ull * 1000000u;
constexpr uint64_t beaconToleranceUs(uint64_t gapUs) {
    return kBeaconToleranceUs + gapUs / (1000000u / kClockDriftPpm);
}
static_assert(1000000u % kClockDriftPpm == 0, "The drift term divides exactly");
// Requests to a session that the Client has not confirmed back off from one
// to 2^kCandidateBackoffShift periods, so replayed Beacons of other sessions
// cannot spend a Client's airtime budget (ERR-103).
constexpr uint8_t kCandidateBackoffShift = 4;

constexpr uint8_t slotBit(uint8_t index) { return uint8_t(1u << index); }
constexpr uint8_t poolLimit(uint8_t count) { return count < kRetrySlots ? count : kRetrySlots; }
constexpr uint8_t rosterBytes(uint8_t count) { return 5 + 3 * count; }
constexpr uint8_t kGrantEntryBytes = 6;
constexpr uint8_t grantBytes(uint8_t count) { return 1 + kGrantEntryBytes * count; }
constexpr uint8_t feedbackBytes(uint8_t count) { return 3 + 4 * count; }
// Airtime of one packet on the scheduled PHY, from the airtime engine in
// include/lora_airtime.h. test_airtime proves it equal to the closed form
// that schedule revision 2 used before the engine existed.
constexpr uint32_t airAtSf(size_t bytes, uint8_t sf) {
    return static_cast<uint32_t>(lora::timeOnAirUs(phy::params(sf), bytes));
}
static_assert(airAtSf(kRadioPacketLimit, phy::maxDataSf) > 0, "Every scheduled packet must have an airtime");
constexpr uint32_t beaconAir(uint8_t count) {
    return airAtSf(kHeaderSize + rosterBytes(count) + secure::epochBytes + secure::signatureBytes, kControlSf);
}
// A Client sends its Request at its DATA SF when that exceeds the control
// SF, so its Request has the margin of its DATA (ADR-070, ERR-102). The
// Beacon marks such a roster position with kRequestSfFlag in its byte limit.
constexpr uint8_t requestSfFor(uint8_t dataSf) { return dataSf > kControlSf ? dataSf : kControlSf; }
constexpr uint8_t kRequestSfFlag = 0x80;
static_assert(phy::maxDataSf <= kControlSf + 1, "One roster bit must carry the Request SF");
static_assert(kMaxData < kRequestSfFlag, "The Request SF flag must not overlap a byte limit");
constexpr uint32_t requestAir(uint8_t sf = kControlSf) {
    return airAtSf(kHeaderSize + kRequestSize + secure::challengeBytes + secure::tagBytes, sf);
}
constexpr uint32_t requestSlotUs(uint8_t sf) { return requestAir(sf) + kSlotGuardUs; }
constexpr uint32_t grantAir(uint8_t count) {
    return airAtSf(kHeaderSize + grantBytes(count) + count * secure::echoBytes + secure::signatureBytes, kControlSf);
}
constexpr uint32_t feedbackAir(uint8_t count) {
    return airAtSf(kHeaderSize + feedbackBytes(count) + secure::signatureBytes, kControlSf);
}
constexpr uint32_t dataAir(uint8_t length, uint8_t sf = kBaseSf) {
    return airAtSf(kHeaderSize + kPayloadPrefix + length + secure::tagBytes, sf);
}
static_assert(dataAir(kMaxData, phy::maxDataSf) + kSlotGuardUs < kTxTimeoutUs,
              "The radio TX deadline must cover the longest DATA packet plus guard");
constexpr bool validDataSf(uint8_t sf) { return sf >= kBaseSf && sf <= phy::maxDataSf; }
static_assert(kSyntheticSampleBytes <= kDefaultPayloadCeiling && kDefaultPayloadCeiling <= kMaxData,
              "The synthetic sample must fit the payload ceiling, and the ceiling a DATA frame");

struct Candidate { uint16_t id = 0; uint8_t budget = 0; uint8_t requestSf = kControlSf; };
struct Roster {
    uint32_t periodUs = 0;
    uint8_t count = 0;
    Candidate nodes[kMaxClients]{};
    int indexOf(uint16_t id) const;
    bool valid(uint16_t gateway) const;
    // Request slot index and the Grant, after the Beacon completes, with each
    // position's Request SF.
    uint32_t requestStart(uint8_t index) const;
    uint32_t grantStart() const;
};

struct Assignment { uint32_t boot = 0; uint8_t bytes = 0; uint8_t sf = kBaseSf; };
struct Plan {
    uint8_t count = 0;
    Assignment slots[kMaxClients]{};
    uint8_t activeMask() const;
    bool matches(const Roster& roster) const;
    uint32_t dataSpan() const;
    uint32_t retrySpan() const;
    uint32_t roundStart(uint8_t round) const;
    uint32_t feedbackStart(uint8_t round) const;
    uint32_t dataStart(uint8_t round, uint8_t index, uint8_t mask) const;
};

// The calendar of a roster whose Requests all use one SF. Roster::requestStart
// and Roster::grantStart give the calendar with each position's Request SF.
constexpr uint32_t requestStart(uint8_t index, uint8_t sf = kControlSf) {
    return kAfterControlUs + index * requestSlotUs(sf);
}
constexpr uint32_t grantStart(uint8_t count, uint8_t sf = kControlSf) {
    return requestStart(count, sf) + kSlotGuardUs;
}
// The frame reservation. Without a roster, each Request SF follows the
// plan's DATA SF, as when Rotation::select sizes a group.
uint32_t reservationUs(const Plan& plan, const Roster& roster);
uint32_t reservationUs(const Plan& plan);
// Shortest whole-millisecond period that holds the roster at its payload ceilings.
uint32_t requiredPeriodUs(const Roster& roster);
// reservationUs() for one granted Client, in closed form for build checks.
// The native tests compare the two for every DATA SF and size.
constexpr uint32_t singleReservationUs(uint8_t bytes, uint8_t sf) {
    return 2 * kSignedDelayUs + beaconAir(1) + grantStart(1, requestSfFor(sf)) + grantAir(1) + kAfterControlUs +
        kAttempts * (dataAir(bytes, sf) + kSlotGuardUs) +
        (kAttempts - 1) * (feedbackAir(1) + kSlotGuardUs + kAfterFeedbackUs) +
        kSlotGuardUs + feedbackAir(1) + kAfterFeedbackUs;
}

// Worst-case transmit time of one frame for each role, for airtime
// admission. The Gateway sends a Beacon, a Grant and four bitmaps for a
// group of count Clients; a Client sends a Request and up to four DATA
// attempts at the highest DATA SF, the Request at that SF too (ADR-070).
constexpr uint32_t gatewayFrameTxUs(uint8_t count) {
    return beaconAir(count) + grantAir(count) + kAttempts * feedbackAir(count);
}
constexpr uint32_t clientFrameTxUs(uint8_t bytes) {
    return requestAir(requestSfFor(phy::maxDataSf)) + kAttempts * dataAir(bytes, phy::maxDataSf);
}
// Start-time check of a network against the access rules of its regional
// profile (docs/en/RF_PROFILES.md#schedule-feasibility). reason is nullptr
// when one worst-case frame fits every rule of both roles. Rules that limit
// transmit time per window then bound how many frames a window can hold.
struct Feasibility {
    const char* reason = nullptr;
    uint8_t group = 0;                 // Largest group the check assumes.
    uint32_t gatewayFrameTxUs = 0;
    uint32_t clientFrameTxUs = 0;
    uint32_t gatewayFramesPerWindow = 0;  // Nominally charged frames while retaining headroom.
    uint64_t minFrameSpacingUs = 0;       // Conservative uniform Gateway cadence on the lattice.
    uint64_t clientMinFrameSpacingUs = 0;
};
Feasibility scheduleFeasibility(const regulatory::AccessRules& gateway, const regulatory::AccessRules& client,
                                uint16_t registry, uint8_t payloadCeiling);

constexpr uint16_t kPopulationLimit = 128;
// Rotation::select cannot form a group around a position that does not fit
// a frame alone. Rule that out for every valid payload ceiling and DATA SF.
static_assert(singleReservationUs(kMaxData, phy::maxDataSf) + kAdaptiveTailUs <= kAdaptivePeriodUs,
              "One Client at the largest payload and DATA SF must fit a rotating frame");
// Map a stable registry position to a unicast ID, leaving out the Gateway ID.
constexpr uint16_t registeredId(uint16_t position, uint16_t gateway) {
    return position + (position + 1 >= gateway ? 2 : 1);
}
constexpr uint16_t registryPosition(uint16_t id, uint16_t gateway) {
    return id - (id > gateway ? 2 : 1);
}
constexpr bool registeredClient(uint16_t id, uint16_t gateway, uint16_t count) {
    return id && id != gateway && registryPosition(id, gateway) < count;
}

struct Rotation {
    uint16_t count = 0;
    uint16_t next = 0;

    // profiles holds each registry position's DATA SF. requestSfs, if given,
    // raises a position's Request SF above requestSfFor(profile) (ADR-070).
    Roster select(uint16_t gateway, uint8_t budget, const uint8_t* profiles, const uint8_t* requestSfs = nullptr);
};
// A registered position without a valid Request in at least this many of
// its own turns gets an SF10 Request slot, so a Client whose uplink needs
// SF10 can join. A Request that arrives in such a slot keeps the position at
// SF10 for kRequestBoostHold turns, while the SF policy finds its DATA SF
// (ADR-070). The frame period is fixed, so a boosted slot costs only
// calendar time, which Rotation::select reserves.
constexpr uint8_t kRequestBoostTurns = 2;
constexpr uint8_t kRequestBoostHold = 8;
constexpr bool boostRequest(uint8_t silentTurns) { return silentTurns >= kRequestBoostTurns; }
uint8_t retryMask(uint8_t eligible, uint8_t count, uint32_t frame, uint8_t round);
bool launchWindow(uint64_t now, uint64_t start, uint32_t late = kLaunchUs);
bool receiveWindow(uint64_t now, uint64_t start, uint32_t air, uint32_t late = kSlotGuardUs / 2);
bool validBitmap(uint8_t count, const uint8_t* bits, size_t length);

void writeRoster(Frame& frame, const Roster& roster);
bool readRoster(const Frame& frame, Roster& roster);
void writePlan(Frame& frame, const Plan& plan);
bool readPlan(const Frame& frame, Plan& plan);
CodecResult encode(const Frame& frame, uint8_t* bytes, size_t capacity, size_t& length);
CodecResult decode(const uint8_t* bytes, size_t length, uint16_t network, uint16_t local, Frame& frame);
}
