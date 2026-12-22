// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "core/bytes.h"
#include <cstddef>
#include <initializer_list>

namespace gw::adaptive::enterprise {
constexpr size_t kPemCapacity = 4097, kSsidCapacity = 33;
// Version 1 profiles (LoraExperimental v0.2.x) stored no SSID; that firmware
// joined only the "Midea" SSID, so an upgraded v1 record keeps that name.
constexpr char kV1Ssid[] = "Midea";

inline bool ssidText(const char *ssid, size_t capacity) {
  const void *end = memchr(ssid, 0, capacity);
  if (!end || !ssid[0]) return false;
  const size_t length = static_cast<const char *>(end) - ssid;
  if (length > 32) return false;
  for (size_t i = 0; i < length; ++i) {
    const auto ch = static_cast<unsigned char>(ssid[i]);
    if (ch < 0x20 || ch == 0x7f) return false;
  }
  return true;
}

inline bool hostname(const char *name, size_t length) {
  if (!length || length > 253) return false;
  size_t label = 0;
  for (size_t i = 0; i < length; ++i) {
    const char ch = name[i];
    if (ch == '.') {
      if (!label || name[i - 1] == '-') return false;
      label = 0;
      continue;
    }
    const bool alnum = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9');
    if ((!alnum && (ch != '-' || !label)) || ++label > 63) return false;
  }
  return label && name[length - 1] != '-';
}

inline bool pemText(const char *pem, size_t capacity) {
  constexpr char begin[] = "-----BEGIN CERTIFICATE-----";
  constexpr char end[] = "-----END CERTIFICATE-----";
  return memchr(pem, '\0', capacity) && !strncmp(pem, begin, sizeof(begin) - 1) &&
         strstr(pem, end) && !strstr(pem, "PRIVATE KEY");
}

inline bool ready(bool trustedCa, bool clockReady) { return trustedCa && clockReady; }

struct Login {
  char identity[129]{}, anonymous[129]{}, username[129]{}, password[129]{}, domain[254]{};
  ~Login() { wipe(this, sizeof(*this)); }

  bool valid() const {
    if (!identity[0] || !username[0] || !password[0]) return false;
    for (const auto field : {identity, anonymous, username, password}) {
      size_t i = 0;
      for (; i < sizeof(identity) && field[i]; ++i) {
        const auto ch = static_cast<unsigned char>(field[i]);
        if (ch < 0x20 || ch == 0x7f) return false;
      }
      if (i == sizeof(identity)) return false;
    }
    return memchr(domain, 0, sizeof(domain)) && (!domain[0] || hostname(domain, strlen(domain)));
  }

  bool sameAccount(const Login &other) const {
    return !strcmp(username, other.username) && !strcmp(password, other.password);
  }
};

struct Profile {
  uint8_t version = 2;
  Login login;
  char ca[kPemCapacity]{};
  char ssid[kSsidCapacity]{};  // appended in version 2; v1 records end before it

  bool valid() const {
    return version == 2 && login.valid() && ssidText(ssid, sizeof(ssid)) && (!ca[0] || pemText(ca, sizeof(ca)));
  }
  // Converts a record read with kV1Bytes into version 2.
  bool upgradeV1() {
    if (version != 1) return false;
    memcpy(ssid, kV1Ssid, sizeof(kV1Ssid));
    version = 2;
    return valid();
  }
};
constexpr size_t kV1Bytes = offsetof(Profile, ssid);
static_assert(kV1Bytes == 1 + 4 * 129 + 254 + kPemCapacity, "v1 enterprise record layout");

// Whether a failed login may have cost the directory account one attempt.
// The password travels only inside the finished TLS tunnel, so an attempt that
// ended earlier (no answer from RADIUS, wrong certificate, short memory) never
// counts, whatever reason the driver reports. After that point every attempt
// that did not bring the link up counts, because a rejection can also show up
// as a timeout. An error of the key exchange means the login had succeeded.
struct LoginResult {
  bool tunnelOpened = false;  // the TLS tunnel of this attempt was finished
  bool linkUp = false;        // the station had associated completely
  bool rejected = false;      // the driver reported an authentication failure
  bool keyExchange = false;   // the driver reported a key handshake timeout
};
inline bool countsAgainstAccount(const LoginResult &r) {
  if (!r.tunnelOpened || r.keyExchange) return false;
  // On an established link a lost beacon is no login result, but a rejected
  // re-authentication is.
  return r.rejected || !r.linkUp;
}

class Retry {
 public:
  static constexpr uint8_t kAuthLimit = 3;
  static constexpr uint32_t kFirstDelay = 30, kMaxDelay = 900, kHeapWait = 10;

  bool locked() const { return authFailures_ >= kAuthLimit; }
  bool due(uint64_t now) const { return !locked() && now >= retryAt_; }
  uint8_t authFailures() const { return authFailures_; }
  void reset() { *this = {}; }

  // The login did not start because memory was short. Nothing was sent, so
  // neither the failure count nor the growing delay changes.
  uint32_t defer(uint64_t now) {
    retryAt_ = now + kHeapWait;
    return kHeapWait;
  }

  uint32_t fail(uint64_t now, bool authFailure, uint32_t entropy) {
    if (authFailure && !locked()) ++authFailures_;
    const uint32_t spread = delay_ / 4;
    const uint32_t range = delay_ == kMaxDelay ? delay_ - spread : delay_;
    const uint32_t wait = range + entropy % (spread + 1);
    retryAt_ = now + wait;
    delay_ = delay_ >= kMaxDelay / 2 ? kMaxDelay : delay_ * 2;
    return wait;
  }

 private:
  uint64_t retryAt_ = 0;
  uint32_t delay_ = kFirstDelay;
  uint8_t authFailures_ = 0;
};
}  // namespace gw::adaptive::enterprise
