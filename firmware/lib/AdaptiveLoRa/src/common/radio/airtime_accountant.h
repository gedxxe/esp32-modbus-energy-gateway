// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <cstdint>
#include "regional_profiles.h"

namespace adaptive_lora {
// Transmit-time budget of one node under the access rules of its regional
// profile (docs/en/RF_PROFILES.md#airtime-accounting). RadioDriver asks it
// before every SET_TX, so no transmission path can bypass it.
//
// Each rule allows at most limitUs of transmission within any window. The
// accountant keeps 64 buckets per window and charges each transmission to
// the bucket that holds its end time. It sums 65 buckets, so the sum covers
// every window that ends now and overcounts by at most one bucket: the
// accountant can refuse early, never late.
//
// A reset loses the history. configure() therefore charges the full limit
// at boot, as if the node had used its whole budget just before the reset:
// a rule with a limit allows no transmission for at least one window and
// up to one additional bucket after boot. Actual and reserved calendar time are
// counted apart.
class AirtimeAccountant {
public:
    static constexpr unsigned kBucketsPerWindow = regulatory::kAirtimeBucketsPerWindow;

    void configure(const regulatory::AccessRules& rules, uint64_t bootUs);
    bool limited() const { return rules_[0].active || rules_[1].active; }
    // Transmit time every rule still allows for a transmission that ends at
    // or after now. UINT64_MAX without an active rule.
    uint64_t availableUs(uint64_t nowUs) const;
    // Admit and charge one transmission of airUs starting now. False refuses it.
    bool admit(uint64_t nowUs, uint32_t airUs);
    // Return a charge for a transmission that never reached SET_TX.
    void refund();
    // Move the end of the pending charge later when TX may still be active.
    void deferCompletion(uint64_t endUs);
    // Settle up to the admitted charge in the completion bucket.
    void settle(uint64_t endUs, uint32_t airUs);
    // Admit a frame whose transmissions may need up to txUs, while the frame
    // occupies calendarUs. It charges nothing: admit() charges each packet.
    bool reserveFrame(uint64_t nowUs, uint64_t txUs, uint64_t calendarUs, uint32_t headroomUs = 0);

    struct Totals {
        uint64_t txUs = 0;            // Charged transmit time since boot, without the boot charge.
        uint64_t reservedTxUs = 0;    // Worst-case transmit time of admitted frames.
        uint64_t calendarUs = 0;      // Calendar time of admitted frames.
        uint32_t transmissions = 0;
        uint32_t refused = 0;         // Transmissions refused by a rule.
        uint32_t framesDeferred = 0;  // Frames refused by reserveFrame.
    };
    const Totals& totals() const { return totals_; }
    // Charged time in the window of rule 0 (duty) or 1 (dwell) that ends now.
    uint64_t usedUs(unsigned rule, uint64_t nowUs) const;
    uint64_t limitUs(unsigned rule) const { return rule < 2 ? rules_[rule].limitUs : 0; }
    uint64_t windowUs(unsigned rule) const { return rule < 2 ? rules_[rule].windowUs : 0; }

private:
    void complete(uint64_t endUs);
    static constexpr unsigned kSlots = kBucketsPerWindow + 1;
    struct Rule {
        bool active = false;
        uint64_t windowUs = 0;
        uint64_t limitUs = 0;
        uint64_t bucketUs = 1;
        uint64_t index[kSlots]{};
        uint64_t used[kSlots]{};
        bool valid[kSlots]{};
        uint64_t sum(uint64_t atUs) const;
        void add(uint64_t atUs, uint64_t amount);
    };
    Rule rules_[2];
    Totals totals_;
    // A future bucket can share a slot with an older bucket still in scope.
    // Keep the pending charge outside the ring until its end is known or past.
    uint64_t pendingEndUs_ = 0;
    uint32_t pendingAirUs_ = 0;
};
}  // namespace adaptive_lora
