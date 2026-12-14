// SPDX-License-Identifier: GPL-3.0-only
#include "airtime_ledger.h"
#include <cstdio>
#include <cstdlib>
#include <random>
#include <vector>

using namespace airtime_ledger;

constexpr uint64_t kSecond = 1000000;
constexpr uint64_t kWindow = 3600 * kSecond;
constexpr uint64_t kLimit = 36 * kSecond;
constexpr uint32_t kPacket = 100000;
constexpr regulatory::AccessRules kRules{{kWindow, kLimit}, {}};

#define CHECK(condition) do { \
  if (!(condition)) { std::fprintf(stderr, "FAIL: airtime ledger line %d: %s\n", __LINE__, #condition); std::exit(1); } \
} while (false)

static void codec() {
  Binding binding;
  binding.profile = 1;
  binding.revision = 1;
  binding.credential[4] = 2;
  binding.credential[12] = 9;
  Ledger ledger;
  Record first, next;
  ledger.configure(kRules, binding, 0);
  CHECK(ledger.result() == Restore::MISSING);
  CHECK(ledger.availableUs(kWindow) == 0);
  CHECK(!ledger.admit(kWindow, kTxTimeoutUs + kPacket));

  const uint64_t ready = ledger.fallbackUntilUs();
  CHECK(ledger.prepare(ready, first));
  CHECK(!ledger.admit(ready, kTxTimeoutUs + kPacket));
  ledger.confirm(true);
  CHECK(ledger.reserveFrame(ready, kPacket, 15 * kSecond));
  CHECK(ledger.admit(ready, kTxTimeoutUs + kPacket));
  ledger.refund();
  CHECK(ledger.admit(ready, kTxTimeoutUs + kPacket));
  ledger.deferCompletion(ready + kTxTimeoutUs);
  ledger.settle(ready + kPacket, kPacket);
  CHECK(ledger.totals().transmissions == 1 && ledger.totals().txUs == kPacket);

  const uint64_t width = regulatory::airtimeBucketUs(kWindow);
  const uint64_t snapshot = ready + 4 * width + width / 2;
  CHECK(!ledger.reserveFrame(snapshot, 3 * kSecond, 15 * kSecond));
  CHECK(ledger.prepare(snapshot, next));
  const uint32_t offered = 3 * kSecond + kTxTimeoutUs + kRenewalUs;
  CHECK(!ledger.admit(snapshot, kPacket + kTxTimeoutUs));
  ledger.confirm(false);
  CHECK(!ledger.admit(snapshot, kPacket + kTxTimeoutUs));

  ledger.configure(kRules, binding, 0, &next);
  CHECK(ledger.result() == Restore::RESTORED);
  CHECK(ledger.usedUs(0, kTxTimeoutUs) == offered + kPacket);
  const uint64_t oldExpiry = kTxTimeoutUs + 61 * width - width / 2;
  CHECK(ledger.usedUs(0, oldExpiry - 1) == offered + kPacket);
  CHECK(ledger.usedUs(0, oldExpiry) == offered);
  CHECK(ledger.usedUs(0, oldExpiry + 4 * width) == 0);
  CHECK(ledger.prepare(kTxTimeoutUs, first));
  ledger.confirm(true);
  CHECK(ledger.admit(kTxTimeoutUs, kTxTimeoutUs + kPacket));

  Binding other = binding;
  ++other.credential[12];
  ledger.configure(kRules, other, 0, &next);
  CHECK(ledger.result() == Restore::MISMATCH && ledger.availableUs(kWindow) == 0);
  other = binding;
  ++other.credential[4];
  ledger.configure(kRules, other, 0, &next);
  CHECK(ledger.result() == Restore::MISMATCH);
  other = binding;
  ++other.profile;
  ledger.configure(kRules, other, 0, &next);
  CHECK(ledger.result() == Restore::MISMATCH);
  ledger.configure({{kWindow, kLimit - 1}, {}}, binding, 0, &next);
  CHECK(ledger.result() == Restore::MISMATCH);
  next.bytes[17] ^= 1;
  ledger.configure(kRules, binding, 0, &next);
  CHECK(ledger.result() == Restore::CORRUPT && ledger.availableUs(kWindow) == 0);
  ledger.configure(kRules, binding, 0, nullptr, Restore::UNREADABLE);
  CHECK(ledger.result() == Restore::UNREADABLE && ledger.availableUs(kWindow) == 0);
  std::puts("PASS: ledger CRC, identity and rule binding, fallback, relative ages, and verified lease");
}

struct Burst { uint64_t start, end; };

static uint64_t overlap(const std::vector<Burst> &bursts, uint64_t end) {
  const uint64_t start = end >= kWindow ? end - kWindow : 0;
  uint64_t total = 0;
  for (const auto &b : bursts) {
    const uint64_t low = std::max(b.start, start), high = std::min(b.end, end);
    if (high > low) total += high - low;
  }
  return total;
}

static void loadedWindow() {
  Ledger ledger;
  Record flash;
  Binding binding;
  ledger.configure(kRules, binding, 0);
  uint64_t now = ledger.fallbackUntilUs();
  for (unsigned i = 0; i < 32; ++i) {
    ledger.reserveFrame(now, kSecond, 15 * kSecond);
    if (ledger.prepare(now, flash)) ledger.confirm(true);
    CHECK(ledger.admit(now, kTxTimeoutUs + kSecond));
    now += kSecond;
    ledger.settle(now, kSecond);
  }
  // The simulated cut removes the volatile credits just below the 36 s
  // ceiling. Even though no wall time elapsed, a stale checkpoint cannot
  // buy a new frame that would cross the ceiling.
  ledger.configure(kRules, binding, 0, &flash);
  CHECK(ledger.result() == Restore::RESTORED);
  CHECK(ledger.usedUs(0, kTxTimeoutUs) >= 32 * kSecond);
  if (ledger.prepare(kTxTimeoutUs, flash)) ledger.confirm(true);
  CHECK(!ledger.reserveFrame(kTxTimeoutUs, 4 * kSecond + 1, 15 * kSecond));
  CHECK(!ledger.admit(kTxTimeoutUs, 4 * kSecond + 1));
  std::puts("PASS: loaded-window recovery refuses a TX that would exceed the true limit");
}

static void powerCuts() {
  std::mt19937 rng(0x8023u);
  uint64_t worst = 0;
  unsigned starts = 0, cuts = 0, lightResumes = 0, checkpoints = 0;
  for (unsigned sequence = 0; sequence < 10000; ++sequence) {
    Ledger ledger;
    Record flash;
    bool haveFlash = false;
    Binding binding;
    uint64_t boot = 0, real = 0;
    ledger.configure(kRules, binding, 0);
    real += ledger.fallbackUntilUs();
    std::vector<Burst> history;
    for (unsigned step = 0; step < 190; ++step) {
      uint64_t up = real - boot;
      Record candidate;
      bool cut = false;
      if (rng() % 3 == 0 && ledger.checkpoint(up, candidate) && rng() % 13 != 0) {
        flash = candidate;
        haveFlash = true;
        ++checkpoints;
      }
      if (ledger.prepare(up, candidate)) {
        const bool durable = rng() % 13 != 0;
        cut = rng() % 89 == 0;
        if (durable) {
          flash = candidate;
          haveFlash = true;
        }
        if (!cut) ledger.confirm(durable && rng() % 17 != 0);
      }
      const uint32_t span = 50000 + rng() % 950000;
      if (!cut && ledger.admit(up, span + kTxTimeoutUs)) {
        ++starts;
        CHECK(haveFlash);
        ledger.deferCompletion(up + kTxTimeoutUs);
        cut = rng() % 43 == 0;
        const uint64_t sent = cut ? rng() % (span + 1) : span;
        if (sent) history.push_back({real, real + sent});
        real += sent;
        if (!cut) ledger.settle(up + span, span);
      }
      if (cut || rng() % 47 == 0) {
        ++cuts;
        real += rng() % 2 ? uint64_t(rng()) % (2 * kWindow) : 0;
        boot = real;
        ledger.configure(kRules, binding, 0, haveFlash ? &flash : nullptr);
        if (haveFlash) CHECK(ledger.result() == Restore::RESTORED);
        // A valid light ledger can buy fresh credit as soon as the watchdog
        // grace is over. Previous downtime is deliberately unknown to it.
        if (haveFlash && ledger.usedUs(0, kTxTimeoutUs) < 8 * kSecond) {
          CHECK(ledger.prepare(kTxTimeoutUs, candidate));
          flash = candidate;
          ledger.confirm(true);
          CHECK(ledger.admit(kTxTimeoutUs, kTxTimeoutUs + kPacket));
          history.push_back({real + kTxTimeoutUs, real + kTxTimeoutUs + kPacket});
          ledger.settle(kTxTimeoutUs + kPacket, kPacket);
          real += kPacket;
          ++lightResumes;
        }
        real += kTxTimeoutUs;
      }
      real += sequence % 2 ? rng() % (10 * kSecond) : rng() % (180 * kSecond);
    }
    // On a piecewise-linear sliding sum a maximum occurs at one of these
    // breakpoints (or the same value persists between two of them).
    for (const auto &b : history)
      for (const auto endpoint : {b.start, b.end, b.start + kWindow, b.end + kWindow}) {
        const uint64_t used = overlap(history, endpoint);
        worst = std::max(worst, used);
        CHECK(used <= kLimit);
      }
  }
  CHECK(starts > 100000 && cuts > 10000 && lightResumes > 100 && checkpoints > 1000);
  std::printf("PASS: 10000 randomized power-cut sequences, %u TXs, %u cuts, %u light restores, %u wait checkpoints; "
              "worst %.6f s / 36 s\n", starts, cuts, lightResumes, checkpoints, worst / double(kSecond));
}

static void countdownAndWaiver() {
  Binding binding;
  binding.profile = 1;
  Ledger ledger;
  Record flash;
  const uint64_t width = regulatory::airtimeBucketUs(kWindow);
  ledger.configure(kRules, binding, 0);
  ledger.expectFrame(kPacket);
  const uint64_t clears = ledger.fallbackUntilUs();
  CHECK(ledger.readyAtUs(kTxTimeoutUs) == clears);
  CHECK(!ledger.prepare(kTxTimeoutUs, flash));
  // 30 minutes into the first-boot wait the countdown is saved.
  const uint64_t half = 1800 * kSecond;
  CHECK(ledger.checkpoint(half, flash) && ledger.checkpoints() == 1);
  CHECK(ledger.result() == Restore::MISSING);
  // Restart: the remaining wait is resumed, never shortened.
  ledger.configure(kRules, binding, 0, &flash);
  ledger.expectFrame(kPacket);
  CHECK(ledger.result() == Restore::RESTORED);
  const uint64_t resumed = ledger.readyAtUs(kTxTimeoutUs);
  CHECK(resumed >= clears - half && resumed <= clears - half + kTxTimeoutUs + width);
  CHECK(ledger.availableUs(resumed - 1) < kTxTimeoutUs + kPacket);
  CHECK(ledger.prepare(resumed, flash));
  ledger.confirm(true);
  CHECK(ledger.admit(resumed, kTxTimeoutUs + kPacket));
  ledger.settle(resumed + kPacket, kPacket);
  // No checkpoint once a frame fits.
  CHECK(!ledger.checkpoint(resumed + kPacket, flash));

  // Waiver: refused after a TX in this boot.
  CHECK(!ledger.waive(resumed + kPacket));
  // Fresh boot without history: the attestation clears the boot charge.
  ledger.configure(kRules, binding, 0);
  ledger.expectFrame(kPacket);
  CHECK(ledger.waive(kTxTimeoutUs) && ledger.waived());
  CHECK(ledger.readyAtUs(kTxTimeoutUs) == kTxTimeoutUs && ledger.fallbackUntilUs() == 0);
  CHECK(ledger.prepare(kTxTimeoutUs, flash));
  ledger.confirm(true);
  CHECK(ledger.admit(kTxTimeoutUs, kTxTimeoutUs + kPacket));
  ledger.settle(kTxTimeoutUs + kPacket, kPacket);
  CHECK(!ledger.waive(kTxTimeoutUs + kPacket));
  // The lease written after the waiver restores without a new window.
  ledger.configure(kRules, binding, 0, &flash);
  ledger.expectFrame(kPacket);
  CHECK(ledger.result() == Restore::RESTORED && ledger.readyAtUs(kTxTimeoutUs) == kTxTimeoutUs);
  // Unlimited profiles never wait, checkpoint or waive.
  ledger.configure({}, binding, 0);
  CHECK(ledger.readyAtUs(5) == 5 && !ledger.checkpoint(kSecond, flash) && !ledger.waive(kSecond));
  std::puts("PASS: first-boot countdown survives a restart; operator waiver only before any TX");
}

int main() {
  codec();
  countdownAndWaiver();
  loadedWindow();
  powerCuts();
}
