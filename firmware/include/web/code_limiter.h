// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Limits how often the access code of the dashboard can be guessed. Every
// address on the access point earns one attempt per kAttemptMs, from its first
// contact on, and keeps at most kBurst. Only a wrong code uses an attempt up.
// A new address and a restart begin without an attempt, so neither of them
// gives one, and a table of kPeers addresses bounds all of them together to
// kPeers attempts per kAttemptMs. Nobody is locked out: the wait of an address
// never exceeds kAttemptMs and never depends on what another address sends,
// while at most kPeers addresses are in use. Pure C++17 for the native tests.
#include <cstddef>
#include <cstdint>

namespace gw {

class CodeLimiter {
 public:
  static constexpr uint64_t kAttemptMs = 20000;
  static constexpr uint64_t kBurst = 3;
  static constexpr size_t kPeers = 4;  // The access point accepts 4 devices.

  // Milliseconds until this address may try a code. 0: compare it now.
  uint64_t waitMs(uint32_t peer, uint64_t now) {
    const Peer &p = find(peer, now);
    const uint64_t earned = now - p.since;
    return earned >= kAttemptMs ? 0 : kAttemptMs - earned;
  }
  // The compared code was wrong. Call it only after waitMs() returned 0.
  void wrong(uint32_t peer, uint64_t now) {
    Peer &p = find(peer, now);
    if (now - p.since > kBurst * kAttemptMs) p.since = now - kBurst * kAttemptMs;
    p.since += kAttemptMs;
  }

 private:
  struct Peer {
    uint64_t since = 0;  // Attempts are earned from here on.
    uint64_t seen = 0;
    uint32_t address = 0;
    bool used = false;
  };
  Peer &find(uint32_t address, uint64_t now) {
    Peer *oldest = peers_;
    for (Peer &p : peers_) {
      if (p.used && p.address == address) {
        p.seen = now;
        return p;
      }
      if (oldest->used && (!p.used || p.seen < oldest->seen)) oldest = &p;
    }
    oldest->since = oldest->seen = now;
    oldest->address = address;
    oldest->used = true;
    return *oldest;
  }
  Peer peers_[kPeers];
};

}  // namespace gw
