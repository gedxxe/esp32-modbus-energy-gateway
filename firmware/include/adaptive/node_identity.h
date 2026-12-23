// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Identity of a node as other tasks read it. One task writes an entry, any task
// may read it. Pure C++17 for the native tests.
#include <atomic>
#include "adaptive/website_contract.h"

namespace gw::adaptive::website {

struct ReportedIdentity {
  std::atomic<uint32_t> generation{0}, fingerprint{0};
  std::atomic<bool> seen{false};  // written last, so a first value is read complete

  IdentityState state() const { return {generation.load(), fingerprint.load(), seen.load()}; }
  bool holds(uint32_t otherGeneration, uint32_t otherFingerprint) const {
    return seen.load() && generation.load() == otherGeneration && fingerprint.load() == otherFingerprint;
  }
  void publish(const IdentityState &state) {
    generation.store(state.generation);
    fingerprint.store(state.fingerprint);
    seen.store(true);
  }
};

// `verify` stores the value and reads it back. The entry changes only after that.
template <typename Verify>
bool rememberIdentity(ReportedIdentity &entry, uint32_t generation, uint32_t fingerprint, Verify verify) {
  IdentityState next = entry.state();
  if (!rememberFingerprint(next, generation, fingerprint, verify)) return false;
  entry.publish(next);
  return true;
}

}  // namespace gw::adaptive::website
