// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <cstdint>
#include "common/protocol/payload_types.h"
#include "common/config/device_config.h"

namespace adaptive_lora {
enum class LinkFreshness { WAIT, ONLINE, STALE };

struct LastReception {
    bool seen = false;
    bool metrics = false;
    uint16_t peer = 0;
    uint64_t atUs = 0;
    float rssi = 0;
    float snr = 0;
};

struct BitmapTelemetry {
    bool seen = false;
    uint32_t frame = 0;
    uint8_t round = 0;
    uint8_t accepted = 0;
    uint8_t retries = 0;
};

// SESSION_HOLD: Requests to an unconfirmed Gateway session back off (ERR-103).
enum class ClientScheduleIssue : uint8_t { NONE, REQUEST_TX, NO_GRANT, NO_DATA_TX, GROUP_WAIT, AIRTIME_WAIT,
                                           SESSION_HOLD };

struct MulticlientTelemetry {
    uint32_t authDrops = 0;
    uint32_t cryptoLate = 0;
    uint32_t worstCryptoTxUs = 0;
    uint32_t worstCryptoRxUs = 0;
    LastReception peer;
    uint32_t peerPeriodUs = 0;
    uint32_t frame = 0;
    uint32_t periodUs = 0;
    uint32_t data = 0;
    uint32_t retries = 0;
    uint32_t accepted = 0;
    uint32_t refused = 0;
    uint32_t duplicates = 0;
    uint32_t radioErrors = 0;
    PayloadResult result = PayloadResult::NONE;
    ClientScheduleIssue clientIssue = ClientScheduleIssue::NONE;
    uint8_t lastDataSf = 0;  // Client TX launch or Gateway's first valid DATA RX for a packet.
    uint8_t confirmedDataSf = 0;
    uint32_t retunes = 0;
    uint32_t worstPhyReadyUs = 0;
    uint32_t airtimeDeferrals = 0;  // Frames the airtime budget held back.
    bool airtimeWaiting = false;    // The last local airtime check refused transmission.
    // Client: verified Beacons refused as stale or off the session lattice (ERR-103).
    uint32_t staleBeacons = 0;
    // Gateway: its session number. Client: the session it follows (ADR-071).
    uint32_t session = 0;
    BitmapTelemetry bitmap;
    // Delivery stages (docs/en/SCHEDULED_LINK.md#delivery-semantics). Each
    // counter wraps at 2^32 and is a diagnostic, never a protocol input.
    uint32_t rxPackets = 0;       // RX_DONE events of the expected shape (RADIO).
    uint32_t authenticated = 0;   // Packets that passed the v7 envelope (AUTHENTICATED).
    uint32_t persisted = 0;       // Gateway: application reported durable storage (DURABLE).
    uint32_t recordDuplicates = 0;  // Gateway: application saw an earlier copy of the record.
    uint32_t worstSinkUs = 0;     // Gateway: longest receive callback.
    // Health. A Gateway counts registered Clients without a valid Request in
    // kUnreachableOpportunities of their own roster turns. A Client counts
    // periods since its last verified Beacon.
    uint16_t unreachableClients = 0;
    uint16_t firstUnreachable = 0;
    uint32_t beaconMissedPeriods = 0;

    LinkFreshness freshness(uint64_t now) const {
        if (!peer.seen) return LinkFreshness::WAIT;
        return now >= peer.atUs && now - peer.atUs < 2 * uint64_t(peerPeriodUs)
            ? LinkFreshness::ONLINE : LinkFreshness::STALE;
    }
};

struct DisplaySnapshot {
    DeviceConfig config;
    const char* configError = nullptr;
    const char* radioState = "OFF";
    bool radioReady = false;
    bool restartHold = false;
    MulticlientTelemetry link;
    bool searchingForBeacon = false;
    uint32_t logDropped = 0;
};
}  // namespace adaptive_lora
