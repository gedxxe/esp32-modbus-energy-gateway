// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <cstddef>
#include <cstdint>

// LoRa time on air for the SX1261/2 parameter space, in whole microseconds.
// Semtech SX1261/2 datasheet section 6.1.4 and AN1200.13. Every SX1262 LoRa
// bandwidth is 500 kHz divided by an integer, so the symbol time
// 2^SF / BW = 2^(SF+1) * divisor microseconds is exact and the result needs
// no rounding. tools/lora_airtime.py is an independent implementation, and
// tools/radiolib_airtime_crosscheck.py compares both with RadioLib 7.8.1.
namespace adaptive_lora::lora {
enum class Bandwidth : uint8_t { BW7_8, BW10_4, BW15_6, BW20_8, BW31_25, BW41_7, BW62_5, BW125, BW250, BW500 };
constexpr Bandwidth kBandwidths[] = {Bandwidth::BW7_8, Bandwidth::BW10_4, Bandwidth::BW15_6, Bandwidth::BW20_8,
                                     Bandwidth::BW31_25, Bandwidth::BW41_7, Bandwidth::BW62_5, Bandwidth::BW125,
                                     Bandwidth::BW250, Bandwidth::BW500};
// 500 kHz divided by the bandwidth.
constexpr uint32_t bandwidthDivisor(Bandwidth bw) {
    switch (bw) {
        case Bandwidth::BW7_8: return 64;
        case Bandwidth::BW10_4: return 48;
        case Bandwidth::BW15_6: return 32;
        case Bandwidth::BW20_8: return 24;
        case Bandwidth::BW31_25: return 16;
        case Bandwidth::BW41_7: return 12;
        case Bandwidth::BW62_5: return 8;
        case Bandwidth::BW125: return 4;
        case Bandwidth::BW250: return 2;
        case Bandwidth::BW500: return 1;
    }
    return 0;
}
// Occupied channel width used for band-edge checks, rounded up to 1 Hz.
constexpr uint32_t bandwidthHz(Bandwidth bw) {
    return (500000u + bandwidthDivisor(bw) - 1) / bandwidthDivisor(bw);
}

// Low-data-rate optimization: AUTO follows RadioLib 7.8.1 and the datasheet
// recommendation, on when one symbol lasts at least 16.384 ms.
enum class Ldro : uint8_t { AUTO, OFF, ON };
constexpr uint32_t kLdroSymbolUs = 16384;
constexpr uint8_t kMinSf = 5;
constexpr uint8_t kMaxSf = 12;
constexpr size_t kMaxPayload = 255;

struct PhyParams {
    uint8_t sf = 7;
    Bandwidth bw = Bandwidth::BW125;
    uint8_t crDenominator = 5;  // 5..8 for CR 4/5..4/8.
    uint16_t preamble = 8;      // Programmed preamble symbols.
    bool crc = true;
    bool explicitHeader = true;
    Ldro ldro = Ldro::AUTO;
};

constexpr bool validParams(const PhyParams& p) {
    return p.sf >= kMinSf && p.sf <= kMaxSf && p.crDenominator >= 5 && p.crDenominator <= 8 &&
           p.preamble >= 1 && bandwidthDivisor(p.bw) != 0 &&
           (p.ldro == Ldro::AUTO || p.ldro == Ldro::OFF || p.ldro == Ldro::ON);
}
constexpr uint32_t symbolUs(uint8_t sf, Bandwidth bw) { return (uint32_t(2) << sf) * bandwidthDivisor(bw); }
constexpr bool ldroActive(const PhyParams& p) {
    return p.ldro == Ldro::ON || (p.ldro == Ldro::AUTO && symbolUs(p.sf, p.bw) >= kLdroSymbolUs);
}
// Coded payload symbol groups: ceil(max(numerator, 0) / (4 (SF - 2 DE))).
constexpr uint32_t codedGroups(const PhyParams& p, size_t length) {
    const bool lowSf = p.sf < 7;  // SF5 and SF6 use 6.25 sync symbols and no "+8" term.
    const int32_t numerator = int32_t(8 * length) + (p.crc ? 16 : 0) - 4 * int32_t(p.sf) +
                              (lowSf ? 0 : 8) + (p.explicitHeader ? 20 : 0);
    const int32_t divisor = 4 * (int32_t(p.sf) - (ldroActive(p) ? 2 : 0));
    return numerator <= 0 ? 0 : uint32_t((numerator + divisor - 1) / divisor);
}
// Symbols times four: preamble, 4.25 (6.25 at SF5/6) sync symbols, the
// 8 header-rate symbols and the coded groups of CR+4 symbols each.
constexpr uint32_t symbolsX4(const PhyParams& p, size_t length) {
    return 4 * uint32_t(p.preamble) + (p.sf < 7 ? 25 : 17) + 32 + 4 * uint32_t(p.crDenominator) * codedGroups(p, length);
}
// Zero for parameters outside the SX1262 range or a payload above 255 B.
constexpr uint64_t timeOnAirUs(const PhyParams& p, size_t length) {
    return !validParams(p) || length > kMaxPayload ? 0 :
        uint64_t(symbolsX4(p, length)) * symbolUs(p.sf, p.bw) / 4;
}
}  // namespace adaptive_lora::lora
