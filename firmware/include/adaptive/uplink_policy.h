// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Decisions of the station state machine in adaptive/uplink.cpp that do not
// need the Wi-Fi driver. Pure C++17 for the native tests.
#include <cstdint>

namespace gw::adaptive::website {

enum class UplinkPhase : uint8_t { Fallback, Prepare, Connecting, Online, Cleanup, Learning };

// A login and a certificate probe hold the heap turn until they end.
constexpr bool holdsTurn(UplinkPhase phase) {
  return phase == UplinkPhase::Connecting || phase == UplinkPhase::Learning;
}
// Phases with an active supplicant. A new profile first ends it through the
// normal teardown, which also clears the credentials and the probe.
constexpr bool needsTeardown(UplinkPhase phase) {
  return holdsTurn(phase) || phase == UplinkPhase::Online || phase == UplinkPhase::Cleanup;
}

// The event of a lost connection can itself be lost when memory is short. The
// interface then keeps its address for good, so the driver is asked as well.
// Any driver error other than "not connected" says nothing about the link.
enum class DriverAnswer : uint8_t { None, Unknown, Connected, NotConnected };
enum class StationLink : uint8_t { Down, Ask, Up };
constexpr uint32_t kDriverAnswerSeconds = 3;
constexpr StationLink stationLink(bool interfaceUp, bool address, DriverAnswer answer, uint64_t age) {
  return !interfaceUp || !address ? StationLink::Down
         : answer == DriverAnswer::None || age >= kDriverAnswerSeconds ? StationLink::Ask
         : answer == DriverAnswer::NotConnected ? StationLink::Down : StationLink::Up;
}

enum class LoginStep : uint8_t { Stay, Prepare, Start };
// The station leaves the fallback network only when a login could start now.
// Both conditions are checked again after that, because the heap can change.
constexpr LoginStep loginStep(bool fallbackInUse, bool turn, bool heap) {
  return !turn || !heap ? LoginStep::Stay : fallbackInUse ? LoginStep::Prepare : LoginStep::Start;
}

// Result of the heap check for an operation that wants a block for a full
// 16 KB record.
enum class HeapVerdict : uint8_t { Short, BlockTooSmall, Ready };

// Such an operation often needs much less than that block. When the block alone
// is missing for a long time, one attempt per minute runs with the limit of an
// upload. Free heap, layout and turn are checked as usual by the caller.
class BlockWait {
 public:
  static constexpr uint32_t kAfter = 600, kEvery = 60;
  // The operation did not start, and only the block was too small.
  void blocked(uint64_t now) { if (!waiting_) { waiting_ = true; since_ = now; } }
  void completed() { *this = {}; }
  bool due(uint64_t now) const { return waiting_ && now >= since_ + kAfter && now >= next_; }
  void started(uint64_t now) { next_ = now + kEvery; }
  bool admits(HeapVerdict heap, uint64_t now) {
    if (heap == HeapVerdict::BlockTooSmall) blocked(now);
    return heap == HeapVerdict::Ready || (heap == HeapVerdict::BlockTooSmall && due(now));
  }

 private:
  bool waiting_ = false;
  uint64_t since_ = 0, next_ = 0;
};

}  // namespace gw::adaptive::website
