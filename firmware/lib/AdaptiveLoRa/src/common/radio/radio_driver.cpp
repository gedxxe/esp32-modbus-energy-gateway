// SPDX-License-Identifier: GPL-3.0-only
#include "radio_driver.h"
#include "radio_config.h"
#include <esp_timer.h>
#include <algorithm>

namespace adaptive_lora {
namespace {
uint64_t clockAtLeast(uint64_t floor) {
    const auto now = static_cast<uint64_t>(esp_timer_get_time());
    return now > floor ? now : floor;
}
}

const char* RadioDriver::stateName() const {
    switch (state_) {
        case State::OFF: return "OFF";
        case State::IDLE: return "IDLE";
        case State::RX: return "RX";
        case State::TX: return "TX";
        case State::FAULT: return "FAULT";
    }
    return "UNKNOWN";
}
int16_t RadioDriver::begin(const phy::RfSettings& rf) {
    initialized_ = false;
    int16_t code = hardware_.begin(rf);
    if (code == radio_status::none) code = hardware_.explicitHeader();
    if (code == radio_status::none) code = hardware_.setCRC(2);
    if (code != radio_status::none) { state_ = State::FAULT; return code; }
    hardware_.enableDio1();
    sf_ = phy::dataSf;
    initialized_ = true;
    state_ = State::IDLE;
    return code;
}
int16_t RadioDriver::receive() {
    if (!initialized_ || transmitting()) return radio_status::unknown;
    hardware_.clearIrqSignal();
    // Route CRC/header/timeout events as well as RX_DONE to DIO1.
    const int16_t code = hardware_.startReceive();
    state_ = code == radio_status::none ? State::RX : State::FAULT;
    return code;
}
int16_t RadioDriver::transmit(const uint8_t* bytes, size_t length, uint64_t now, uint64_t launchBeforeUs) {
    if (!initialized_ || transmitting() || !bytes || length < kHeaderSize || length > kRadioPacketLimit)
        return radio_status::packetTooLong;
    // The accountant sees every transmission before the radio is touched.
    const auto air = static_cast<uint32_t>(lora::timeOnAirUs(phy::params(sf_), length));
    // Reserve the maximum software charge before any radio command. The
    // extra interval is the same TX watchdog used for fault accounting.
    if (!airtime_.admit(now, air + kTxTimeoutUs)) return radio_status::txAirtimeRefused;
    const int16_t standby = hardware_.standby();
    int16_t code = standby;
    if (standby == radio_status::none) {
        hardware_.clearIrqSignal();
        code = hardware_.startTransmit(bytes, length, launchBeforeUs);
    }
    if (code == radio_status::none) state_ = State::TX;
    else state_ = code == radio_status::txLaunchExpired ? State::IDLE : State::FAULT;
    // A failed standby or a launch that expired before SET_TX sent nothing. A start error can
    // also come from the post-command BUSY wait after SET_TX went through.
    if (standby != radio_status::none || code == radio_status::txLaunchExpired) airtime_.refund();
    else airtime_.deferCompletion(clockAtLeast(now) + kTxTimeoutUs);
    txStartedAt_ = now;
    txAirUs_ = air;
    return code;
}
int16_t RadioDriver::stop() {
    if (!initialized_) return radio_status::none;
    const int16_t code = hardware_.standby();
    state_ = code == radio_status::none ? State::IDLE : State::FAULT;
    return code;
}
int16_t RadioDriver::setSpreadingFactor(uint8_t sf) {
    if (!initialized_ || transmitting() || sf < phy::dataSf || sf > phy::maxDataSf) return radio_status::unknown;
    int16_t code = stop();
    if (!code) {
        hardware_.clearIrqSignal();
        code = hardware_.setSpreadingFactor(sf);
    }
    if (code) state_ = State::FAULT;
    else sf_ = sf;
    return code;
}
RadioEvent RadioDriver::poll(uint64_t nowUs) {
    RadioEvent event;
    if (state_ != State::TX && state_ != State::RX) return event;
    const uint64_t txElapsed = nowUs >= txStartedAt_ ? nowUs - txStartedAt_ : 0;
    const bool expired = state_ == State::TX && txElapsed >= kTxTimeoutUs;
    // A high DIO1 also catches an edge arriving while the flag is consumed.
    const bool signalled = hardware_.irqSignalled();
    uint64_t timestamp = nowUs;
    const bool captured = hardware_.takeIrqTimestampUs(timestamp);
    if (!expired && !signalled && !captured) return event;
    // After expiry, only an edge captured during this TX can establish when it finished.
    const bool capturedInTxWindow = expired && captured && timestamp >= txStartedAt_ &&
        timestamp <= nowUs && timestamp - txStartedAt_ < kTxTimeoutUs;
    // This RadioLib getter has no error return; zero/irrelevant flags are ignored.
    const uint32_t flags = !expired || capturedInTxWindow ? hardware_.getIrqFlags() : 0;
    if (expired && (!(flags & radio_irq::txDone) || (flags & radio_irq::timeout))) {
        const int16_t stopped = stop();
        if (stopped == 0) airtime_.deferCompletion(clockAtLeast(nowUs));
        event.type = RadioEventType::ERROR;
        event.code = stopped ? stopped : radio_status::txTimeout;
        return event;
    }
    event.hasCompletionTime = true;
    event.completionTimeEstimated = !captured;
    event.completionUs = timestamp;  // Fall back to initial poll time if only the GPIO level was available.
    if (state_ == State::TX) {
        if (!(flags & (radio_irq::txDone | radio_irq::timeout))) return event;
        event.code = hardware_.finishTransmit();
        state_ = event.code == 0 ? State::IDLE : State::FAULT;
        const auto settledAt = clockAtLeast(nowUs);
        if (event.code == 0 && !(flags & radio_irq::timeout)) {
            // Use the full call-to-standby duration for accounting. DIO1
            // timestamps serve slot timing and may precede PA ramp-down.
            const uint64_t elapsed = settledAt >= txStartedAt_ ? settledAt - txStartedAt_ : 0;
            const uint32_t bound = txAirUs_ + kTxTimeoutUs;
            airtime_.settle(settledAt, uint32_t(std::clamp<uint64_t>(elapsed, txAirUs_, bound)));
        }
        if (event.code == 0 && (flags & radio_irq::timeout)) event.code = radio_status::txTimeout;
        event.type = event.code == 0 ? RadioEventType::TX_DONE : RadioEventType::ERROR;
        return event;
    }
    // Match RadioLib readData: HEADER_ERR with a valid header can be stale.
    const bool integrityError = (flags & radio_irq::crcError) ||
        ((flags & radio_irq::headerError) && !(flags & radio_irq::headerValid));
    if (!(flags & (radio_irq::rxDone | radio_irq::timeout)) && !integrityError) return event;
    // Freeze the receive buffer before reading its length and payload.
    event.code = hardware_.standby();
    state_ = event.code == 0 ? State::IDLE : State::FAULT;
    if (event.code != 0) { event.type = RadioEventType::ERROR; return event; }
    if (flags & radio_irq::timeout) {
        event.type = RadioEventType::RX_TIMEOUT;
        event.code = radio_status::rxTimeout;
    } else if (integrityError) {
        event.type = RadioEventType::CRC_ERROR;
        event.code = radio_status::crcMismatch;
    } else {
        event.length = hardware_.getPacketLength();
        if (event.length < kHeaderSize || event.length > sizeof(event.bytes)) {
            event.code = radio_status::packetTooLong;
            event.type = RadioEventType::ERROR;
        } else {
            event.code = hardware_.readData(event.bytes, event.length);
            if (event.code == 0) {
                event.type = RadioEventType::RX_DONE;
                event.rssi = hardware_.getRSSI();
                event.snr = hardware_.getSNR();
                event.metrics = true;
            } else event.type = event.code == radio_status::crcMismatch ? RadioEventType::CRC_ERROR : RadioEventType::ERROR;
        }
    }
    const int16_t finished = hardware_.finishReceive();
    if (finished != 0) { event.code = finished; event.type = RadioEventType::ERROR; state_ = State::FAULT; }
    return event;
}
}  // namespace adaptive_lora
