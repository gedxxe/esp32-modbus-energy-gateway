// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// One turn for every operation that needs a large part of internal RAM for a
// short time. Without it two such operations can each pass their own check and
// then run out of memory together. Pure C++17 for the native tests.
//
// The turn belongs to the operation, not to a task: an HTTP handler may take it
// for a job that the storage task finishes. Nobody blocks inside this class.
#include <atomic>
#include <cstdint>

namespace gw::adaptive {

enum class HeapUser : uint8_t { None, Website, RadiusLogin, Pairing, Provisioning };
inline const char *heapUserName(HeapUser user) {
  switch (user) {
    case HeapUser::None: return "none";
    case HeapUser::Website: return "website";
    case HeapUser::RadiusLogin: return "radius_login";
    case HeapUser::Pairing: return "pairing";
    case HeapUser::Provisioning: return "provisioning";
  }
  return "unknown";
}

class HeapAdmission {
 public:
  bool enter(HeapUser user) {
    if (user == HeapUser::None) return false;
    HeapUser expected = HeapUser::None;
    return owner_.compare_exchange_strong(expected, user);
  }
  // Only the current owner can give the turn back, so a late or repeated call
  // cannot end the turn of another operation.
  bool leave(HeapUser user) {
    HeapUser expected = user;
    return user != HeapUser::None && owner_.compare_exchange_strong(expected, HeapUser::None);
  }
  HeapUser owner() const { return owner_.load(); }

 private:
  std::atomic<HeapUser> owner_{HeapUser::None};
};

// Holds a turn for one scope. handOver() leaves it with the operation when
// another task finishes the work and calls leave().
class HeapTurn {
 public:
  HeapTurn(HeapAdmission &admission, HeapUser user) : admission_(admission), user_(user) {}
  HeapTurn(const HeapTurn &) = delete;
  HeapTurn &operator=(const HeapTurn &) = delete;
  ~HeapTurn() { leave(); }
  bool enter() { return held_ || (held_ = admission_.enter(user_)); }
  void leave() { if (held_) { held_ = false; admission_.leave(user_); } }
  void handOver() { held_ = false; }
  bool held() const { return held_; }

 private:
  HeapAdmission &admission_;
  HeapUser user_;
  bool held_ = false;
};

// Firmware only, in adaptive/runtime.cpp.
HeapAdmission &heapAdmission();  // The single instance.
// Polls for the turn in the calling task. For HTTP and console handlers; the
// storage and website tasks call enter() and continue with other work instead.
bool waitForTurn(HeapTurn &turn, uint32_t milliseconds);
constexpr uint32_t kTurnWaitMs = 4000;  // Within the browser's 12 s request limit.

}  // namespace gw::adaptive
