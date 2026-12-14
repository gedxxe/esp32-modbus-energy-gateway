// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "airtime_accountant.h"
#include "radio_hardware.h"
#include "radio_transport.h"

namespace adaptive_lora {
class RadioDriver final : public RadioTransport {
public:
    explicit RadioDriver(RadioHardware& hardware) : hardware_(hardware) {}
    // The access rules of the regional profile. Without a call, or with
    // inactive rules, every transmission is admitted.
    void configureAirtime(const regulatory::AccessRules& rules, uint64_t bootUs) {
        airtime_.configure(rules, bootUs);
    }
    int16_t begin(const phy::RfSettings& rf);
    int16_t receive() override;
    // Every transmission passes the airtime accountant before SET_TX.
    int16_t transmit(const uint8_t* bytes, size_t length, uint64_t now,
                     uint64_t launchBeforeUs = 0) override;
    int16_t stop();
    RadioEvent poll(uint64_t nowUs);
    bool transmitting() const override { return state_ == State::TX; }
    bool receiving() const override { return state_ == State::RX; }
    bool healthy() const override { return initialized_ && state_ != State::FAULT; }
    bool initialized() const { return initialized_; }
    bool irqPending() const { return (transmitting() || receiving()) && hardware_.irqSignalled(); }
    const char* stateName() const;
    const char* chip() const { return "SX1262_driver_id_not_exposed"; }
    uint32_t timeOnAir(size_t length) override { return hardware_.getTimeOnAir(length); }
    int16_t setSpreadingFactor(uint8_t sf) override;
    bool reserveFrame(uint64_t now, uint64_t txUs, uint64_t calendarUs) override {
        return airtime_.reserveFrame(now, txUs, calendarUs, txUs ? kTxTimeoutUs : 0);
    }
    const AirtimeAccountant& airtime() const { return airtime_; }
    uint8_t spreadingFactor() const { return sf_; }
private:
    enum class State { OFF, IDLE, RX, TX, FAULT };
    RadioHardware& hardware_;
    State state_ = State::OFF;
    bool initialized_ = false;
    uint8_t sf_ = phy::dataSf;  // begin() programs the base DATA SF.
    uint64_t txStartedAt_ = 0;
    uint32_t txAirUs_ = 0;      // Nominal airtime of the current TX.
    AirtimeAccountant airtime_;
};
}  // namespace adaptive_lora
