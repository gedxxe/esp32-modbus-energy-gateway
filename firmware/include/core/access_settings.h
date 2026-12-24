// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Owner-chosen, persistent access-point password and dashboard access code.
// Never compiled into the firmware: the owner sets them once from the
// dashboard; they live only in the device's NVS. Without a stored
// record the gateway runs in first-setup mode: a random Wi-Fi password for each
// start and no access code, with a dashboard banner asking the owner to set
// them. With a stored record that cannot be read it also needs a random code,
// see startMode().
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace gw { namespace access {

constexpr size_t kMinLength = 8;   // WPA2-PSK minimum.
constexpr size_t kMaxLength = 63;  // WPA2-PSK passphrase maximum.
constexpr char kNamespace[] = "gw_access", kKey[] = "record";

// Printable ASCII without spaces, so it can be typed on any phone keyboard
// and survives HTTP headers unchanged.
inline bool valid(const char *s) {
  if (!s) return false;
  const size_t n = strlen(s);
  if (n < kMinLength || n > kMaxLength) return false;
  for (size_t i = 0; i < n; ++i)
    if (s[i] < 0x21 || s[i] > 0x7E) return false;
  return true;
}

struct Settings {
  char ap[kMaxLength + 1] = {};
  char code[kMaxLength + 1] = {};
};

// Record: "GAC1" | apLen | ap | codeLen | code | crc32 (little endian).
constexpr size_t kRecordMax = 4 + 1 + kMaxLength + 1 + kMaxLength + 4;

inline uint32_t crc32(const uint8_t *p, size_t n) {
  uint32_t crc = 0xFFFFFFFFu;
  for (size_t i = 0; i < n; ++i) {
    crc ^= p[i];
    for (int b = 0; b < 8; ++b) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
  }
  return ~crc;
}

inline size_t encode(const Settings &s, uint8_t (&out)[kRecordMax]) {
  if (!valid(s.ap) || !valid(s.code)) return 0;
  const size_t a = strlen(s.ap), c = strlen(s.code);
  size_t n = 0;
  memcpy(out, "GAC1", 4); n = 4;
  out[n++] = uint8_t(a); memcpy(out + n, s.ap, a); n += a;
  out[n++] = uint8_t(c); memcpy(out + n, s.code, c); n += c;
  const uint32_t crc = crc32(out, n);
  for (int i = 0; i < 4; ++i) out[n++] = uint8_t(crc >> (8 * i));
  return n;
}

inline bool decode(const uint8_t *p, size_t n, Settings &out) {
  if (!p || n < 4 + 1 + kMinLength + 1 + kMinLength + 4 || n > kRecordMax || memcmp(p, "GAC1", 4)) return false;
  uint32_t stored = 0;
  for (int i = 0; i < 4; ++i) stored |= uint32_t(p[n - 4 + i]) << (8 * i);
  if (stored != crc32(p, n - 4)) return false;
  Settings s;
  size_t at = 4;
  const size_t a = p[at++];
  if (a > kMaxLength || at + a + 1 > n - 4) return false;
  memcpy(s.ap, p + at, a); at += a;
  const size_t c = p[at++];
  if (c > kMaxLength || at + c != n - 4) return false;
  memcpy(s.code, p + at, c);
  if (!valid(s.ap) || !valid(s.code)) return false;
  out = s;
  return true;
}

// The Wi-Fi password of a start without a stored record. 12 characters of 31
// are 59 bits, enough against a recorded login, and fit on one display line.
constexpr size_t kSetupLength = 12;
inline void setupPassword(const uint8_t *random, char (&out)[kMaxLength + 1]) {
  constexpr char alphabet[] = "23456789abcdefghjkmnpqrstuvwxyz";
  for (size_t i = 0; i < kSetupLength; ++i) out[i] = alphabet[random[i] % (sizeof(alphabet) - 1)];
  out[kSetupLength] = 0;
}

// The Host header of a page that was opened at the address of the Gateway.
inline bool ownHost(const char *host) {
  return !strcmp(host, "192.168.4.1") || !strcmp(host, "192.168.4.1:80");
}

// How the Gateway starts its access point. Only a unit without a record may
// work without an access code. A record that exists but cannot be read or
// decoded means that the owner had closed this Gateway, so it stays closed.
enum class Read : uint8_t { Missing, Found, Error };
enum class Start : uint8_t { FirstSetup, Saved, Unreadable };
inline Start startMode(Read read, const uint8_t *record, size_t size, Settings &out) {
  if (read == Read::Missing) return Start::FirstSetup;
  return read == Read::Found && decode(record, size, out) ? Start::Saved : Start::Unreadable;
}

}} // namespace gw::access
