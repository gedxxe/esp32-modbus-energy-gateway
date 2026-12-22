// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "adaptive/outbox.h"

namespace gw::adaptive::website {

constexpr char kVersion[] = "LoraExperimental v0.3.0";
constexpr uint16_t kLastNode = 128;
constexpr size_t kMaxCache = 24000;
constexpr size_t kIngestResponseMax = 1024;

inline bool nodeId(unsigned node) { return node >= 2 && node <= kLastNode; }
inline void fingerprintText(uint32_t value, char (&out)[9]) {
  snprintf(out, sizeof(out), "%08lx", static_cast<unsigned long>(value));
}

// Classify only known application responses as terminal. Node and record
// holds leave the release cursor unchanged.
enum class Delivery { Consume, Reject, HoldRecord, HoldNode, Retry };
inline bool singleJsonObject(const uint8_t *bytes, size_t size) {
  auto space = [](uint8_t c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; };
  size_t pos = 0;
  while (pos < size && space(bytes[pos])) ++pos;
  if (pos == size || bytes[pos] != '{') return false;
  bool quoted = false, escaped = false;
  size_t depth = 0;
  for (; pos < size; ++pos) {
    const auto c = bytes[pos];
    if (quoted) {
      if (escaped) escaped = false;
      else if (c == '\\') escaped = true;
      else if (c == '"') quoted = false;
    } else if (c == '"') quoted = true;
    else if (c == '{') ++depth;
    else if (c == '}' && --depth == 0) {
      while (++pos < size && space(bytes[pos])) {}
      return pos == size;
    }
  }
  return false;
}

inline Delivery delivery(int status, const char *code, const char *receipt, const char *event) {
  if ((status == 201 || status == 200) && *event && !strcmp(receipt, event)) return Delivery::Consume;
  if ((status == 400 && !strcmp(code, "INVALID_IOT_EVENT")) ||
      (status == 409 && !strcmp(code, "EVENT_CONFLICT"))) return Delivery::Reject;
  if (status == 425 && !strcmp(code, "IOT_EVENT_TOO_EARLY")) return Delivery::HoldRecord;
  if (status == 403 || status == 404 || (status == 503 && !strcmp(code, "IOT_GAS_NOT_READY")))
    return Delivery::HoldNode;
  return Delivery::Retry;
}

constexpr size_t kWindow = 8, kMaxCandidates = 16;
inline uint32_t retryAfterSeconds(const char *value) {
  uint32_t seconds = 0;
  if (!*value) return UINT32_MAX;
  for (; *value; ++value) {
    if (*value < '0' || *value > '9' || seconds > (UINT32_MAX - uint32_t(*value - '0')) / 10) return UINT32_MAX;
    seconds = seconds * 10 + uint32_t(*value - '0');
  }
  return seconds;
}
inline bool quarantined(const StoredRecord &r, uint32_t attachment, uint32_t currentGeneration, uint32_t binding) {
  const uint32_t tag = attachment ? attachment : r.identityTag;
  return !tag || (attachment == 0 && r.generation != currentGeneration) || (binding && tag != binding);
}

struct IdentityState {
  uint32_t generation = 0, fingerprint = 0;
  bool loaded = false;
};

template <typename Verify>
bool rememberFingerprint(IdentityState &saved, uint32_t generation, uint32_t fingerprint, Verify verify) {
  if (saved.loaded && saved.generation == generation && saved.fingerprint == fingerprint) return true;
  uint8_t value[8];
  put32(value, generation);
  put32(value + 4, fingerprint);
  if (!verify(value, sizeof(value))) return false;
  saved = {generation, fingerprint, true};
  return true;
}

// Record holds (425 IOT_EVENT_TOO_EARLY) only arise inside the forwarding
// window, so a small table replaces one deadline per outbox slot (8 KiB of
// DRAM that TLS needs). When full, the hold expiring first is dropped; that
// record is only retried early and is held again by the next 425.
class ForwardingHolds {
 public:
  static constexpr size_t kRecordHolds = 4 * kWindow;
  void holdNode(uint16_t node) { if (nodeId(node)) nodes_[node] = true; }
  void retryNode(uint16_t node) { if (nodeId(node)) nodes_[node] = false; }
  void synced() { memset(nodes_, 0, sizeof(nodes_)); }
  bool nodeHeld(uint16_t node) const { return nodeId(node) && nodes_[node]; }
  uint32_t until(uint32_t seq) const {
    for (const auto &h : records_) if (seq && h.sequence == seq) return h.deadline;
    return 0;
  }
  void holdRecord(uint32_t seq, uint64_t now, uint32_t delay) {
    if (!seq) return;
    const uint64_t deadline = now + (delay == UINT32_MAX ? 60 : delay);
    Hold *slot = nullptr;
    for (auto &h : records_) if (h.sequence == seq) slot = &h;
    if (!slot) for (auto &h : records_) if (!h.sequence) { slot = &h; break; }
    if (!slot) {
      slot = &records_[0];
      for (auto &h : records_) if (h.deadline < slot->deadline) slot = &h;
    }
    *slot = {seq, deadline > UINT32_MAX ? UINT32_MAX : uint32_t(deadline)};
  }
  // The record got a new append number; its hold continues.
  void moved(uint32_t from, uint32_t to) {
    for (auto &h : records_) if (from && h.sequence == from) h.sequence = to;
  }
  void released(uint32_t seq) {
    for (auto &h : records_) if (seq && h.sequence == seq) h = {};
  }
  // The cursor moved from `from` to `through`: forget holds in that range.
  void releasedThrough(uint32_t from, uint32_t through) {
    for (auto &h : records_) if (h.sequence > from && h.sequence <= through) h = {};
  }
  bool ready(const StoredRecord &r, uint64_t now) const { return !nodeHeld(r.client) && now >= until(r.sequence); }
 private:
  struct Hold { uint32_t sequence = 0, deadline = 0; };
  bool nodes_[kLastNode + 1]{};
  Hold records_[kRecordHolds]{};
};

inline const char *quarantineReason(const StoredRecord &record, const SlotState &state,
                                    uint32_t generation, uint32_t binding) {
  if (state.retired != Retired::None) return nullptr;
  if (state.profileMismatch) return "record_profile_mismatch";
  return quarantined(record, state.attachment, generation, binding) ? "record_identity_mismatch" : nullptr;
}

inline bool buildDurableEvent(const StoredRecord &record, const fort::iot::Binding &binding,
                              fort::iot::Event &event) {
  fort::lora_app::Record app;
  return fort::lora_app::decode(record.bytes, record.length, app) &&
      fort::lora_app::toWebsiteEvent(app, binding, event);
}

template<class HasHeap, class DropCandidates>
bool tlsHeadroom(HasHeap hasHeap, DropCandidates dropCandidates) {
  if (hasHeap()) return true;
  dropCandidates();
  return hasHeap();
}

constexpr size_t kSyncRequestMax = 32 * 1024;
constexpr size_t kSyncRequestRowMax = 236;

inline bool syncCounters(char (&out)[80], uint32_t quota, uint32_t quarantinedRecords) {
  const int length = snprintf(out, sizeof(out), ",\"quota_not_admitted\":%lu,\"quarantined_records\":%lu",
      static_cast<unsigned long>(quota), static_cast<unsigned long>(quarantinedRecords));
  return length > 0 && size_t(length) < sizeof(out);
}
// Maximum roster with the bounded per-row formatter and diagnostics header.
static_assert((kLastNode - 1) * kSyncRequestRowMax + 512 < kSyncRequestMax);

enum class Resolution { Ineligible, Applied, StorageError };
inline Resolution resolveQuarantined(Outbox &box, const StoredRecord &record, SlotState state,
                                     uint32_t generation, uint32_t currentBinding,
                                     uint32_t target, bool discard, bool targetCompatible = true) {
  if (!quarantineReason(record, state, generation, currentBinding) ||
      (!discard && (!target || target != currentBinding || !targetCompatible))) return Resolution::Ineligible;
  if (discard) state.retired = Retired::Discarded;
  else {
    state.attachment = target;
    state.profileMismatch = false;
  }
  return box.updateState(record.sequence, state) ? Resolution::Applied : Resolution::StorageError;
}

inline uint32_t retrySeconds(uint32_t previous) {
  return !previous ? 2 : previous >= 150 ? 300 : previous * 2;
}

class Backoff {
 public:
  void retry(uint64_t now, uint32_t minimum = 0) {
    delay_ = retrySeconds(delay_);
    until_ = now + (delay_ < minimum ? minimum : delay_);
  }
  void reset() { until_ = 0; delay_ = 0; }
  bool ready(uint64_t now) const { return now >= until_; }

 private:
  uint64_t until_ = 0;
  uint32_t delay_ = 0;
};

// Decides when the next HTTPS exchange may start. A refusal for low memory
// happens before any network contact and says nothing about the server or the
// path, so it waits a constant time and leaves the network backoff alone.
class ExchangePacing {
 public:
  static constexpr uint32_t kHeapWait = 10;
  void refused(uint64_t now) { heapUntil_ = now + kHeapWait; }
  void failed(uint64_t now) { network_.retry(now); }
  void opened() { network_.reset(); }
  void reset() { *this = {}; }
  bool ready(uint64_t now) const { return now >= heapUntil_ && network_.ready(now); }

 private:
  Backoff network_;
  uint64_t heapUntil_ = 0;
};

// Uploads start after the first sync, and a sync wants a block for a full 16 KB
// record. The answer for a small site is much shorter. When that block alone is
// missing for a long time, one sync per minute runs with the limit of an upload.
// Free heap, layout and turn are checked as usual by the caller.
class SyncRescue {
 public:
  static constexpr uint32_t kAfter = 600, kEvery = 60;
  // A sync did not start, and only the block was too small.
  void blocked(uint64_t now) { if (!waiting_) { waiting_ = true; since_ = now; } }
  // The usual limit was met, or a sync completed.
  void cleared() { *this = {}; }
  bool due(uint64_t now) const { return waiting_ && now >= since_ + kAfter && now >= next_; }
  void started(uint64_t now) { next_ = now + kEvery; }

 private:
  bool waiting_ = false;
  uint64_t since_ = 0, next_ = 0;
};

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

enum class BindIntent { AlreadySatisfied, Send, NodeOccupied };
inline BindIntent bindIntent(bool unbind, bool bound, bool sameCard) {
  if (unbind ? !sameCard : sameCard) return BindIntent::AlreadySatisfied;
  return unbind || !bound ? BindIntent::Send : BindIntent::NodeOccupied;
}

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
