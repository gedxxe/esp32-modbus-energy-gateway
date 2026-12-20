// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "core/bytes.h"
#include <initializer_list>

namespace gw::adaptive::enterprise {
constexpr char kSsid[] = "Midea";
constexpr size_t kPemCapacity = 4097;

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
  uint8_t version = 1;
  Login login;
  char ca[kPemCapacity]{};

  bool valid() const { return version == 1 && login.valid() && (!ca[0] || pemText(ca, sizeof(ca))); }
};

class Retry {
 public:
  static constexpr uint8_t kAuthLimit = 3;
  static constexpr uint32_t kFirstDelay = 30, kMaxDelay = 900;

  bool locked() const { return authFailures_ >= kAuthLimit; }
  bool due(uint64_t now) const { return !locked() && now >= retryAt_; }
  uint8_t authFailures() const { return authFailures_; }
  void reset() { *this = {}; }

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
