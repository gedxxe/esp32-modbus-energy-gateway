// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "adaptive/outbox.h"
#include <bitset>

namespace gw::adaptive::website {

constexpr char kVersion[] = "LoraExperimental v0.3.4";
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

// What a Retry answer says something about. No answer, a login or load problem
// and a server error concern the path; any other refusal concerns this record.
enum class RetryScope { Path, Record };
inline RetryScope retryScope(int status) {
  return status >= 400 && status < 500 && status != 401 && status != 408 && status != 429
      ? RetryScope::Record : RetryScope::Path;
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

// Order in which waiting records get their turn: nodes whose latest answer was
// an acceptance first; their round starts behind the last record that was not
// accepted. Of the other nodes, the one whose last such attempt is the longest
// ago comes first, and each goes on behind its own last record that was not
// accepted. So a node with one bad record soon sends a good one, whatever the
// other nodes do. A node with failed attempts must not go before the refusing
// ones: a record that always fails would keep their good records back for ever.
// A plain value, so one scan of the outbox sorts by one state.
//
// 16 bits of `tried` give every waiting record its own place: the numbers of
// all unsent records lie within the slots of the ring. That includes a moved
// record, because Outbox::append() numbers it and refuses when the range from
// the release cursor to the new number would exceed the ring. An old `tried`
// outside this range only changes where the round of its node starts.
struct Round {
  uint32_t start = 0;
  uint16_t tried[kLastNode + 1]{};   // low 16 bits of the last record of each node that was not accepted
  uint8_t place[kLastNode + 1]{};    // order of these attempts: the latest has the highest place
  std::bitset<kLastNode + 1> failed, refusing;
  uint64_t turn(const StoredRecord &r) const {
    if (!nodeId(r.client) || (!refusing[r.client] && !failed[r.client])) return uint32_t(r.sequence - start - 1);
    return uint64_t(1) << 40 | uint64_t(place[r.client]) << 32 | uint16_t(r.sequence - tried[r.client] - 1);
  }
  void attempted(const StoredRecord &r) {
    start = r.sequence;
    if (!nodeId(r.client)) return;
    tried[r.client] = uint16_t(r.sequence);
    const uint8_t left = place[r.client];
    for (auto &p : place) p -= p > left;
    place[r.client] = kLastNode;
  }
};
static_assert(kOutboxSlots <= UINT16_MAX && kLastNode <= UINT8_MAX, "places in the round must stay unique");

inline uint32_t retrySeconds(uint32_t previous) {
  return !previous ? 2 : previous >= 150 ? 300 : previous * 2;
}

class Backoff {
 public:
  // A longer `Retry-After` is cut to this, so one bad answer of a server or
  // proxy cannot stop the uplink for longer than the longest sync interval.
  static constexpr uint32_t kLongestWait = 3600;
  void retry(uint64_t now, uint32_t minimum = 0) {
    delay_ = retrySeconds(delay_);
    if (minimum > kLongestWait) minimum = kLongestWait;
    until_ = now + (delay_ < minimum ? minimum : delay_);
  }
  void reset() { until_ = 0; delay_ = 0; }
  bool ready(uint64_t now) const { return now >= until_; }

 private:
  uint64_t until_ = 0;
  uint32_t delay_ = 0;
};

// Holds and failure counts of single records only arise inside the forwarding
// window, so a small table replaces one deadline per outbox slot (8 KiB of
// DRAM that TLS needs). When full, the hold expiring first is dropped; that
// record is only retried early and is held again by the next answer.
class ForwardingHolds {
 public:
  static constexpr size_t kRecordHolds = 4 * kWindow;
  static constexpr uint8_t kStrikes = 3;  // failed attempts for one record before others go first
  static constexpr uint32_t kFirstHold = 60, kLongestHold = 900;
  void holdNode(uint16_t node) { if (nodeId(node)) nodes_[node] = true; }
  void retryNode(uint16_t node) { if (nodeId(node)) nodes_[node] = false; }
  void synced() { memset(nodes_, 0, sizeof(nodes_)); }
  bool nodeHeld(uint16_t node) const { return nodeId(node) && nodes_[node]; }
  uint32_t until(uint32_t seq) const {
    for (const auto &h : records_) if (seq && h.sequence == seq) return h.deadline;
    return 0;
  }
  // The record was refused for a reason the contract does not name. It is kept
  // and tried again after a delay that doubles with every refusal.
  void deferRecord(uint32_t seq, uint16_t client, uint64_t now, uint32_t minimum = 0) {
    if (!seq) return;
    Hold &h = entry(seq);
    h.client = client;
    if (minimum > Backoff::kLongestWait) minimum = Backoff::kLongestWait;
    const uint32_t delay = h.refusals >= 4 ? kLongestHold : kFirstHold << h.refusals;
    if (h.refusals < 4) ++h.refusals;
    h.strikes = 0;
    setDeadline(h, now + (delay < minimum ? minimum : delay));
  }
  void strike(uint32_t seq, uint16_t client) {
    if (!seq) return;
    Hold &h = entry(seq);
    h.client = client;
    if (h.strikes < UINT8_MAX) ++h.strikes;
  }
  // The server accepted `accepted`, so it works: records it keeps failing on
  // are the problem and wait.
  void accepted(const StoredRecord &r, uint64_t now) {
    if (nodeId(r.client)) {
      if (round_.refusing[r.client]) pause_.reset();
      round_.failed[r.client] = round_.refusing[r.client] = false;
      retired_[r.client] = 0;
    }
    for (auto &h : records_)
      if (h.sequence && h.sequence != r.sequence && h.strikes >= kStrikes) deferRecord(h.sequence, h.client, now);
  }
  // An answer that was not an acceptance. The next attempt starts behind this
  // record, and its node comes after the others until one of its records is
  // accepted. Any number of refusing nodes thus leaves the others their turn.
  // An error of the path or the server says nothing about the node. It must not
  // put a healthy node into the pause of the refusing ones.
  void notAccepted(const StoredRecord &r, bool recordRefused) {
    round_.attempted(r);
    if (nodeId(r.client)) (recordRefused ? round_.refusing : round_.failed)[r.client] = true;
  }
  // Five different records in a row were refused: the records of refusing nodes
  // wait together. Other nodes and live readings go on.
  // `Retry-After` concerns the refused record only, so it does not count here.
  void pauseRefusing(uint64_t now) { pause_.retry(now); }
  void endPause() { pause_.reset(); }  // new credentials or a new certificate
  const Round &round() const { return round_; }
  // The website can refuse one node wrongly while it accepts others. After this
  // many records of a node were given up in a row, its next ones are kept until
  // the website accepts one of them. The counts are in RAM, so nothing is given
  // up in the first hour after a start (`uptime` in seconds). Otherwise each
  // start of a restart loop would give up five more.
  static constexpr uint8_t kRetiredInRow = 5;
  static constexpr uint32_t kSettled = 3600;
  bool mayRetire(uint16_t node, uint64_t uptime) {
    if (uptime < kSettled) return false;
    if (!nodeId(node)) return true;
    if (retired_[node] >= kRetiredInRow) return false;
    ++retired_[node];
    return true;
  }
  // Order in which to try the window.
  void order(const StoredRecord *records, uint8_t count, uint8_t (&out)[kWindow]) const {
    for (uint8_t i = 0; i < count; ++i) {
      uint8_t at = i;
      for (; at && round_.turn(records[i]) < round_.turn(records[out[at - 1]]); --at) out[at] = out[at - 1];
      out[at] = i;
    }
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
  // The record will not leave soon, so the outbox may move it to make room.
  // That includes every record of a node whose last one was not accepted. An
  // error of the server gives a record no hold until another one is accepted,
  // and with a full ring no other record comes in.
  bool waits(const StoredRecord &r, uint64_t now) const {
    return !ready(r, now) || (nodeId(r.client) && (round_.refusing[r.client] || round_.failed[r.client]));
  }
  bool ready(const StoredRecord &r, uint64_t now) const {
    return !nodeHeld(r.client) && now >= until(r.sequence) &&
        (!nodeId(r.client) || !round_.refusing[r.client] || pause_.ready(now));
  }
 private:
  struct Hold { uint32_t sequence = 0, deadline = 0; uint16_t client = 0; uint8_t strikes = 0, refusals = 0; };
  static void setDeadline(Hold &h, uint64_t deadline) {
    h.deadline = deadline > UINT32_MAX ? UINT32_MAX : uint32_t(deadline);
  }
  Hold &entry(uint32_t seq) {
    Hold *slot = nullptr;
    for (auto &h : records_) if (h.sequence == seq) return h;
    for (auto &h : records_) if (!h.sequence) { slot = &h; break; }
    if (!slot) {
      slot = &records_[0];
      for (auto &h : records_) if (h.deadline < slot->deadline) slot = &h;
    }
    *slot = {};
    slot->sequence = seq;
    return *slot;
  }
  bool nodes_[kLastNode + 1]{};
  Hold records_[kRecordHolds]{};
  Round round_;
  Backoff pause_;
  uint8_t retired_[kLastNode + 1]{};
};

// The next records to send, in the order of the round. No node fills the window
// while a record of another node is waiting further back.
struct ForwardingWindow {
  StoredRecord rows[kWindow + 1];  // one more while a record is inserted
  uint8_t count = 0;
  Round round;

  void begin(const Round &current) { count = 0; round = current; }
  void offer(const StoredRecord &record) {
    uint8_t at = count;
    for (; at && round.turn(record) < round.turn(rows[at - 1]); --at) rows[at] = rows[at - 1];
    rows[at] = record;
    if (++count <= kWindow) return;
    uint8_t out = kWindow;  // the last record of a node that has several, else the last one
    for (uint8_t i = count; i-- && out == kWindow;)
      for (uint8_t j = 0; j < i; ++j) if (rows[j].client == rows[i].client) out = i;
    for (--count; out < count; ++out) rows[out] = rows[out + 1];
  }
};

// A server or proxy that refuses everything must not empty the outbox. After
// five different records in a row were refused and none was accepted, records
// are kept until the server accepts one.
class RefusalStreak {
 public:
  static constexpr uint8_t kLimit = 5;
  // true: this refusal may still be taken as final for the record.
  bool refused(uint32_t sequence) {
    if (count_ == kLimit) return false;
    for (uint8_t i = 0; i < count_; ++i) if (seen_[i] == sequence) return true;
    seen_[count_++] = sequence;
    return true;
  }
  void accepted() { count_ = 0; }
  bool open() const { return count_ == kLimit; }

 private:
  uint32_t seen_[kLimit]{};
  uint8_t count_ = 0;
};

// Applies one answer to the holds and says what happens to the record. `now` is
// the time since the start in seconds.
struct Verdict {
  Retired retire = Retired::None;
  bool wait = false;        // back off before the next upload of any record
  uint32_t minimum = 0;     // at least this long
};
inline Verdict judge(ForwardingHolds &holds, RefusalStreak &streak, const StoredRecord &record, Delivery action, int status,
                     uint32_t retryAfter, uint64_t now) {
  const uint32_t minimum = retryAfter == UINT32_MAX ? 0 : retryAfter;
  const bool recordRefused = action == Delivery::Reject || action == Delivery::HoldRecord ||
      (action == Delivery::Retry && retryScope(status) == RetryScope::Record);
  if (action != Delivery::Consume) holds.notAccepted(record, recordRefused);
  switch (action) {
    case Delivery::Consume:
      holds.accepted(record, now);
      streak.accepted();
      return {Retired::Accepted, false, 0};
    case Delivery::Reject: {
      const bool answers = streak.refused(record.sequence);  // not everything is refused
      if (answers && holds.mayRetire(record.client, now)) return {Retired::Rejected, false, 0};
      holds.deferRecord(record.sequence, record.client, now, minimum);
      if (!answers) holds.pauseRefusing(now);
      return {};
    }
    case Delivery::HoldNode: holds.holdNode(record.client); return {};
    case Delivery::HoldRecord:  // a Client clock that is ahead can affect all its records
    case Delivery::Retry: break;
  }
  if (recordRefused) {
    holds.deferRecord(record.sequence, record.client, now, minimum);
    if (!streak.refused(record.sequence)) holds.pauseRefusing(now);
    return {};
  }
  // One record can cause any of these: a server error, no answer, no receipt.
  if (status < 400 || status >= 500) holds.strike(record.sequence, record.client);
  return {Retired::None, true, minimum};
}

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

// Writes the known result of a record into its state row. A damaged row is
// treated like an empty one: the scan leaves this record to its completion, so
// nothing else would repair it. After a failed file access the caller retries.
// `persist` runs before the row is written.
template <class Persist>
bool writeResult(Outbox &box, uint32_t sequence, Retired kind, bool profileMismatch, Persist persist) {
  SlotState state;
  if (box.inspectState(sequence, state) == SlotRead::IoError || !persist()) return false;
  if (profileMismatch) state.profileMismatch = true;
  else state.retired = kind;
  return box.updateState(sequence, state);
}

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

// The mark of a meter profile that did not fit is a stored result for an
// earlier card. After a change of the cards it is worked out again. It is
// removed only when device, network and profile of the current card all fit.
// `fits` tries to build the event for that card.
template <class Fits>
Resolution recheckProfile(Outbox &box, const StoredRecord &record, SlotState &state, uint32_t generation,
                          uint32_t currentBinding, Fits fits) {
  if (state.retired != Retired::None || !state.profileMismatch || !currentBinding ||
      quarantined(record, state.attachment, generation, currentBinding) || !fits()) return Resolution::Ineligible;
  SlotState cleared = state;
  cleared.profileMismatch = false;
  if (!box.updateState(record.sequence, cleared)) return Resolution::StorageError;
  state = cleared;
  return Resolution::Applied;
}

// Spreads this check over the scans of the outbox: one Client in each scan, so
// one card is read and few rows are written. A read or write that failed starts
// another round, at the normal pace of the scans.
class ProfileRecheck {
 public:
  static constexpr uint8_t kReleases = 32;  // state rows written in one scan
  struct Pass {
    uint16_t next = 0;
    uint8_t released = 0;
    bool failed = false;
  };
  // Asked for each marked record. True: check it in this scan.
  bool checks(uint16_t node, Pass &pass) const {
    if (done_) return false;
    if (node > node_ && (!pass.next || node < pass.next)) pass.next = node;
    return node == node_ && pass.released < kReleases;
  }
  // After the scan. True: the next one follows at once.
  bool finish(const Pass &pass) {
    if (done_) return false;
    failed_ |= pass.failed;
    if (pass.released < kReleases) {
      node_ = uint8_t(pass.next);
      if (!node_) {
        done_ = !failed_;
        failed_ = false;
        return false;
      }
    }
    return !pass.failed;
  }

 private:
  uint8_t node_ = 0;  // 0: this scan only looks for the first Client
  bool failed_ = false, done_ = false;
};
static_assert(kLastNode <= UINT8_MAX, "ProfileRecheck keeps the node in one byte");

// Why records wait on the Gateway, for the operator. Filled by each scan.
struct Backlog {
  uint32_t unsent = 0;                 // records that still have to be sent
  uint32_t used = 0, capacity = 0;     // slots in use, including finished ones behind the first unsent
  uint32_t quarantined = 0, unbound = 0, nodeHeld = 0, delayed = 0;
  uint32_t oldestCaptured = 0;         // capture time of the oldest unsent record, UTC seconds
  uint16_t oldestNode = 0;

  uint32_t ready() const { return unsent - quarantined - unbound - nodeHeld - delayed; }
  void waiting(uint16_t node, uint32_t captured) {
    if (!oldestCaptured || captured < oldestCaptured) { oldestCaptured = captured; oldestNode = node; }
  }
  // 0 while the clock is not set.
  uint32_t oldestAge(uint32_t utc) const { return oldestCaptured && utc > oldestCaptured ? utc - oldestCaptured : 0; }
  // Early enough to act: a node is refused at half of the ring.
  bool filling() const { return capacity && (unsent >= capacity / 4 || used >= capacity - capacity / 8); }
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

// Whether a Client has a website card. "Not known" is not "no": an index that
// was not loaded yet, or a row that could not be read, says nothing.
enum class Bound : uint8_t { No, Yes, Unknown };
inline Bound boundState(bool website, bool indexLoaded, bool row, bool rowReadable) {
  if (!website) return Bound::No;  // no credential, so no card can exist
  if (!indexLoaded || (row && !rowReadable)) return Bound::Unknown;
  return row ? Bound::Yes : Bound::No;
}

enum class BindIntent { AlreadySatisfied, Send, NodeOccupied, Unknown };
// Unknown: keep the stored request and look again later.
inline BindIntent bindIntent(bool unbind, Bound bound, bool sameCard) {
  if (bound == Bound::Unknown) return BindIntent::Unknown;
  if (unbind ? !sameCard : sameCard) return BindIntent::AlreadySatisfied;
  return unbind || bound == Bound::No ? BindIntent::Send : BindIntent::NodeOccupied;
}

// What the removal of a Client does with its website card.
enum class Removal { Refuse, DropRequest, UnbindCard, UnbindRequested };
inline Removal removal(Bound bound, bool requestPending) {
  if (bound == Bound::Unknown) return Removal::Refuse;
  if (bound == Bound::Yes) return Removal::UnbindCard;
  // A bind can already be in flight, so its card is unbound too.
  return requestPending ? Removal::UnbindRequested : Removal::DropRequest;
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
