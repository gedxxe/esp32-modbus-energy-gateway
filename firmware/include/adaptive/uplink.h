// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "adaptive/enterprise_profile.h"
#include "adaptive/website.h"
#include <atomic>
#include <memory>

namespace gw::adaptive::website {
// One website task owns this station and every website HTTPS exchange.
class Uplink {
 public:
  bool start();
  void setEnterprise(std::unique_ptr<enterprise::Profile> profile);
  void setPsk(const WifiSettings &profile);
  bool tick(uint64_t now, bool clockReady, bool (*heapReady)());
  const EnterpriseStatus &status() const { return status_; }

 private:
  enum class Phase { Fallback, Prepare, Connecting, Online, Cleanup };
  bool connectEnterprise();
  bool cleanup(uint64_t now);
  void failed(uint64_t now, unsigned reason, const char *label, bool auth);
  bool fallback(uint64_t now, unsigned reason);
  bool hasIp() const;
  void finishHeap();

  std::atomic<unsigned> disconnectReason_{0};
  void *station_ = nullptr;
  std::unique_ptr<enterprise::Profile> enterprise_, pending_;
  WifiSettings psk_;
  enterprise::Retry retry_;
  EnterpriseStatus status_;
  HeapLowWater heap_;
  Phase phase_ = Phase::Fallback;
  uint64_t deadline_ = 0, pskAt_ = 0, cleanupAt_ = 0;
  uint32_t pskDelay_ = 0;
  bool replace_ = false, pskChanged_ = false, heapActive_ = false;
};
}  // namespace gw::adaptive::website
