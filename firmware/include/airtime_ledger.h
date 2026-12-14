// SPDX-License-Identifier: GPL-3.0-only
// Bucket and packet accounting adapted from Adaptive-LoRa c95ee94,
// src/common/radio/airtime_accountant.cpp (GPL-3.0-only).
#pragma once
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include "common/radio/radio_driver.h"

namespace airtime_ledger {
using namespace adaptive_lora;

#if defined(ADAPTIVE_LORA_GATEWAY_DUTY_PRICING)
static_assert(ADAPTIVE_LORA_GATEWAY_DUTY_PRICING == 0, "RadioTransport requires duty pricing OFF");
#endif

constexpr char kNamespace[] = "alora_air";
constexpr char kKey[] = "ledger";
constexpr size_t kSlots = regulatory::kAirtimeBucketsPerWindow + 1;
// Renew in 2 s steps above the frame's conservative admission requirement.
// A lease must also cover the driver's 2 s watchdog before starting a packet.
constexpr uint32_t kRenewalUs = 2000000;
constexpr uint32_t kLeaseTargetUs = kTxTimeoutUs + kRenewalUs;
constexpr uint32_t kFlashGapUs = 1000000;

constexpr bool profilesFitLedger() {
  for (const auto &p : regulatory::kProfiles) {
    for (bool gateway : {false, true}) {
      const auto rules = regulatory::accessRules(p, gateway);
      if ((rules.duty.active() && rules.dwell.active()) ||
          rules.duty.limitUs > UINT32_MAX || rules.dwell.limitUs > UINT32_MAX) return false;
    }
  }
  return true;
}
// The table currently has at most one active rule per profile and role.
static_assert(profilesFitLedger(), "Extend the ledger before adding overlapping access rules");

struct Binding {
  // The validated AL07/AL08 prefix includes the role, node IDs and the full
  // generation (16 public bytes). No keys go in the ledger.
  std::array<uint8_t, 28> credential{};
  uint8_t profile = 0, revision = 0;
};

struct Record {
  // Format, binding, both regional rules, saved phase, lease, newest-first
  // bucket charges, CRC-32. Integers use explicit little-endian encoding.
  std::array<uint8_t, 4 + 30 + 32 + 8 + 4 + 4 * kSlots + 4> bytes{};
};

enum class Restore : uint8_t { UNLIMITED, RESTORED, MISSING, UNREADABLE, CORRUPT, MISMATCH };

inline const char *restoreName(Restore result) {
  switch (result) {
    case Restore::UNLIMITED: return "unlimited";
    case Restore::RESTORED: return "restored";
    case Restore::MISSING: return "missing";
    case Restore::UNREADABLE: return "unreadable";
    case Restore::CORRUPT: return "corrupt";
    case Restore::MISMATCH: return "mismatch";
  }
  return "unreadable";
}

namespace detail {
inline void put(uint8_t *&p, uint64_t n, unsigned size) {
  for (unsigned i = 0; i < size; ++i) *p++ = uint8_t(n >> (i * 8));
}
inline uint64_t get(const uint8_t *&p, unsigned size) {
  uint64_t n = 0;
  for (unsigned i = 0; i < size; ++i) n |= uint64_t(*p++) << (i * 8);
  return n;
}
inline uint32_t crc(const uint8_t *p, size_t size) {
  uint32_t crc = UINT32_MAX;
  for (size_t i = 0; i < size; ++i) {
    crc ^= p[i];
    for (unsigned bit = 0; bit < 8; ++bit) crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
  }
  return ~crc;
}
} // namespace detail

class Ledger {
 public:
  void configure(const regulatory::AccessRules &rules, const Binding &binding, uint64_t bootUs,
                 const Record *record = nullptr, Restore absent = Restore::MISSING) {
    *this = Ledger{};
    rules_ = rules;
    binding_ = binding;
    invalid_ = (rules.duty.active() && rules.dwell.active()) ||
        rules.duty.limitUs > UINT32_MAX || rules.dwell.limitUs > UINT32_MAX;
    activeRule_ = rules.duty.active() ? 0 : 1;
    const auto active = activeRule_ == 0 ? rules.duty : rules.dwell;
    if (!active.active()) return;
    windowUs_ = active.windowUs;
    limitUs_ = uint32_t(active.limitUs);
    bucketUs_ = regulatory::airtimeBucketUs(windowUs_);
    // A processor reset alone may leave the SX1262 transmitting through its
    // hardware watchdog. Keep restored ages frozen through that interval.
    originUs_ = bootUs + kTxTimeoutUs;
    result_ = record ? decode(*record) : absent;
    if (result_ != Restore::RESTORED) {
      phaseUs_ = bootUs % bucketUs_;
      add(originUs_, limitUs_);
      fallbackUntilUs_ = originUs_ + regulatory::airtimeRetentionUs(windowUs_) - phaseUs_;
    }
  }

  bool limited() const { return windowUs_ != 0 || invalid_; }
  Restore result() const { return result_; }
  uint64_t fallbackUntilUs() const { return fallbackUntilUs_; }
  uint32_t leaseUs() const { return leaseUs_; }
  uint32_t writes() const { return writes_; }
  void expectFrame(uint32_t nominalUs) { requestedUs_ = nominalUs + kTxTimeoutUs; }
  bool deferredForLease(uint64_t nowUs) const {
    return leaseDeferralAt_ && nowUs - leaseDeferralAt_ <= 10000;
  }
  uint64_t limitUs(unsigned rule) const { return rule == activeRule_ ? limitUs_ : 0; }
  uint64_t windowUs(unsigned rule) const { return rule == activeRule_ ? windowUs_ : 0; }
  const AirtimeAccountant::Totals &totals() const { return totals_; }

  uint64_t usedUs(unsigned rule, uint64_t nowUs) const {
    if (!windowUs_ || rule != activeRule_) return 0;
    const uint64_t at = bucket(nowUs);
    uint64_t sum = 0;
    for (size_t age = 0; age < kSlots; ++age) sum += charge(at - age);
    const uint64_t end = bucket(pendingEnd_);
    return sum + ((end >= at || at - end < kSlots) ? pendingUs_ : 0);
  }

  uint64_t availableUs(uint64_t nowUs) const {
    if (invalid_ || (limited() && nowUs < originUs_)) return 0;
    if (!limited()) return UINT64_MAX;
    const uint64_t used = usedUs(activeRule_, nowUs);
    return used >= limitUs_ ? 0 : limitUs_ - used;
  }

  bool reserveFrame(uint64_t nowUs, uint64_t txUs, uint64_t calendarUs) {
    const uint32_t headroom = txUs ? kTxTimeoutUs : 0;
    if (limited()) {
      requestedUs_ = txUs > UINT32_MAX - headroom ? UINT32_MAX : uint32_t(txUs) + headroom;
      if (!regulatory::frameAdmissionFits(spendableUs(nowUs), txUs, headroom)) {
        if (regulatory::frameAdmissionFits(availableUs(nowUs), txUs, headroom)) leaseDeferralAt_ = nowUs;
        ++totals_.framesDeferred;
        return false;
      }
    }
    totals_.reservedTxUs += txUs;
    totals_.calendarUs += calendarUs;
    return true;
  }

  bool admit(uint64_t nowUs, uint32_t chargeUs) {
    if (limited() && ((pendingUs_ && pendingEnd_ > nowUs) || chargeUs > spendableUs(nowUs))) {
      ++totals_.refused;
      return false;
    }
    if (pendingUs_) complete(pendingEnd_);
    if (limited()) leaseUs_ -= chargeUs;
    pendingUs_ = chargeUs;
    pendingEnd_ = nowUs + chargeUs;
    totals_.txUs += chargeUs;
    ++totals_.transmissions;
    return true;
  }

  void deferCompletion(uint64_t endUs) { pendingEnd_ = std::max(endUs, pendingEnd_); }

  void refund() {
    if (!pendingUs_) return;
    if (limited()) leaseUs_ += pendingUs_;
    totals_.txUs -= pendingUs_;
    pendingUs_ = 0;
    --totals_.transmissions;
  }

  void settle(uint64_t endUs, uint32_t chargeUs) {
    const uint32_t returned = pendingUs_ - std::min(pendingUs_, chargeUs);
    if (limited()) leaseUs_ += returned;
    totals_.txUs -= returned;
    pendingUs_ -= returned;
    complete(endUs);
  }

  // Caller must be outside a link timing window, with no TX in flight.
  // An attempted write can replace the old record even if readback fails.
  // Invalidate the old RAM lease before handing off a replacement.
  bool prepare(uint64_t nowUs, Record &out) {
    if (!limited() || invalid_ || offeredUs_ || (pendingUs_ && pendingEnd_ > nowUs) ||
        leaseUs_ >= std::max(kLeaseTargetUs / 2 + 1, requestedUs_)) return false;
    agePending(nowUs);
    const uint64_t maxLease = std::max<uint64_t>(kLeaseTargetUs, uint64_t(requestedUs_) + kRenewalUs);
    const auto candidate = uint32_t(std::min(availableUs(nowUs), maxLease));
    if (candidate <= kTxTimeoutUs || candidate <= leaseUs_) return false;
    encode(nowUs, candidate, out);
    leaseUs_ = 0;
    offeredUs_ = candidate;
    return true;
  }

  void confirm(bool verified) {
    if (!offeredUs_) return;
    if (verified) {
      leaseUs_ = offeredUs_;
      ++writes_;
    }
    offeredUs_ = 0;
  }

  // Earliest uptime at which the expected frame fits the budget again; nowUs
  // when it fits now. The verified lease write that precedes a TX is not
  // included. UINT64_MAX means the frame can never fit.
  uint64_t readyAtUs(uint64_t nowUs) const {
    if (!limited()) return nowUs;
    const uint64_t need = std::max<uint64_t>(requestedUs_, kTxTimeoutUs + 1);
    if (invalid_ || need > limitUs_) return UINT64_MAX;
    const uint64_t from = std::max(nowUs, originUs_);
    const uint64_t at = bucket(from);
    for (uint64_t k = 0; k <= kSlots; ++k) {
      uint64_t sum = pendingUs_;
      for (size_t age = 0; age < kSlots; ++age) sum += charge(at + k - age);
      if (sum + need <= limitUs_) return k ? originUs_ + (at + k) * bucketUs_ - (kSlots * bucketUs_ + phaseUs_) : from;
    }
    return UINT64_MAX;
  }

  // While the expected frame does not fit, save the aged charges with the
  // unchanged lease so a restart resumes the remaining wait instead of
  // charging a new window. Ages are frozen across the restart, so a
  // checkpoint is never optimistic. RAM state is unchanged; no confirm.
  bool checkpoint(uint64_t nowUs, Record &out) {
    if (!limited() || invalid_ || offeredUs_ || nowUs < originUs_ ||
        (pendingUs_ && pendingEnd_ > nowUs)) return false;
    agePending(nowUs);
    if (readyAtUs(nowUs) <= nowUs) return false;
    encode(nowUs, leaseUs_, out);
    ++checkpoints_;
    return true;
  }
  uint32_t checkpoints() const { return checkpoints_; }

  // Operator attestation that this radio has not transmitted during the last
  // regional window: clears the charges restored or assumed at boot. Refused
  // after any TX in this boot, while a lease write is open, or when no wait
  // remains. The next verified lease records the cleared state.
  bool waive(uint64_t nowUs) {
    if (!limited() || invalid_ || offeredUs_ || pendingUs_ || totals_.transmissions ||
        readyAtUs(nowUs) <= nowUs) return false;
    ring_.fill(0);
    fallbackUntilUs_ = 0;
    waived_ = true;
    return true;
  }
  bool waived() const { return waived_; }

 private:
  uint64_t virtualUs(uint64_t at) const {
    return kSlots * bucketUs_ + phaseUs_ + (at >= originUs_ ? at - originUs_ : 0);
  }
  uint64_t bucket(uint64_t at) const { return virtualUs(at) / bucketUs_; }
  uint32_t charge(uint64_t index) const {
    return index <= newest_ && newest_ - index < kSlots ? ring_[index % kSlots] : 0;
  }
  void add(uint64_t at, uint32_t amount) {
    const uint64_t index = bucket(at);
    if (index > newest_) {
      const uint64_t first = std::max(newest_ + 1, index - (kSlots - 1));
      for (uint64_t i = first; i <= index; ++i) ring_[i % kSlots] = 0;
      newest_ = index;
    }
    if (newest_ - index < kSlots) ring_[index % kSlots] += amount;
  }
  void complete(uint64_t at) {
    if (windowUs_ && pendingUs_) add(at, pendingUs_);
    pendingUs_ = 0;
  }
  void agePending(uint64_t nowUs) {
    if (pendingUs_ && pendingEnd_ <= nowUs) complete(pendingEnd_);
  }
  uint64_t spendableUs(uint64_t at) const {
    const uint64_t available = availableUs(at);
    return limited() ? std::min<uint64_t>(leaseUs_, available) : available;
  }

  void encode(uint64_t at, uint32_t lease, Record &out) const {
    uint8_t *p = out.bytes.data();
    std::memcpy(p, "AIR1", 4);
    p += 4;
    std::memcpy(p, binding_.credential.data(), binding_.credential.size());
    p += binding_.credential.size();
    *p++ = binding_.profile;
    *p++ = binding_.revision;
    for (const auto &r : {rules_.duty, rules_.dwell}) {
      detail::put(p, r.windowUs, 8);
      detail::put(p, r.limitUs, 8);
    }
    detail::put(p, virtualUs(at) % bucketUs_, 8);
    detail::put(p, lease, 4);
    const uint64_t newest = bucket(at);
    for (size_t age = 0; age < kSlots; ++age) detail::put(p, charge(newest - age), 4);
    detail::put(p, detail::crc(out.bytes.data(), out.bytes.size() - 4), 4);
  }

  Restore decode(const Record &record) {
    const uint8_t *p = record.bytes.data();
    const uint8_t *crc = p + record.bytes.size() - 4;
    if (detail::get(crc, 4) != detail::crc(p, record.bytes.size() - 4) ||
        std::memcmp(p, "AIR1", 4)) return Restore::CORRUPT;
    p += 4;
    if (std::memcmp(p, binding_.credential.data(), binding_.credential.size())) return Restore::MISMATCH;
    p += binding_.credential.size();
    if (p[0] != binding_.profile || p[1] != binding_.revision) return Restore::MISMATCH;
    p += 2;
    for (const auto &r : {rules_.duty, rules_.dwell}) {
      if (detail::get(p, 8) != r.windowUs || detail::get(p, 8) != r.limitUs) return Restore::MISMATCH;
    }
    const uint64_t phase = detail::get(p, 8);
    const uint32_t lease = uint32_t(detail::get(p, 4));
    const uint8_t *charges = p;
    uint64_t sum = lease;
    for (size_t age = 0; age < kSlots; ++age) sum += detail::get(p, 4);
    if (phase >= bucketUs_ || sum > limitUs_) return Restore::CORRUPT;

    phaseUs_ = phase;
    newest_ = bucket(originUs_);
    for (size_t age = 0; age < kSlots; ++age)
      ring_[(newest_ - age) % kSlots] = uint32_t(detail::get(charges, 4));
    // The last flash lease may be spent, partially spent or unused. All of it
    // is charged at restart. A new lease is required before the first TX.
    add(originUs_, lease);
    return Restore::RESTORED;
  }

  regulatory::AccessRules rules_{};
  Binding binding_{};
  std::array<uint32_t, kSlots> ring_{};
  AirtimeAccountant::Totals totals_{};
  uint64_t originUs_ = 0, phaseUs_ = 0, newest_ = 0, fallbackUntilUs_ = 0;
  uint64_t windowUs_ = 0, bucketUs_ = 1, pendingEnd_ = 0, leaseDeferralAt_ = 0;
  uint32_t limitUs_ = 0, pendingUs_ = 0, leaseUs_ = 0, offeredUs_ = 0, requestedUs_ = 0, writes_ = 0, checkpoints_ = 0;
  unsigned activeRule_ = 0;
  Restore result_ = Restore::UNLIMITED;
  bool invalid_ = false, waived_ = false;
};

// Driver is RadioDriver in firmware. The host endpoint implements the same
// observables as the driver to exercise this transport in simulation.
template <class Driver = RadioDriver>
class Transport final : public RadioTransport {
 public:
  explicit Transport(Driver &radio, uint64_t (*clock)()) : radio_(radio), clock_(clock) {}
  Ledger ledger;

  int16_t receive() override { return radio_.receive(); }
  bool transmitting() const override { return radio_.transmitting(); }
  bool receiving() const override { return radio_.receiving(); }
  bool healthy() const override { return radio_.healthy(); }
  uint32_t timeOnAir(size_t n) override { return radio_.timeOnAir(n); }
  int16_t setSpreadingFactor(uint8_t sf) override { return radio_.setSpreadingFactor(sf); }
  bool reserveFrame(uint64_t now, uint64_t tx, uint64_t calendar) override {
    return ledger.reserveFrame(now, tx, calendar);
  }

  int16_t transmit(const uint8_t *bytes, size_t length, uint64_t now, uint64_t launchBeforeUs) override {
    if (!bytes || length < kHeaderSize || length > kRadioPacketLimit || transmitting())
      return radio_.transmit(bytes, length, now, launchBeforeUs);
    const auto charge = uint32_t(lora::timeOnAirUs(phy::params(radio_.spreadingFactor()), length)) + kTxTimeoutUs;
    if (!ledger.admit(now, charge)) return radio_status::txAirtimeRefused;
    const auto sentBefore = radio_.airtime().totals().transmissions;
    const int16_t code = radio_.transmit(bytes, length, now, launchBeforeUs);
    // An unconfigured driver still counts TXs. It refunds only when it knows
    // SET_TX was never issued. An ambiguous SPI error retains both charges.
    if (radio_.airtime().totals().transmissions == sentBefore) ledger.refund();
    else {
      ledgerPendingCharge_ = charge;
      ledger.deferCompletion(clockAtLeast(now) + kTxTimeoutUs);
    }
    return code;
  }

  RadioEvent poll(uint64_t now) {
    const bool sending = transmitting();
    const uint64_t chargedBefore = radio_.airtime().totals().txUs;
    const RadioEvent event = radio_.poll(now);
    if (sending && event.type == RadioEventType::TX_DONE) {
      const uint64_t reduction = chargedBefore - radio_.airtime().totals().txUs;
      ledger.settle(clockAtLeast(now), uint32_t(ledgerPendingCharge_ - reduction));
    } else if (sending && event.type == RadioEventType::ERROR) {
      ledger.deferCompletion(clockAtLeast(now));
    }
    return event;
  }

 private:
  uint64_t clockAtLeast(uint64_t floor) const { return std::max(floor, clock_()); }
  Driver &radio_;
  uint64_t (*clock_)();
  uint32_t ledgerPendingCharge_ = 0;
};

static_assert(sizeof(Transport<>) + sizeof(Record) <= 1200, "Keep the persistent airtime state bounded");
} // namespace airtime_ledger
