// SPDX-License-Identifier: GPL-3.0-only
#include "airtime_accountant.h"

namespace adaptive_lora {
uint64_t AirtimeAccountant::Rule::sum(uint64_t atUs) const {
    const uint64_t now = atUs / bucketUs;
    uint64_t total = 0;
    for (unsigned i = 0; i < kSlots; ++i)
        if (valid[i] && index[i] <= now && now - index[i] < kSlots) total += used[i];
    return total;
}

void AirtimeAccountant::Rule::add(uint64_t atUs, uint64_t amount) {
    const uint64_t bucket = atUs / bucketUs;
    const unsigned slot = static_cast<unsigned>(bucket % kSlots);
    if (!valid[slot] || index[slot] != bucket) {
        valid[slot] = true;
        index[slot] = bucket;
        used[slot] = 0;
    }
    used[slot] += amount;
}

void AirtimeAccountant::configure(const regulatory::AccessRules& rules, uint64_t bootUs) {
    *this = AirtimeAccountant{};
    const regulatory::AccessRule source[2] = {rules.duty, rules.dwell};
    for (unsigned i = 0; i < 2; ++i) {
        auto& rule = rules_[i];
        rule.active = source[i].active();
        if (!rule.active) continue;
        rule.windowUs = source[i].windowUs;
        rule.limitUs = source[i].limitUs;
        rule.bucketUs = regulatory::airtimeBucketUs(rule.windowUs);
        // Conservative restart: the whole budget may have been used just before boot.
        rule.add(bootUs, rule.limitUs);
    }
}

uint64_t AirtimeAccountant::usedUs(unsigned rule, uint64_t nowUs) const {
    if (rule >= 2 || !rules_[rule].active) return 0;
    const auto& entry = rules_[rule];
    const uint64_t now = nowUs / entry.bucketUs;
    const uint64_t end = pendingEndUs_ / entry.bucketUs;
    const uint64_t pending = (end >= now || now - end < kSlots) ? pendingAirUs_ : 0;
    return entry.sum(nowUs) + pending;
}

uint64_t AirtimeAccountant::availableUs(uint64_t nowUs) const {
    uint64_t available = UINT64_MAX;
    for (unsigned i = 0; i < 2; ++i) {
        const auto& rule = rules_[i];
        if (!rule.active) continue;
        const uint64_t used = usedUs(i, nowUs);
        const uint64_t left = used >= rule.limitUs ? 0 : rule.limitUs - used;
        if (left < available) available = left;
    }
    return available;
}

bool AirtimeAccountant::admit(uint64_t nowUs, uint32_t airUs) {
    // Keep every earlier charge that could count at any point in the packet.
    if (limited() && ((pendingAirUs_ && pendingEndUs_ > nowUs) || airUs > availableUs(nowUs))) {
        ++totals_.refused;
        return false;
    }
    if (pendingAirUs_) complete(pendingEndUs_);
    pendingEndUs_ = nowUs + airUs;
    pendingAirUs_ = airUs;
    totals_.txUs += airUs;
    ++totals_.transmissions;
    return true;
}

void AirtimeAccountant::refund() {
    totals_.txUs -= pendingAirUs_;
    pendingAirUs_ = 0;
    --totals_.transmissions;
}

void AirtimeAccountant::deferCompletion(uint64_t endUs) {
    if (endUs > pendingEndUs_) pendingEndUs_ = endUs;
}

void AirtimeAccountant::settle(uint64_t endUs, uint32_t airUs) {
    if (airUs < pendingAirUs_) {
        totals_.txUs -= pendingAirUs_ - airUs;
        pendingAirUs_ = airUs;
    }
    complete(endUs);
}

void AirtimeAccountant::complete(uint64_t endUs) {
    for (auto& rule : rules_)
        if (rule.active) rule.add(endUs, pendingAirUs_);
    pendingAirUs_ = 0;
}

bool AirtimeAccountant::reserveFrame(uint64_t nowUs, uint64_t txUs, uint64_t calendarUs, uint32_t headroomUs) {
    const auto available = availableUs(nowUs);
    // This check is advisory. Every packet still needs independent admission.
    if (limited() && !regulatory::frameAdmissionFits(available, txUs, headroomUs)) {
        ++totals_.framesDeferred;
        return false;
    }
    totals_.reservedTxUs += txUs;
    totals_.calendarUs += calendarUs;
    return true;
}
}  // namespace adaptive_lora
