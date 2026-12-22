// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "adaptive/enterprise_profile.h"
#include "adaptive/heap_admission.h"
#include "adaptive/heap_trace.h"
#include "adaptive/uplink_policy.h"
#include "adaptive/website.h"
#include <esp_netif.h>
#include <atomic>
#include <memory>

namespace gw::adaptive::website {
// One website task owns this station and every website HTTPS exchange.
class Uplink {
 public:
  bool start();
  void setEnterprise(std::unique_ptr<enterprise::Profile> profile);
  void setPsk(const WifiSettings &profile);
  bool tick(uint64_t now, bool clockReady, HeapVerdict (*heap)());
  const EnterpriseStatus &status() const { return status_; }
  // Learn the RADIUS chain with a throwaway identity (see eap_capture.h).
  // An empty SSID uses the saved enterprise profile's SSID.
  void requestLearn(const char *ssid);

 private:
  using Phase = UplinkPhase;
  bool connectEnterprise();
  bool connectLearn();
  void reportLearn(unsigned reason);
  bool cleanup(uint64_t now);
  void failed(uint64_t now, unsigned reason, const char *label, bool auth);
  bool countsAgainstAccount(unsigned reason) const;
  bool stay(uint64_t now, unsigned reason, bool turn);
  bool fallback(uint64_t now, unsigned reason);
  bool hasIp(uint64_t now);
  void finishHeap();

  std::atomic<unsigned> disconnectReason_{0};
  std::atomic<bool> linkUp_{false};  // associated, including the key exchange
  esp_netif_t *station_ = nullptr;
  std::unique_ptr<enterprise::Profile> pending_;
  std::unique_ptr<enterprise::Login> login_;
  std::unique_ptr<char[]> radiusCa_;  // CA chain mode only; a pinned certificate needs just pin_
  WifiSettings psk_;
  enterprise::Retry retry_;
  BlockWait blockWait_;
  EnterpriseStatus status_;
  HeapLowWater heap_;
  HeapTurn turn_{heapAdmission(), HeapUser::RadiusLogin};  // held from admission to the end of a login
  Phase phase_ = Phase::Fallback;
  uint64_t deadline_ = 0, pskAt_ = 0, cleanupAt_ = 0;
  uint32_t pskDelay_ = 0;
  uint64_t askedAt_ = 0;  // time of driverAnswer_
  DriverAnswer driverAnswer_ = DriverAnswer::None;
  HeapSample heapBefore_;
  size_t lowestFree_ = 0, smallestBlock_ = 0;
  bool replace_ = false, configured_ = false, profileMemoryError_ = false;
  bool pskChanged_ = false, heapActive_ = false, learnRequested_ = false;
  bool leafPin_ = false;   // stored PEM is the server leaf, not a CA
  bool trusted_ = false;   // a usable pin or CA is loaded
  char ssid_[enterprise::kSsidCapacity]{}, learnSsid_[enterprise::kSsidCapacity]{};
  uint8_t pin_[32]{};
};
}  // namespace gw::adaptive::website
