// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Which network time the Gateway accepts, and which time servers it asks.
// Pure C++17 for the native tests.
//
// The clock is needed only to check certificate dates; record times come from
// the Clients. NTP is not authenticated, whichever server answers: whoever
// controls the DHCP answer also controls the DNS answer for a public pool. So
// a time server from DHCP adds no new trust, and every answer passes the same
// check: never before the floor, never absurdly far ahead.
#include <cstddef>
#include <cstdint>

namespace gw::adaptive::website {

constexpr int64_t civilDays(int y, int m, int d) {  // days since 1970-01-01
  y -= m <= 2;
  const int era = (y >= 0 ? y : y - 399) / 400;
  const int yoe = y - era * 400;
  const int doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  return int64_t(era) * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468;
}

enum class ClockSource : uint8_t { None, SavedHost, Dhcp, Pool, PoolBackup, Operator };
inline const char *clockSourceName(ClockSource source) {
  switch (source) {
    case ClockSource::None: return "none";
    case ClockSource::SavedHost: return "saved_host";
    case ClockSource::Dhcp: return "dhcp";
    case ClockSource::Pool: return "pool.ntp.org";
    case ClockSource::PoolBackup: return "time.google.com";
    case ClockSource::Operator: return "operator";
  }
  return "unknown";
}

constexpr int64_t kDay = 86400;
constexpr int64_t kClockHorizon = 10 * 366 * kDay;  // beyond the build date

// The floor starts at the build date. A server time received over a verified
// TLS session raises it, so later answers cannot go back behind that point.
struct ClockFloor {
  int64_t build = 0, verified = 0;
  int64_t value() const { return verified > build ? verified : build; }
  // `local` is the clock that verified the certificate. Only a server that
  // agrees with it counts; one day of margin allows for a wrong server clock.
  bool verify(int64_t server, int64_t local) {
    const int64_t apart = server > local ? server - local : local - server;
    const int64_t next = (server < local ? server : local) - kDay;
    if (apart > kDay || next <= value()) return false;
    verified = next;
    return true;
  }
};
inline bool acceptsNetworkTime(int64_t seconds, const ClockFloor &floor) {
  return seconds >= floor.value() && seconds <= floor.build + kClockHorizon && seconds <= int64_t(UINT32_MAX);
}

// lwIP asks its servers in slot order and moves on after a timeout.
constexpr size_t kNtpSlots = 3;
struct NtpPlan {
  ClockSource slots[kNtpSlots]{};
  bool operator==(const NtpPlan &other) const {
    for (size_t i = 0; i < kNtpSlots; ++i) if (slots[i] != other.slots[i]) return false;
    return true;
  }
};
constexpr uint8_t sourceBit(ClockSource source) { return uint8_t(1u << uint8_t(source)); }
// `refused` holds the sources whose last answer was not acceptable. If nothing
// else is left, all known sources are asked again.
inline NtpPlan planNtp(bool savedHost, bool dhcp, uint8_t refused) {
  const auto fill = [&](uint8_t skip) {
    NtpPlan plan;
    size_t n = 0;
    for (const auto source : {ClockSource::SavedHost, ClockSource::Dhcp, ClockSource::Pool, ClockSource::PoolBackup}) {
      if ((source == ClockSource::SavedHost && !savedHost) || (source == ClockSource::Dhcp && !dhcp) ||
          (skip & sourceBit(source)) || n == kNtpSlots) continue;
      plan.slots[n++] = source;
    }
    return plan;
  };
  const NtpPlan plan = fill(refused);
  return plan.slots[0] == ClockSource::None ? fill(0) : plan;
}

// "2026-12-22T15:04:05.678Z" with or without quotes; 0 if it is anything else.
inline int64_t parseServerTime(const char *text, size_t size) {
  if (size && *text == '"') { ++text; --size; }
  constexpr char shape[] = "dddd-dd-ddTdd:dd:dd";
  int field[6]{};
  size_t f = 0;
  if (size < sizeof(shape)) return 0;
  for (size_t i = 0; i < sizeof(shape) - 1; ++i) {
    if (shape[i] == 'd') {
      if (text[i] < '0' || text[i] > '9') return 0;
      field[f] = field[f] * 10 + (text[i] - '0');
    } else {
      if (text[i] != shape[i]) return 0;
      ++f;
    }
  }
  size_t at = sizeof(shape) - 1;
  if (text[at] == '.') {
    ++at;
    while (at < size && text[at] >= '0' && text[at] <= '9') ++at;
  }
  if (at >= size || text[at] != 'Z') return 0;
  if (field[0] < 1970 || field[1] < 1 || field[1] > 12 || field[2] < 1 || field[2] > 31 || field[3] > 23 ||
      field[4] > 59 || field[5] > 60) return 0;
  return civilDays(field[0], field[1], field[2]) * kDay + field[3] * 3600 + field[4] * 60 + field[5];
}

}  // namespace gw::adaptive::website
