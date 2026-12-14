// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <cstdint>

// Regional RF profiles (docs/en/RF_PROFILES.md). Each profile states the
// access rules of one regulation as this firmware applies them: the band,
// the channel width, EIRP and conducted power per role, the duty cycle and
// its averaging window, channel occupancy, and medium-access duties the
// firmware cannot meet. The page and tools/regional_profiles.py cite the
// official document, clause, URL and retrieval date of every limit.
// A profile whose limits are not all verified never permits transmission.
// Regulatory compliance needs more than these checks: type approval,
// spurious emissions and the site's own conditions stay with the operator.
namespace adaptive_lora::regulatory {
// Format of this table. A change to applicable limits increments the profile revision;
// a role record that names an older revision keeps the radio off.
constexpr uint16_t kTableVersion = 1;

enum class ProfileId : uint8_t { NONE = 0, ID_920_923 = 1, US_FCC_15_249 = 2, US_FCC_15_247_FHSS = 3, EU_868_SRD = 4 };
enum class Evidence : uint8_t { VERIFIED, NOT_VERIFIED };

constexpr int16_t kNoPowerLimit = 1000;     // 0.1 dB units: no limit of this kind.
constexpr uint32_t kNoDutyLimit = 1000000;  // Parts per million: 100 %.

struct Profile {
    ProfileId id;
    uint8_t revision;
    const char* name;
    uint32_t bandLowKhz;            // The whole channel lies inside the band.
    uint32_t bandHighKhz;
    uint32_t maxBandwidthHz;        // Largest permitted channel width; 0: no separate width limit.
    int16_t gatewayEirpDdbm;        // EIRP limits in 0.1 dBm.
    int16_t clientEirpDdbm;
    int16_t gatewayConductedDdbm;   // Conducted output limits in 0.1 dBm.
    int16_t clientConductedDdbm;
    uint32_t gatewayDutyPpm;        // Duty cycle per role, parts per million.
    uint32_t clientDutyPpm;
    uint32_t dutyWindowS;           // Averaging window of the duty cycle.
    uint32_t dwellLimitUs;          // Occupancy of one channel within dwellWindowS; 0: none.
    uint32_t dwellWindowS;
    uint16_t minChannels;           // Channels the regulation requires a transmitter to use.
    bool listenBeforeTalk;          // Required carrier sense before each transmission.
    bool gatewayBandFilter;         // Gateway needs a declared compliant band filter.
    Evidence evidence;
};

// Field order: id, revision, name, band low and high (kHz), maximum channel
// width (Hz), Gateway and Client EIRP (0.1 dBm), Gateway and Client
// conducted power (0.1 dBm), Gateway and Client duty cycle (ppm), duty
// window (s), dwell limit (us) and window (s), minimum channels, LBT,
// Gateway band filter, evidence. tools/check_consistency.py compares each
// row with tools/regional_profiles.py.
constexpr Profile kProfiles[] = {
    {ProfileId::ID_920_923, 1, "ID_920_923", 920000, 923000, 250000, 260, 200, kNoPowerLimit, kNoPowerLimit, 10000, 10000, 3600, 0, 0, 1, false, true, Evidence::VERIFIED},
    {ProfileId::US_FCC_15_249, 1, "US_FCC_15_249", 902000, 928000, 0, -13, -13, kNoPowerLimit, kNoPowerLimit, kNoDutyLimit, kNoDutyLimit, 0, 0, 0, 1, false, false, Evidence::VERIFIED},
    {ProfileId::US_FCC_15_247_FHSS, 2, "US_FCC_15_247_FHSS", 902000, 928000, 500000, 360, 360, 300, 300, kNoDutyLimit, kNoDutyLimit, 0, 400000, 20, 50, false, false, Evidence::VERIFIED},
    {ProfileId::EU_868_SRD, 2, "EU_868_SRD", 868000, 868600, 0, 161, 161, kNoPowerLimit, kNoPowerLimit, 10000, 10000, 3600, 0, 0, 1, false, false, Evidence::VERIFIED},
};

constexpr const Profile* find(ProfileId id) {
    for (const auto& profile : kProfiles)
        if (profile.id == id) return &profile;
    return nullptr;
}
constexpr int16_t eirpLimit(const Profile& p, bool gateway) { return gateway ? p.gatewayEirpDdbm : p.clientEirpDdbm; }
constexpr int16_t conductedLimit(const Profile& p, bool gateway) {
    return gateway ? p.gatewayConductedDdbm : p.clientConductedDdbm;
}
constexpr uint32_t dutyPpm(const Profile& p, bool gateway) { return gateway ? p.gatewayDutyPpm : p.clientDutyPpm; }

// Transmit-time limits that the airtime accountant enforces for one role:
// at most limitUs of transmission within any windowUs.
struct AccessRule {
    uint64_t windowUs = 0;
    uint64_t limitUs = 0;
    constexpr bool active() const { return windowUs != 0 && limitUs < windowUs; }
};
struct AccessRules {
    AccessRule duty;
    AccessRule dwell;
};
constexpr unsigned kAirtimeBucketsPerWindow = 64;
constexpr uint64_t airtimeBucketUs(uint64_t windowUs) {
    return windowUs / kAirtimeBucketsPerWindow + (windowUs % kAirtimeBucketsPerWindow != 0);
}
constexpr uint64_t airtimeRetentionUs(uint64_t windowUs) {
    return airtimeBucketUs(windowUs) * (kAirtimeBucketsPerWindow + 1);
}
constexpr bool frameAdmissionFits(uint64_t availableUs, uint64_t txUs, uint32_t headroomUs) {
    return txUs <= availableUs && headroomUs <= availableUs - txUs;
}
constexpr AccessRules accessRules(const Profile& p, bool gateway) {
    AccessRules rules;
    const auto ppm = dutyPpm(p, gateway);
    if (ppm < kNoDutyLimit && p.dutyWindowS) {
        rules.duty.windowUs = uint64_t(p.dutyWindowS) * 1000000u;
        rules.duty.limitUs = rules.duty.windowUs * ppm / 1000000u;
    }
    if (p.dwellLimitUs && p.dwellWindowS) {
        rules.dwell.windowUs = uint64_t(p.dwellWindowS) * 1000000u;
        rules.dwell.limitUs = p.dwellLimitUs;
    }
    return rules;
}

// The site facts that a role record adds to a profile.
struct Installation {
    ProfileId profile = ProfileId::NONE;
    uint8_t revision = 0;
    int16_t antennaGainDdbi = 0;   // Antenna gain, 0.1 dBi.
    uint16_t feederLossDdb = 0;    // Cable and connector loss, 0.1 dB.
    bool bandFilter = false;       // The installer declares an external band filter.
};
constexpr int16_t kMinAntennaGainDdbi = -100;
constexpr int16_t kMaxAntennaGainDdbi = 300;
constexpr uint16_t kMaxFeederLossDdb = 300;
}  // namespace adaptive_lora::regulatory
