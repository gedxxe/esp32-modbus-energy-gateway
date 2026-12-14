// SPDX-License-Identifier: GPL-3.0-only
#include "rf_compliance.h"
#include "board_profile.h"
#include "project_config.h"
#include "common/protocol/secure_wire.h"

namespace adaptive_lora {
namespace {
// The occupied channel [centre - BW/2, centre + BW/2] in Hz lies inside [low, high] kHz.
bool channelInside(uint32_t centreKhz, uint32_t lowKhz, uint32_t highKhz) {
    const uint64_t centreHz = uint64_t(centreKhz) * 1000u;
    const uint64_t half = (lora::bandwidthHz(phy::bandwidth) + 1) / 2;
    return centreHz >= uint64_t(lowKhz) * 1000u + half && centreHz + half <= uint64_t(highKhz) * 1000u;
}
}

int16_t eirpDdbm(const regulatory::Installation& site, const phy::RfSettings& rf) {
    return static_cast<int16_t>(rf.txPowerDbm * 10 + board::txPowerAllowanceDdb + site.antennaGainDdbi -
                                static_cast<int16_t>(site.feederLossDdb));
}

uint32_t longestPacketUs() {
    // The largest envelope is control at the control SF; the largest DATA
    // packet is header, prefix, 64 B and tag at the highest DATA SF.
    const auto control = lora::timeOnAirUs(phy::params(phy::controlSf), kRadioPacketLimit);
    const auto data = lora::timeOnAirUs(phy::params(phy::maxDataSf), kMaxFrameSize + secure::tagBytes);
    return static_cast<uint32_t>(control > data ? control : data);
}

const char* checkRfCompliance(const regulatory::Installation& site, const phy::RfSettings& rf, bool gateway) {
    using namespace regulatory;
    if (site.profile == ProfileId::NONE) return "rf_profile_missing";
    const Profile* profile = find(site.profile);
    if (!profile) return "rf_profile_unknown";
    if (site.revision != profile->revision) return "rf_profile_revision";
    return checkRfProfile(*profile, site, rf, gateway);
}

const char* checkRfProfile(const regulatory::Profile& p, const regulatory::Installation& site,
                           const phy::RfSettings& rf, bool gateway) {
    using namespace regulatory;
    const Profile* profile = &p;
    if (site.antennaGainDdbi < kMinAntennaGainDdbi || site.antennaGainDdbi > kMaxAntennaGainDdbi)
        return "invalid_antenna_gain";
    if (site.feederLossDdb > kMaxFeederLossDdb) return "invalid_feeder_loss";
    // Hardware: the profile band must overlap the RF variant's band, and the
    // firmware must be able to meet the access method.
    if (profile->bandHighKhz <= board::bandLowKhz || profile->bandLowKhz >= board::bandHighKhz)
        return "rf_band_outside_board";
    if (profile->minChannels > board::channelsUsed) return "rf_hopping_required";
    if (profile->listenBeforeTalk && !board::listenBeforeTalk) return "rf_lbt_required";
    if (profile->evidence != Evidence::VERIFIED) return "rf_profile_not_verified";
    if (!channelInside(rf.frequencyKhz, profile->bandLowKhz, profile->bandHighKhz) ||
        !channelInside(rf.frequencyKhz, board::bandLowKhz, board::bandHighKhz))
        return "rf_channel_not_permitted";
    if (profile->maxBandwidthHz && lora::bandwidthHz(phy::bandwidth) > profile->maxBandwidthHz)
        return "rf_bandwidth_not_permitted";
    if (gateway && profile->gatewayBandFilter && !site.bandFilter) return "rf_band_filter_required";
    if (!board::validTxPower(rf.txPowerDbm)) return "invalid_tx_power";
    const int16_t conducted = static_cast<int16_t>(rf.txPowerDbm * 10 + board::txPowerAllowanceDdb);
    if (conducted > conductedLimit(*profile, gateway)) return "rf_conducted_power_exceeds_limit";
    // Section 15.247(b)(4) derates conducted power by directional gain above 6 dBi.
    // Feeder loss cannot substitute for this reduction at the transmitter.
    if (profile->id == ProfileId::US_FCC_15_247_FHSS && site.antennaGainDdbi > 60 &&
        conducted + site.antennaGainDdbi - 60 > conductedLimit(*profile, gateway))
        return "rf_conducted_power_exceeds_limit";
    if (eirpDdbm(site, rf) > eirpLimit(*profile, gateway)) return "rf_eirp_exceeds_limit";
    const auto rules = accessRules(*profile, gateway);
    if (rules.dwell.active() && longestPacketUs() > rules.dwell.limitUs) return "rf_dwell_exceeds_limit";
    if (rules.duty.active() && longestPacketUs() > rules.duty.limitUs) return "rf_duty_cycle_below_one_packet";
    return nullptr;
}
}  // namespace adaptive_lora
