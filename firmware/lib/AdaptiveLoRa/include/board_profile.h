// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <cstdint>
#include "radio_config.h"

// Board profile: every value that depends on the board and its RF variant.
// The build environment selects the profile, and only the radio adapter and
// configuration validation read it. Heltec WiFi LoRa 32 V3.4 HF variant,
// 863-928 MHz (Heltec datasheet). The owner confirms the V3.2 wiring and pin
// map. Electrical reference: Heltec V3.2 schematic and Arduino V3 variant.
// LOCAL PATCH (owner decision, 2026-12-14): upstream c95ee94 limited the band
// to 902 MHz; the owner opened it to 863 MHz for EU_868_SRD. Regional profiles
// still bound every channel, power and duty value.
namespace adaptive_lora::pins {
constexpr int sck = 9;
constexpr int miso = 11;
constexpr int mosi = 10;
constexpr int nss = 8;
constexpr int reset = 12;
constexpr int dio1 = 14;
constexpr int busy = 13;
}  // namespace adaptive_lora::pins

namespace adaptive_lora::board {
constexpr char name[] = "heltec_wifi_lora_32_v3";
constexpr uint32_t spiClockHz = 1000000;
constexpr float tcxoVoltage = 1.8f;         // DIO3-powered TCXO on the V3.2 schematic; vendor uses 1.8 V.
constexpr bool useRegulatorLdo = false;     // V3.2 populates the SX1262 DC-DC network.
constexpr float txCurrentLimitMa = 140.0f;  // SX1262 high-power PA OCP setting.
// The RF variant's matching network covers this band. A channel fits it
// with its whole bandwidth, so the centre keeps half a channel from each edge.
constexpr uint32_t bandLowKhz = 863000;
constexpr uint32_t bandHighKhz = 928000;
constexpr uint32_t halfChannelKhz = (uint32_t(phy::bandwidthKhz * 1000.0f) + 1999) / 2000;  // Rounded up.
constexpr uint32_t minFrequencyKhz = bandLowKhz + halfChannelKhz;
constexpr uint32_t maxFrequencyKhz = bandHighKhz - halfChannelKhz;
// SX1262 high-power PA output range; the board has no external amplifier.
constexpr int8_t minTxPowerDbm = -9;
constexpr int8_t maxTxPowerDbm = 22;
// Allowance added to the requested power before every regulatory power
// check, 0.1 dB. Provisional conservative assumption, not a measurement:
// the conducted output at the antenna connector is NOT MEASURED (bench
// procedure in docs/en/BENCH_RUNBOOK.md). Replace with the measured worst
// excess over the requested power.
constexpr int16_t txPowerAllowanceDdb = 10;
// The firmware transmits on one channel and has no carrier sense.
constexpr uint16_t channelsUsed = 1;
constexpr bool listenBeforeTalk = false;

constexpr bool validFrequency(uint32_t khz) { return khz >= minFrequencyKhz && khz <= maxFrequencyKhz; }
constexpr bool validTxPower(int8_t dbm) { return dbm >= minTxPowerDbm && dbm <= maxTxPowerDbm; }
constexpr bool validRf(const phy::RfSettings& rf) {
    return validFrequency(rf.frequencyKhz) && validTxPower(rf.txPowerDbm);
}
static_assert(validRf(phy::RfSettings{}), "The default RF settings must suit this board");
}  // namespace adaptive_lora::board
