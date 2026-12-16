// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "adaptive/outbox.h"

namespace gw::adaptive::website {

constexpr char kVersion[] = "LoraExperimental v0.2.0";
constexpr uint16_t kLastNode = 128;
constexpr size_t kMaxCache = 24000;

inline bool nodeId(unsigned node) { return node >= 2 && node <= kLastNode; }
inline void fingerprintText(uint32_t value, char (&out)[9]) {
  snprintf(out, sizeof(out), "%08lx", static_cast<unsigned long>(value));
}

// Consume: stored or duplicate. Skip: the website will never accept these
// bytes (400, 409, 413, 415, 422): release the record, count it, keep going.
// Hold: this Client's card or binding is not usable now (403, 404): leave the
// record, retry it later, and keep forwarding other Clients. Retry: gateway
// credential, rate limit, server or connection problem, for every record.
enum class Delivery { Consume, Skip, Hold, Retry };
inline Delivery delivery(int status) {
  if (status == 201 || status == 200) return Delivery::Consume;
  if (status == 403 || status == 404) return Delivery::Hold;
  if (status == 401 || status == 429 || status < 400 || status >= 500) return Delivery::Retry;
  return Delivery::Skip;
}

// Records are forwarded from a small window of unconsumed records, so one
// Client waiting for its binding never stops the others. The outbox cursor
// only moves over a contiguous run of finished records after `consumed`.
constexpr size_t kWindow = 8, kDoneCapacity = 64;
constexpr uint32_t kScanLimit = 256;
inline uint32_t releasable(uint32_t consumed, const uint32_t *done, size_t count) {
  uint32_t next = consumed;
  for (bool advanced = true; advanced;) {
    advanced = false;
    for (size_t i = 0; i < count; ++i)
      if (done[i] == next + 1) { ++next; advanced = true; }
  }
  return next;
}

inline uint32_t retrySeconds(uint32_t previous) {
  return !previous ? 2 : previous >= 150 ? 300 : previous * 2;
}

inline size_t ingestRequest(uint16_t node, const fort::iot::Event &event, char *out, size_t capacity) {
  if (!nodeId(node) || !event.size || event.size >= sizeof(event.json)) return 0;
  const int n = snprintf(out, capacity, "{\"action\":\"ingest\",\"lora_node_id\":%u,\"event\":%.*s}",
                         unsigned(node), int(event.size), event.json);
  return n > 0 && size_t(n) < capacity ? size_t(n) : 0;
}

struct Card {
  fort::iot::Binding identity;
  char plant[65]{}, name[321]{}, location[321]{};
  uint16_t node = 0;       // 0 identifies an unbound candidate.
  uint32_t fingerprint = 0;
};

inline bool cardValid(const Card &c) {
  return memchr(c.identity.device, 0, sizeof(c.identity.device)) &&
      memchr(c.identity.meter, 0, sizeof(c.identity.meter)) &&
      memchr(c.identity.profile, 0, sizeof(c.identity.profile)) &&
      memchr(c.plant, 0, sizeof(c.plant)) && memchr(c.name, 0, sizeof(c.name)) &&
      memchr(c.location, 0, sizeof(c.location)) && fort::iot::valid(c.identity) && c.plant[0] &&
      (!c.node || (nodeId(c.node) && c.fingerprint == fort::lora_app::deviceFingerprint(c.identity.device)));
}

// Cache header: WC01, credential scope, AL08 generation. Trailing CRC covers
// the entire snapshot. Fields use their actual UTF-8 lengths, including NUL.
constexpr size_t kCacheHeader = 12, kCacheFooter = 4;
inline size_t encodeCard(const Card &c, uint8_t *out, size_t capacity) {
  if (capacity < 6 || !cardValid(c)) return 0;
  put16(out, c.node);
  put32(out + 2, c.fingerprint);
  size_t n = 6;
  for (const char *field : {c.identity.device, c.identity.meter, c.identity.profile, c.plant, c.name, c.location}) {
    const size_t length = strlen(field) + 1;
    if (length > capacity - n) return 0;
    memcpy(out + n, field, length);
    n += length;
  }
  return n;
}

inline size_t decodeCard(const uint8_t *in, size_t size, Card &c) {
  if (size < 6) return 0;
  c.node = get16(in);
  c.fingerprint = get32(in + 2);
  size_t n = 6;
  const size_t capacities[] = {sizeof(c.identity.device), sizeof(c.identity.meter), sizeof(c.identity.profile),
                               sizeof(c.plant), sizeof(c.name), sizeof(c.location)};
  unsigned index = 0;
  for (char *field : {c.identity.device, c.identity.meter, c.identity.profile, c.plant, c.name, c.location}) {
    const auto *end = static_cast<const uint8_t *>(memchr(in + n, 0, size - n));
    const size_t capacity = capacities[index++];
    if (!end || size_t(end - (in + n)) >= capacity) return 0;
    const size_t length = size_t(end - (in + n)) + 1;
    memcpy(field, in + n, length);
    // The durable identity pin hashes the zero-padded identity fields.
    memset(field + length, 0, capacity - length);
    n += length;
  }
  return cardValid(c) ? n : 0;
}

inline void sealCache(uint8_t *out, size_t size, uint32_t scope, uint32_t generation) {
  memcpy(out, "WC01", 4);
  put32(out + 4, scope);
  put32(out + 8, generation);
  put32(out + size - kCacheFooter, crc32(out, size - kCacheFooter));
}

inline bool validCache(const uint8_t *in, size_t size, uint32_t scope) {
  if (size < kCacheHeader + kCacheFooter || size > kMaxCache || memcmp(in, "WC01", 4) ||
      get32(in + 4) != scope || get32(in + size - kCacheFooter) != crc32(in, size - kCacheFooter)) return false;
  bool seen[kLastNode + 1]{};
  const size_t end = size - kCacheFooter;
  for (size_t pos = kCacheHeader; pos < end;) {
    Card c;
    const size_t n = decodeCard(in + pos, end - pos, c);
    if (!n || !c.node || seen[c.node]) return false;
    seen[c.node] = true;
    pos += n;
  }
  return true;
}
}  // namespace gw::adaptive::website
