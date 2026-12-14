// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <cstddef>
#include <cstdint>
#include "project_config.h"

namespace adaptive_lora {
namespace radio_status {
constexpr int16_t txLaunchExpired = -10001;  // Local scheduler result, not a RadioLib error.
constexpr int16_t txAirtimeRefused = -10002;  // The airtime accountant refused the transmission.
}
enum class RadioEventType { NONE, TX_DONE, RX_DONE, RX_TIMEOUT, CRC_ERROR, ERROR };
struct RadioEvent {
    RadioEventType type = RadioEventType::NONE;
    int16_t code = 0;
    size_t length = 0;
    uint8_t bytes[kRadioPacketLimit]{};
    float rssi = 0;
    float snr = 0;
    bool metrics = false;
    bool hasCompletionTime = false;
    bool completionTimeEstimated = false;  // DIO1 level seen without a captured edge.
    uint64_t completionUs = 0;

    uint64_t completedAt(uint64_t now) const {
        return hasCompletionTime && completionUs <= now ? completionUs : now;
    }
};

// Application boundary only. RadioDriver owns hardware initialization, polling
// and IRQ handling; host tests supply packet delivery and error events.
class RadioTransport {
public:
    virtual ~RadioTransport() = default;
    virtual int16_t receive() = 0;
    // A nonzero launch limit is an exclusive deadline on the monotonic clock.
    // now is the monotonic time in microseconds.
    virtual int16_t transmit(const uint8_t* bytes, size_t length, uint64_t now,
                             uint64_t launchBeforeUs = 0) = 0;
    virtual bool transmitting() const = 0;
    virtual bool receiving() const = 0;
    virtual bool healthy() const = 0;
    virtual uint32_t timeOnAir(size_t length) = 0;
    virtual int16_t setSpreadingFactor(uint8_t) { return -1; }
    // Admit a frame that may transmit for up to txUs while it occupies
    // calendarUs (AirtimeAccountant::reserveFrame). A transport without
    // access rules admits every frame.
    virtual bool reserveFrame(uint64_t, uint64_t, uint64_t) { return true; }
};
}  // namespace adaptive_lora
