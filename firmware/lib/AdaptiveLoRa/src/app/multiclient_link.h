// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "adr_policy.h"
#include "payload_port.h"
#include "common/diagnostics/serial_logger.h"
#include "common/diagnostics/display_snapshot.h"
#include "secure_link.h"
#include "common/protocol/freshness_scheduler.h"

namespace adaptive_lora {
class AirtimeAccountant;
class RadioDriver;

class MulticlientLink {
public:
    // One Gateway or Client of the wire-v7 rotating schedule. The registry
    // size comes from the loaded credentials. adaptDataSf false keeps DATA at SF7.
    MulticlientLink(const DeviceConfig& config, RadioTransport& radio, SerialLogger& log,
                    PayloadPort& payload, uint16_t registered, uint8_t payloadCeiling,
                    SecureLink& security, bool adaptDataSf = true, AdrRule adrRule = kFirmwareAdrRule,
                    multiclient::SchedulerRule scheduler = multiclient::kFirmwareSchedulerRule);
    MulticlientLink(const DeviceConfig& config, RadioDriver& radio, SerialLogger& log,
                    PayloadPort& payload, uint16_t registered, uint8_t payloadCeiling,
                    SecureLink& security, bool adaptDataSf = true, AdrRule adrRule = kFirmwareAdrRule,
                    multiclient::SchedulerRule scheduler = multiclient::kFirmwareSchedulerRule);
    void update(uint64_t now, const RadioEvent& event, bool allowTx = true);
    // Set once, before the first update of a new link instance.
    void enableRecordDelivery() { configVersion_ = multiclient::kRecordDeliveryVersion; }
    MulticlientTelemetry telemetry() const;
    bool safeToRefreshDisplay(uint64_t now, uint32_t stepBudgetUs) const;
    // Flash can delay reception. Service it only when the Client owns no
    // active transmit calendar. A later Beacon still needs its launch checks.
    bool idleForDelivery() const { return phase_ == Phase::WAIT && !radio_.transmitting(); }
    bool searchingForBeacon(uint64_t now) const;
    // FirmwareRuntime calls this after it restarted the radio (RadioSupervisor).
    void radioRestarted();
    // A registered Client without a valid Request in this many of its own
    // roster turns is reported as unreachable. It keeps its roster turns.
    static constexpr uint8_t kUnreachableTurns = 8;

private:
    uint16_t configVersion_ = 0;
    enum class Phase { WAIT, BEACON_TX, REQUEST, GRANT_TX, DATA };
    enum class Reception : uint8_t { NONE, ACCEPTED, REFUSED };
    struct Received {
        uint64_t completedAt = 0;
        Reception result = Reception::NONE;
        uint8_t bytes[multiclient::kMaxData]{};
        float rssi = 0;
        float snr = 0;
        float requestSnr = kAdrMissingSnr;
        bool metrics = false;
        bool retried = false;
        bool rxWindowUnobserved = false;
        bool primaryMiss = false;
        bool recoveryConfirmed = false;
    };
    Frame frame(MessageType type, uint16_t sequence) const;
    bool send(const Frame& frame, uint64_t now, const char* event, uint64_t slotStart);
    bool seal(const Frame& frame, uint8_t* bytes, size_t& length, const char* event);
    bool transmit(const Frame& frame, const uint8_t* bytes, size_t length, uint64_t now, const char* event,
                  uint64_t slotStart, uint32_t launchUs);
    void sealBeacon(uint64_t now);
    void skipLatticePoint(uint64_t now);
    static bool beaconOnLattice(uint64_t start, uint32_t frame, uint64_t anchorStart, uint32_t anchorFrame,
                                uint64_t anchorAt, uint64_t now);
    void gateway(uint64_t now, const RadioEvent& event, const Frame* incoming);
    void gatewayRequest(uint64_t now, uint64_t receivedAt, const Frame* incoming, const RadioEvent& event);
    void gatewayData(uint64_t now, const Frame* incoming, const RadioEvent& event);
    void client(uint64_t now, const Frame* incoming, const RadioEvent& event);
    void acceptBeacon(uint64_t now, const Frame& beacon);
    void resetClientPeer();
    bool feedbackInWindow(uint64_t receivedAt, uint16_t round) const;
    bool processClientFeedback(uint64_t now, const Frame* control, const RadioEvent& event);
    void acceptFeedback(uint64_t now, const Frame& ack, const RadioEvent& event);
    void clientFinish(PayloadResult result);
    void observePeer(uint64_t now, uint16_t peer, const RadioEvent& event);
    void logLinkSamples(bool timingOk);
    void invalidatePrimaryRx(uint64_t at);
    bool prepareSf(uint8_t sf, uint64_t now);
    uint8_t controlPhaseSf(uint64_t now) const;
    void trackAdrSession(uint8_t slot, uint32_t clientBoot, float requestSnr = kAdrMissingSnr);
    void admitProfiles();
    size_t adrIndex(uint8_t slot) const;
    uint32_t opportunity(uint8_t slot) const;
    multiclient::Roster nextGroup(multiclient::Rotation& rotation, uint32_t frame, uint64_t now) const;
    void commitGroupTurn();
    bool expectedSecurePacket(const RadioEvent& event, uint64_t receivedAt) const;
    bool replacesUnconfirmedAnchor(uint64_t start, uint32_t frame) const;
    SecureLink& security_;
    uint8_t secureAuxiliary_[secure::challengeBytes]{};
    void logAdrFields(char* buffer, size_t size, uint8_t index, const AdrObservation& obs, const AdrReview& review) const;

    DeviceConfig config_;
    RadioTransport& radio_;
    const AirtimeAccountant* gatewayAirtime_ = nullptr;
    SerialLogger& log_;
    PayloadPort& payload_;
    const bool adaptDataSf_;
    const AdrRule adrRule_;
    multiclient::Roster roster_;
    multiclient::Plan plan_;
    Received received_[multiclient::kMaxClients]{};
    multiclient::Rotation rotation_;
    uint16_t sealedNext_ = 0;  // Cursor after the sealed group; committed when its Beacon completes (ERR-120).
    const uint8_t payloadCeiling_;
    AdrState adr_[multiclient::kPopulationLimit]{};
    uint32_t opportunities_[multiclient::kPopulationLimit]{};
    Frame data_{};
    Phase phase_ = Phase::WAIT;
    uint8_t round_ = 0;
    uint8_t mask_ = 0;
    uint8_t rxReadyMask_ = 0;  // Gateway saw RX armed at the slot SF before launch, or received DATA.
    bool launched_ = false;
    bool sentData_ = false;
    bool validConfig_ = false;
    bool frameTimingOk_ = false;
    uint8_t index_ = 0;
    uint32_t boot_ = 0;
    uint32_t gatewayBoot_ = 0;
    uint32_t frameId_ = 0;
    uint32_t acknowledgedFrame_ = 0;
    uint64_t beaconAt_ = 0;
    uint64_t dataAt_ = 0;
    uint64_t controlStart_ = 0;
    uint64_t nextBeacon_ = 0;
    uint64_t nextRecovery_ = 0;
    uint64_t nextBoot_ = 0;
    uint64_t nextRetune_ = 0;
    uint64_t phyRequestedAt_ = 0;
    bool phyReadinessPending_ = false;
    uint8_t radioSf_ = multiclient::kBaseSf;
    uint64_t displayQuietAt_ = 0;
    uint64_t displayQuietUntil_ = 0;
    MulticlientTelemetry telemetry_;
    BitmapTelemetry pendingBitmap_;
    // Delivery stages and health (docs/en/OPERATIONS.md).
    void noteSinkResult(SinkResult stage, uint64_t startedAt);
    void reviewReachability();
    uint8_t silentTurns_[multiclient::kPopulationLimit]{};
    uint8_t requestHold_[multiclient::kPopulationLimit]{};  // Turns an SF10 Request slot stays (ADR-070).
    // Group selection (ADR-075): the rule, what each position returned, and
    // the number of frames whose Beacon this session put on air.
    const multiclient::SchedulerRule scheduler_;
    multiclient::PositionHistory history_[multiclient::kPopulationLimit]{};
    uint32_t turns_ = 0;
    // Beacon lattice (ADR-069). Gateway: the Beacon signed ahead of its
    // lattice point. Client: the estimated start of the last accepted Beacon
    // of the current and of the confirmed session, and the Request backoff
    // towards an unconfirmed session.
    uint8_t beaconBytes_[kRadioPacketLimit]{};
    size_t beaconLength_ = 0;
    bool beaconSealed_ = false;
    Frame beaconFrame_{};
    uint64_t anchorStart_ = 0;
    uint64_t confirmedAnchorStart_ = 0;
    uint64_t confirmedAnchorAt_ = 0;
    uint64_t candidateHoldUntil_ = 0;
    uint8_t candidateProbes_ = 0;
    bool requestWindowOpen_ = false;
    bool started_ = false;
    uint64_t startedAt_ = 0;
};
}
