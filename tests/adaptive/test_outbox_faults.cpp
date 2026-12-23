// SPDX-License-Identifier: GPL-3.0-only
// Long random fault run for the outbox and the website upload. Real code: the
// outbox, the sink ACK policy, the forwarding rules of website_contract.h and
// the identity rule. The loops of storageTick(), forwardDurable(), task() and
// tagAdmission() need Arduino and FreeRTOS, so `Gateway` repeats their order of
// steps. Keep it in step with website.cpp.
//
//   test_outbox_faults                          fixed seeds, for CI
//   test_outbox_faults FIRST COUNT [SLOTS DAYS] other seeds
//
// Checked for every record that the Gateway acknowledged to a node: the website
// has it, or it is in the outbox, or a named rule took it out. See check() and
// finish() for the rest. A failure prints the seed and the last events.
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>
#include "adaptive/node_identity.h"
#include "adaptive/outbox.h"
#include "adaptive/station_sink.h"
#include "adaptive/website_contract.h"

using namespace gw::adaptive;
using namespace gw::adaptive::website;
namespace app = fort::lora_app;

namespace {
constexpr uint32_t kGeneration = 0xA1B2C3D4, kFirstDay = 20430, kHour = 3600;

// Own generator: the distributions of the standard library differ by platform.
struct Random {
  uint64_t state;
  uint32_t next() {
    uint64_t z = state += 0x9E3779B97F4A7C15ull;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return uint32_t((z ^ (z >> 31)) >> 32);
  }
  uint32_t range(uint32_t low, uint32_t high) { return low + next() % (high - low + 1); }
  bool permille(uint32_t n) { return next() % 1000 < n; }
};

struct Failure { std::string text; };
struct PowerCut {};

// ------------------------------------------------------------------- flash
// A write is durable when it returns true. A failed one leaves nothing, or
// bytes that only the open file shows and that a power cut removes. Sequence
// files, NVS values and the binding cache change completely or not at all.
struct Flash final : OutboxFile {
  explicit Flash(Random &random) : random(random) {}
  struct Table {
    std::vector<uint8_t> bytes;
    std::map<size_t, std::vector<uint8_t>> undo;
  } ring, rows;
  struct Number { uint32_t value = 0; bool exists = false; } cursor, last;
  std::map<std::string, std::vector<uint8_t>> values;  // NVS and the binding cache
  bool exists = false;
  Random &random;
  uint32_t failing = 0;  // per mille
  uint32_t cutIn = 0;    // the power goes at this write
  uint64_t writes = 0, failed = 0;

  template <class Apply> bool atomic(Apply apply) {
    ++writes;
    if (cutIn && !--cutIn) {
      if (random.permille(500)) apply();
      throw PowerCut{};
    }
    if (!random.permille(failing)) { apply(); return true; }
    ++failed;
    if (random.permille(200)) apply();  // done, but reported as failed
    return false;
  }
  static void put(Table &t, size_t at, const uint8_t *bytes, size_t n) {
    if (t.bytes.size() < at + n) t.bytes.resize(at + n);
    memcpy(t.bytes.data() + at, bytes, n);
  }
  bool change(Table &t, size_t at, const uint8_t *bytes, size_t n) {
    ++writes;
    if (cutIn && !--cutIn) {
      if (random.permille(500)) { put(t, at, bytes, n); t.undo.clear(); }
      throw PowerCut{};
    }
    if (!random.permille(failing)) { put(t, at, bytes, n); t.undo.clear(); return true; }
    ++failed;
    const uint32_t kind = random.next() % 3;
    if (!kind) return false;
    if (t.bytes.size() < at + n) t.bytes.resize(at + n);
    if (!t.undo.count(at)) t.undo[at].assign(t.bytes.begin() + long(at), t.bytes.begin() + long(at + n));
    put(t, at, bytes, kind == 1 && &t == &ring ? n / 2 : n);
    return false;
  }
  void powerOff() {
    for (Table *t : {&ring, &rows}) {
      for (const auto &u : t->undo) put(*t, u.first, u.second.data(), u.second.size());
      t->undo.clear();
    }
    cutIn = 0;
  }
  bool store(const std::string &key, const std::vector<uint8_t> &value) {
    return atomic([&] { values[key] = value; });
  }

  FileStatus open(size_t &size) override { size = ring.bytes.size(); return exists ? FileStatus::Present : FileStatus::Missing; }
  bool create(size_t bytes) override { ring.bytes.assign(bytes, 0); return exists = true; }
  bool read(size_t at, uint8_t *b, size_t n) override {
    if (at + n > ring.bytes.size()) return false;
    memcpy(b, ring.bytes.data() + at, n);
    return true;
  }
  bool write(size_t at, const uint8_t *b, size_t n) override { return change(ring, at, b, n); }
  bool readState(size_t i, uint8_t *b, size_t n) override {
    if ((i + 1) * n > rows.bytes.size()) memset(b, 0, n);
    else memcpy(b, rows.bytes.data() + i * n, n);
    return true;
  }
  bool writeState(size_t i, const uint8_t *b, size_t n) override { return change(rows, i * n, b, n); }
  static FileStatus get(const Number &n, uint32_t &v) { v = n.value; return n.exists ? FileStatus::Present : FileStatus::Missing; }
  FileStatus readCursor(uint32_t &v) override { return get(cursor, v); }
  FileStatus readLast(uint32_t &v) override { return get(last, v); }
  bool writeCursor(uint32_t v) override { return atomic([&] { cursor = {v, true}; }); }
  bool writeLast(uint32_t v) override { return atomic([&] { last = {v, true}; }); }
};

// ----------------------------------------------------------------- records
struct Id {
  uint16_t node = 0;
  uint32_t number = 0;
  bool operator<(const Id &o) const { return node != o.node ? node < o.node : number < o.number; }
};
inline bool gasNode(uint16_t node) { return node % 2; }
app::Record content(uint16_t node, uint32_t number, bool wrongKind) {
  app::Record r;
  if (gasNode(node) != wrongKind) {
    r.kind = app::GAS_HOURLY; r.profile = app::GAS_PROFILE;
    r.key = kFirstDay + number / 24; r.index = uint8_t(number % 24);
    r.started = r.captured = fort::flow_meter::hourAt(r.key, r.index) + 1;
    r.gas.total = number; r.gas.temperature = 28; r.gas.pressure = 101; r.gas.actual = 12; r.gas.standard = 11;
  } else {
    r.kind = app::POWER_CHECKPOINT;
    r.key = kFirstDay + number / 24; r.index = uint8_t(number % 24 % fort::CAPTURE_COUNT);
    r.key += number % 24 / fort::CAPTURE_COUNT * 1000;  // ten points a day only
    r.started = r.captured = fort::captureTarget(r.key, r.index) + 1;
    r.energy = 500 + number;
  }
  return r;
}
uint32_t numberOf(const app::Record &r) { return uint32_t(r.kind == app::GAS_HOURLY ? r.gas.total : r.energy - 500); }

std::string deviceName(uint16_t node) { return "station-" + std::to_string(node); }
uint32_t tagOf(uint16_t node) { return app::deviceFingerprint(deviceName(node).c_str()); }
fort::iot::Binding bindingOf(uint16_t node) {
  fort::iot::Binding b{};
  snprintf(b.device, sizeof(b.device), "%s", deviceName(node).c_str());
  snprintf(b.meter, sizeof(b.meter), "meter-%u", unsigned(node));
  snprintf(b.profile, sizeof(b.profile), "%s", gasNode(node) ? fort::flow_meter::PROFILE_KEY : fort::profiles::get(0).key);
  return b;
}

struct Answer {
  int status = 201;
  const char *code = "";
  bool stores = false;     // the website keeps the record, whatever the Gateway hears
  bool connected = true;   // false: no TLS session
  uint32_t retryAfter = UINT32_MAX;
  uint32_t seconds = 1;
  bool portal = false;     // 200 without a receipt
};

struct World;
World *world = nullptr;  // the sink hooks have no context

// ----------------------------------------------------------------- gateway
struct Gateway {
  Outbox box;
  bool again = false;
  uint64_t bootAt = 0, retryAt = 60;
  StationSink sink;
  std::vector<gw::adaptive::ClientState> table;
  std::deque<PendingWrite> queue;
  ReportedIdentity reports[kLastNode + 1], saved[kLastNode + 1];
  uint16_t identityNext = 2;

  uint32_t tags[kLastNode + 1]{};
  bool cachePending = false, cacheFailed = false, online = false, connected = false;
  std::vector<uint16_t> nextCards;
  ForwardingHolds holds;
  RefusalStreak refusals;
  Backoff durableRetry, syncRetry;
  ExchangePacing pacing;
  uint64_t nextSync = 0;
  StoredRecord window[kWindow];
  uint8_t windowCount = 0;
  bool windowDirty = true;
  struct Completion { uint32_t sequence = 0; uint16_t node = 0; Retired kind = Retired::None; bool profileMismatch = false; } completion;
  uint32_t inFlight = 0;
  uint8_t givenUp[kLastNode + 1]{}, givenUpAll = 0;  // in a row, since the start
  uint64_t nextWriteTry = 0, nextScan = 0;
  uint32_t examinedLast = 0;
  uint64_t liveAt[kLastNode + 1]{}, liveSent[kLastNode + 1]{};
  uint16_t nextLive = 2;
  bool liveTurn = false;

  enum class Exchange { None, Sync, Durable, Live } exchange = Exchange::None;
  uint64_t exchangeEnd = 0;
  StoredRecord record;
  fort::iot::Event event;
  Answer answer;
  uint16_t liveNode = 0;

  void boot(uint64_t at);
  void open();
  bool saveIdentity(uint16_t node, uint32_t fingerprint);
  bool tagAdmission(StoredRecord &r, bool reportsIdentity);
  void storageJob();
  void storageTick(uint64_t now);
  void websiteStep(uint64_t now);
  bool startDurable(uint64_t now);
  bool startLive(uint64_t now);
  void finishExchange(uint64_t now);
  void start(Exchange kind, const Answer &a, uint64_t now) { exchange = kind; answer = a; exchangeEnd = now + a.seconds; }
  bool busy(uint64_t now, bool reachable) const {
    if (exchange != Exchange::None || !queue.empty() || windowDirty || cachePending || (completion.sequence && now >= nextWriteTry)) return true;
    if (!reachable || !online || completion.sequence || !durableRetry.ready(now) || !pacing.ready(now)) return false;
    for (uint8_t i = 0; i < windowCount; ++i) if (holds.ready(window[i], now)) return true;
    return false;
  }
};

// ------------------------------------------------------------------- world
struct Node {
  std::map<uint32_t, bool> kinds;     // record number -> has the wrong kind
  uint32_t created = 0, next = 0;     // next: the record that the node offers
  uint32_t copies = 0;                // records stored with and without identity
  bool reportsIdentity = false;
  bool card = true, lateCard = false;
  bool badOpen = false;               // one record that the website does not take
  bool wrongKind = false;             // one record that does not fit the card
  uint64_t offeredFrom = 0;           // good seconds at the first offer of `next`
  bool offered = false;
  uint64_t good = 0;                  // seconds in which nothing outside the Gateway was in the way
  Answer fault; uint64_t faultUntil = 0;
};

struct World {
  Random random;
  uint64_t seed;
  size_t slots;
  uint64_t end;
  Flash flash;
  std::unique_ptr<Gateway> gateway;
  std::map<uint16_t, Node> nodes;
  uint64_t now = 0;
  std::deque<std::string> events;

  // website
  std::map<Id, uint32_t> stored;                // content CRC
  std::map<Id, std::string> eventIds;
  std::set<std::string> usedEventIds;
  std::map<Id, Answer> bad;
  std::set<Id> everBad;
  Answer mode; bool modeOn = false; bool modeSync = false; uint64_t modeUntil = 0;
  uint32_t noise = 0;
  // surroundings
  uint64_t wifiUntil = 0, clockUntil = 0, flashUntil = 0, nextEvent = 0;
  uint32_t loopRestarts = 0; uint64_t nextLoopRestart = 0;
  bool calm = false;

  std::map<Id, uint64_t> acknowledged;
  std::set<Id> refusedForGood, mismatched;
  std::map<Id, uint64_t> admittedAt;            // in good seconds of the node
  std::map<Id, size_t> storedBefore;            // records the website had by then
  uint64_t admissions = 0, moves = 0, restarts = 0, repeats = 0, copies = 0, lostAnswers = 0, bindingWrites = 0, requests = 0;
  uint64_t longestDelivery = 0, longestAdmission = 0, fullAnswers = 0;
  size_t mostUsed = 0;

  World(uint64_t seed, size_t slots, uint64_t days)
      : random{seed * 0x1234567ull}, seed(seed), slots(slots), end(days * 24 * kHour), flash(random) {}

  void log(const char *format, ...) {
    char text[160];
    int n = snprintf(text, sizeof(text), "%3lud %02lu:%02lu:%02lu ", (unsigned long)(now / 86400), (unsigned long)(now / kHour % 24),
                     (unsigned long)(now / 60 % 60), (unsigned long)(now % 60));
    va_list args;
    va_start(args, format);
    vsnprintf(text + n, sizeof(text) - size_t(n), format, args);
    va_end(args);
    events.push_back(text);
    if (events.size() > 30) events.pop_front();
  }
  void require(bool ok, const char *format, ...) {
    if (ok) return;
    char text[200];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    throw Failure{text};
  }

  bool reachable() const { return now >= wifiUntil && now >= clockUntil; }
  Answer respond(uint16_t node, const Id *id, uint32_t crc);
  Answer pathFault();
  void restart(const char *why);
  void surroundings();
  void clients();
  void step();
  void check(const char *when);
  void run();
  void finish();
  void limits();
};

// ---------------------------------------------------------- gateway: storage
bool lookupHook(uint64_t key, uint32_t crc, uint32_t, uint32_t tag, bool reported, Lookup &out) {
  Gateway &g = *world->gateway;
  if (!g.box.online()) { out = Lookup::OFFLINE; return true; }
  const uint16_t node = uint16_t(key >> 48);
  if (!reported) {  // knownFingerprint()
    const auto &source = g.reports[node].seen.load() ? g.reports[node] : g.saved[node];
    if (!source.seen.load()) { out = Lookup::NONE; return true; }
    tag = source.fingerprint.load();
  }
  out = g.box.lookup(key, crc, tag);
  return true;
}
bool enqueueHook(void *, const PendingWrite &w) {
  if (world->gateway->queue.size() >= 8) return false;
  world->gateway->queue.push_back(w);
  return true;
}
void fingerprintHook(uint16_t node, uint32_t generation, uint32_t fingerprint) {
  world->gateway->reports[node].publish({generation, fingerprint, true});
}

void Gateway::open() {
  const char *error = box.begin(world->flash, world->slots);
  again = error && Outbox::retryable(error);
  world->require(!error || again, "outbox does not open: %s", error ? error : "");
}
void Gateway::boot(uint64_t at) {
  bootAt = at;
  open();
  for (const auto &v : world->flash.values) {
    if (v.first == "cards") {
      for (size_t i = 0; i + 1 < v.second.size(); i += 2) tags[get16(&v.second[i])] = tagOf(get16(&v.second[i]));
    }
  }
  table.assign(16, gw::adaptive::ClientState{});
  StationSink::Hooks hooks;
  hooks.enqueue = enqueueHook; hooks.fingerprint = fingerprintHook; hooks.identityLookup = lookupHook;
  sink.configure(1, 16, kGeneration, hooks, table.data());
}
bool Gateway::saveIdentity(uint16_t node, uint32_t fingerprint) {
  auto &entry = saved[node];
  const std::string key = "f" + std::to_string(node);
  if (!entry.seen.load()) {  // loadIdentity()
    const auto it = world->flash.values.find(key);
    entry.publish(it == world->flash.values.end() ? IdentityState{0, 0, true} :
                  IdentityState{get32(&it->second[0]), get32(&it->second[4]), true});
  }
  if (entry.holds(kGeneration, fingerprint)) return true;
  if (!(entry.generation.load() == kGeneration && entry.fingerprint.load())) {
    uint32_t attached = 0;
    if (!box.attachUntagged(node, kGeneration, fingerprint, attached)) return false;
  }
  if (!rememberIdentity(entry, kGeneration, fingerprint, [&](const uint8_t *value, size_t size) {
    return world->flash.store(key, std::vector<uint8_t>(value, value + size));
  })) return false;
  holds.retryNode(node);
  windowDirty = true;
  return true;
}
bool Gateway::tagAdmission(StoredRecord &r, bool reportsIdentity) {
  const auto &latest = reports[r.client];
  if (latest.seen.load()) {
    const uint32_t current = latest.fingerprint.load();
    if (!saveIdentity(r.client, current)) return false;
    if (!reportsIdentity) r.identityTag = current;
    return true;
  }
  if (reportsIdentity) return saveIdentity(r.client, r.identityTag);
  const auto it = world->flash.values.find("f" + std::to_string(r.client));
  if (!saved[r.client].seen.load())
    saved[r.client].publish(it == world->flash.values.end() ? IdentityState{0, 0, true} :
                            IdentityState{get32(&it->second[0]), get32(&it->second[4]), true});
  r.identityTag = saved[r.client].fingerprint.load();
  return true;
}
Id idOf(const StoredRecord &r) {
  app::Record a;
  world->require(app::decode(r.bytes, r.length, a), "undecodable record %lu", (unsigned long)r.sequence);
  return {r.client, numberOf(a)};
}
void Gateway::storageJob() {
  if (queue.empty()) return;
  PendingWrite w = queue.front();
  queue.pop_front();
  const bool tagged = tagAdmission(w.record, w.reportsIdentity);
  // Known: the ACK was lost and the node reports its first identity before it
  // offers the record again. The outbox then keeps a second copy.
  app::Record content;
  const bool untagged = tagged && w.record.identityTag && app::decode(w.record.bytes, w.record.length, content) &&
      box.lookup(recordKey(w.record.client, w.record.generation, content), crc32(w.record.bytes, w.record.length)) == Lookup::SAME;
  const Admit result = tagged ? box.admit(w.record) : Admit::IO_ERROR;
  if (result == Admit::STORED) {
    ++world->admissions;
    if (untagged) {
      ++world->copies;
      world->require(++world->nodes[w.record.client].copies == 1, "node %u has a second record stored twice", unsigned(w.record.client));
    }
    const Id id = idOf(w.record);
    if (!world->admittedAt.count(id)) {
      world->admittedAt[id] = world->nodes[id.node].good;
      world->storedBefore[id] = world->stored.size();
    }
  }
  if (result == Admit::FULL) ++world->fullAnswers;
  sink.completed(w.key, result);
}

void Gateway::storageTick(uint64_t now) {
  if (cachePending) {
    std::vector<uint8_t> value;
    for (uint16_t node : nextCards) { value.push_back(uint8_t(node)); value.push_back(uint8_t(node >> 8)); }
    auto &values = world->flash.values;
    const bool changed = !values.count("cards") || values["cards"] != value;
    const bool ok = !changed || world->flash.store("cards", value);
    if (changed) ++world->bindingWrites;
    cachePending = false;
    if (ok) {
      memset(tags, 0, sizeof(tags));
      for (uint16_t node : nextCards) tags[node] = tagOf(node);
      holds.synced();
      windowDirty = true;
      online = true;
    } else cacheFailed = true;
  }
  for (uint16_t n = 2; n <= kLastNode; ++n) {
    const uint16_t node = identityNext;
    identityNext = node == kLastNode ? 2 : uint16_t(node + 1);
    if (!reports[node].seen.load() || saved[node].holds(kGeneration, reports[node].fingerprint.load())) continue;
    saveIdentity(node, reports[node].fingerprint.load());
    break;
  }
  if (!box.online()) return;
  Completion finished = completion;
  if (finished.sequence && finished.sequence <= box.consumed()) {
    completion = {};
    finished = {};
    windowDirty = true;
  }
  if (finished.sequence && now >= nextWriteTry) {
    const bool ok = writeResult(box, finished.sequence, finished.kind, finished.profileMismatch, [&] {
      return finished.kind != Retired::Rejected || world->flash.store("delivery", {1});
    });
    if (ok) {
      completion = {};
      windowCount = 0;
      windowDirty = true;
      nextWriteTry = 0;
    } else nextWriteTry = now + 5;
  }

  const bool refill = windowDirty;
  windowDirty = false;
  if (!refill && box.lastSequence() == examinedLast && now < nextScan) return;
  examinedLast = box.lastSequence();
  nextScan = now + 5;
  const uint32_t cursor = box.consumed();
  uint32_t release = cursor;
  static ForwardingWindow found;
  uint32_t stuck[kWindow];
  uint8_t stuckCount = 0;
  bool leading = true, damagedState = false;
  found.begin(holds.round());
  const uint32_t awaitingMarker = completion.sequence;
  for (uint64_t seq = uint64_t(cursor) + 1; seq <= examinedLast; ++seq) {
    if (seq == awaitingMarker) { leading = false; continue; }
    SlotState state;
    const SlotRead disposition = box.inspectState(uint32_t(seq), state);
    if (disposition != SlotRead::Valid) {
      if (disposition == SlotRead::Damaged && !damagedState) {
        damagedState = true;
        box.noteDamagedState(uint32_t(seq));
      }
      leading = false;
      continue;
    }
    if (state.retired == Retired::None) {
      StoredRecord r;
      const SlotRead result = box.inspect(uint32_t(seq), r);
      if (result != SlotRead::Valid) leading = false;
      if (result == SlotRead::Damaged) box.noteDamaged(uint32_t(seq), state, now);
      else if (result == SlotRead::Valid && nodeId(r.client)) {
        if (state.failedReads) {
          state.failedReads = 0;
          state.failedOnTwoBoots = false;
          if (!box.updateState(uint32_t(seq), state)) continue;
        }
        const char *reason = quarantineReason(r, state, kGeneration, tags[r.client]);
        const bool eligible = tags[r.client] && !holds.nodeHeld(r.client);
        if (leading) {
          leading = stuckCount < kWindow && (reason || !eligible || holds.waits(r, now));
          if (leading) stuck[stuckCount++] = uint32_t(seq);
        }
        if (!reason && eligible) {
          const uint32_t deadline = holds.until(uint32_t(seq));
          if (now < deadline) nextScan = std::min(nextScan, uint64_t(deadline));
          else {
            if (state.attachment) { r.identityTag = state.attachment; r.generation = kGeneration; }
            found.offer(r);
          }
        }
      }
    }
    release = Outbox::contiguousRelease(release, uint32_t(seq), state.retired);
  }
  const bool released = release > cursor && box.consume(release);
  if (stuckCount && box.crowdedByFinished() && !inFlight && !completion.sequence) {
    uint8_t moved = 0;
    for (; moved < stuckCount; ++moved) {
      uint32_t copy = 0;
      if (box.relocate(stuck[moved], &copy) != Admit::STORED) break;
      holds.moved(stuck[moved], copy);
    }
    world->moves += moved;
    if (moved) found.count = 0;
    windowDirty = moved > 0;
  }
  if (released) holds.releasedThrough(cursor, release);
  for (uint8_t i = 0; i < found.count; ++i) window[i] = found.rows[i];
  windowCount = found.count;
  world->mostUsed = std::max(world->mostUsed, size_t(box.lastSequence() - box.consumed()));
}

// ---------------------------------------------------------- gateway: website
bool Gateway::startDurable(uint64_t now) {
  if (!durableRetry.ready(now) || completion.sequence) return false;
  uint8_t order[kWindow], next = 0;
  holds.order(window, windowCount, order);
  const auto sendable = [&](const StoredRecord &r) {
    return holds.ready(r, now) && tags[r.client] && r.generation == kGeneration && r.identityTag && r.identityTag == tags[r.client];
  };
  while (next < windowCount && !sendable(window[order[next]])) ++next;
  if (next == windowCount) return false;
  record = window[order[next]];
  const Id id = idOf(record);
  static char body[2048];
  const size_t n = buildDurableEvent(record, bindingOf(record.client), event) ? ingestRequest(record.client, event, body, sizeof(body)) : 0;
  if (!n) {
    world->mismatched.insert(id);
    completion.sequence = record.sequence;
    completion.node = record.client;
    completion.profileMismatch = true;
    windowDirty = true;
    return true;
  }
  {
    fort::iot::Event want;
    world->require(app::toWebsiteEvent(content(id.node, id.number, world->nodes[id.node].kinds[id.number]), bindingOf(id.node), want) &&
                   want.size == event.size && !memcmp(want.json, event.json, want.size), "node %u record %lu is sent with another content",
                   unsigned(id.node), (unsigned long)id.number);
  }
  // The website recognises a repeat by the device and the event ID.
  const std::string name = deviceName(id.node) + "/" + event.id;
  const auto sent = world->eventIds.find(id);
  if (sent == world->eventIds.end()) {
    world->eventIds[id] = name;
    world->require(world->usedEventIds.insert(name).second, "two records have the event ID %s", name.c_str());
  } else world->require(sent->second == name, "record sent as %s and as %s", sent->second.c_str(), name.c_str());
  inFlight = record.sequence;
  start(Exchange::Durable, world->respond(record.client, &id, crc32(record.bytes, record.length)), now);
  return true;
}
bool Gateway::startLive(uint64_t now) {
  if (!durableRetry.ready(now)) return false;
  for (unsigned i = 0; i < 16; ++i) {
    const uint16_t node = nextLive;
    nextLive = nextLive == 17 ? 2 : uint16_t(nextLive + 1);
    if (!tags[node] || holds.nodeHeld(node) || liveAt[node] == liveSent[node]) continue;
    liveSent[node] = liveAt[node];
    liveNode = node;
    start(Exchange::Live, world->respond(node, nullptr, 0), now);
    return true;
  }
  return false;
}
void Gateway::finishExchange(uint64_t now) {
  const Exchange kind = exchange;
  exchange = Exchange::None;
  if (answer.connected) pacing.opened();
  else pacing.failed(now);
  if (kind == Exchange::Sync) {
    if (answer.status == 200) {
      nextCards.clear();
      for (const auto &n : world->nodes) if (n.second.card) nextCards.push_back(n.first);
      cachePending = true;
      nextSync = now + 60;
      syncRetry.reset();
    } else {
      online = false;
      syncRetry.retry(now);
    }
    return;
  }
  const char *receipt = !answer.portal && (answer.status == 200 || answer.status == 201) ? "event" : "";
  const Delivery action = delivery(answer.status, answer.code, receipt, "event");
  if (kind == Exchange::Live) {
    if (action == Delivery::Consume) durableRetry.reset();
    else if (action == Delivery::Retry && retryScope(answer.status) == RetryScope::Path)
      durableRetry.retry(now, answer.retryAfter == UINT32_MAX ? 0 : answer.retryAfter);
    else if (action == Delivery::HoldNode) { holds.holdNode(liveNode); windowDirty = true; }
    return;
  }
  inFlight = 0;
  if (action == Delivery::Consume) { givenUp[record.client] = 0; givenUpAll = 0; }
  const Verdict verdict = judge(holds, refusals, record, action, answer.status, answer.retryAfter, now);
  if (verdict.retire != Retired::None) {
    if (verdict.retire == Retired::Rejected) {
      const Id id = idOf(record);
      world->refusedForGood.insert(id);
      const std::string code = answer.code;
      world->require((answer.status == 400 && code == "INVALID_IOT_EVENT") || (answer.status == 409 && code == "EVENT_CONFLICT"),
                     "node %u record %lu given up after %d %s", unsigned(id.node), (unsigned long)id.number, answer.status, answer.code);
      world->require(now >= kHour, "node %u record %lu given up in the first hour", unsigned(id.node), (unsigned long)id.number);
      world->require(++givenUp[id.node] <= 5 && ++givenUpAll <= 5, "node %u record %lu: more than five given up in a row", unsigned(id.node), (unsigned long)id.number);
      world->log("node %u record %lu given up after %d %s", unsigned(id.node), (unsigned long)id.number, answer.status, answer.code);
    }
    completion.sequence = record.sequence;
    completion.node = record.client;
    completion.kind = verdict.retire;
    durableRetry.reset();
  } else {
    windowDirty = true;
    if (verdict.wait) durableRetry.retry(now, verdict.minimum);
  }
}
void Gateway::websiteStep(uint64_t now) {
  if (exchange != Exchange::None) {
    if (now >= exchangeEnd) finishExchange(now);
    return;
  }
  const bool up = now + bootAt >= world->wifiUntil;
  if (up && !connected) { nextSync = 0; syncRetry.reset(); pacing.reset(); }
  connected = up;
  if (!world->reachable() || cachePending || !pacing.ready(now)) return;
  if (cacheFailed) { cacheFailed = false; syncRetry.retry(now); }
  if ((!online || now >= nextSync) && syncRetry.ready(now)) {
    Answer a;
    a.status = 200;
    if (world->modeOn && world->modeSync) a = world->mode;
    else if (world->random.permille(world->noise)) a = world->pathFault();
    if (a.status == 201 || a.portal) a.status = 0;
    start(Exchange::Sync, a, now);
    return;
  }
  if (!online) return;
  if (liveTurn && startLive(now)) { liveTurn = false; return; }
  if (startDurable(now)) { liveTurn = true; return; }
  startLive(now);
}

// ----------------------------------------------------------- website answers
Answer make(int status, const char *code = "", uint32_t seconds = 1) {
  Answer a; a.status = status; a.code = code; a.seconds = seconds;
  return a;
}
Answer World::pathFault() {
  Answer a;
  switch (random.next() % 8) {
    case 7: a = make(200); a.portal = true; break;
    case 0: a = make(500); break;
    case 1: a = make(502, "", 3); break;
    case 2: a = make(429, "RATE_LIMITED"); a.retryAfter = random.range(1, 120); break;
    case 3: a = make(0, "", 10); break;                       // no answer
    case 4: a = make(0, "", 4); a.connected = false; break;   // no session
    default: a = make(0, "", 10); a.stores = true; break;     // cut after the website stored it
  }
  return a;
}
Answer World::respond(uint16_t node, const Id *id, uint32_t crc) {
  ++requests;
  Answer a;
  const Node &n = nodes[node];
  const auto broken = id ? bad.find(*id) : bad.end();
  if (!reachable()) { a = make(0, "", 4); a.connected = false; }
  else if (modeOn) a = mode;
  else if (random.permille(noise)) a = pathFault();
  else if (now < n.faultUntil) a = n.fault;
  else if (broken != bad.end()) a = broken->second;
  else a.stores = true;
  if (!id || !a.stores) return a;
  const auto known = stored.find(*id);
  require(known == stored.end() || known->second == crc, "node %u record %lu arrived with other content", unsigned(id->node), (unsigned long)id->number);
  const bool heard = a.status == 201;
  if (known != stored.end()) {
    ++repeats;
    if (heard) a.status = 200;
  } else {
    stored[*id] = crc;
    if (admittedAt.count(*id) && !everBad.count(*id) && !nodes[node].lateCard) {
      const uint64_t waited = nodes[node].good - admittedAt[*id];
      longestDelivery = std::max(longestDelivery, waited);
      // Every other record may go first, and up to a fifth of the requests fail.
      size_t others = 0;
      for (const auto &other : nodes) others += other.second.created;
      others -= std::min(others, storedBefore[*id]);
      require(waited <= 2 * kHour + 15 * others, "node %u record %lu waited %lu s after it was stored, %lu others", unsigned(node),
              (unsigned long)id->number, (unsigned long)waited, (unsigned long)others);
    }
  }
  lostAnswers += !heard;
  return a;
}

// ------------------------------------------------------------- surroundings
void World::restart(const char *why) {
  log("restart: %s", why);
  ++restarts;
  flash.powerOff();
  const uint32_t failing = flash.failing;
  flash.failing = 0;
  gateway.reset(new Gateway);
  gateway->boot(now);
  check("after the restart");
  flash.failing = failing;
}
void World::surroundings() {
  if (modeOn && now >= modeUntil) { modeOn = false; log("website works again"); }
  if (flash.failing && now >= flashUntil) { flash.failing = 0; log("flash writes work again"); }
  if (loopRestarts && now >= nextLoopRestart) {
    --loopRestarts;
    nextLoopRestart = now + random.range(5, 900);
    restart("restart loop");
  }
  if (calm || now < nextEvent) return;
  nextEvent = now + random.range(60, 5 * kHour);
  switch (random.next() % 11) {
    case 0: case 1: case 2: {
      static const struct { int status; const char *code; bool sync; uint32_t hours; } modes[] = {
          {503, "IOT_GATEWAY_NOT_CONFIGURED", true, 60}, {401, "UNAUTHORIZED", true, 12}, {500, "", true, 8}, {502, "", false, 8},
          {429, "RATE_LIMITED", false, 4}, {0, "", true, 12}, {400, "INVALID_IOT_EVENT", false, 6}, {409, "EVENT_CONFLICT", false, 6},
          {400, "INVALID_INPUT", false, 12}, {413, "", false, 6}, {403, "", false, 12}, {503, "IOT_GAS_NOT_READY", false, 12}};
      const auto &m = modes[random.next() % (sizeof(modes) / sizeof(*modes))];
      mode = make(m.status, m.code, m.status ? 1 : 10);
      if (m.status == 429) mode.retryAfter = random.range(1, 900);
      if (!m.status && random.permille(500)) mode.stores = true;
      modeSync = m.sync;
      modeOn = true;
      modeUntil = now + random.range(300, m.hours * kHour);
      log("website answers %d %s%s for %lu min", m.status, m.code, mode.stores ? "after it stored the record" : "", (unsigned long)((modeUntil - now) / 60));
      break;
    }
    case 3: wifiUntil = now + random.range(60, 12 * kHour); log("Wi-Fi away for %lu min", (unsigned long)((wifiUntil - now) / 60)); break;
    case 4: clockUntil = now + random.range(60, 6 * kHour); log("no usable clock for %lu min", (unsigned long)((clockUntil - now) / 60)); break;
    case 5: restart("power"); break;
    case 6: loopRestarts = random.range(3, 25); nextLoopRestart = now; log("%u restarts in a row", unsigned(loopRestarts)); break;
    case 7: flash.cutIn = random.range(1, 25); log("power goes at write %u from here", unsigned(flash.cutIn)); break;
    case 8:
      flash.failing = random.permille(300) ? 1000 : random.range(20, 600);
      flashUntil = now + random.range(60, 3 * kHour);
      log("%u of 1000 flash writes fail for %lu min", unsigned(flash.failing), (unsigned long)((flashUntil - now) / 60));
      break;
    case 9: {
      auto it = nodes.begin();
      std::advance(it, random.next() % nodes.size());
      static const std::pair<int, const char *> faults[] = {
          {403, "DEVICE_BINDING_MISMATCH"}, {404, ""}, {425, "IOT_EVENT_TOO_EARLY"}, {400, "INVALID_INPUT"}, {422, ""}, {400, "INVALID_IOT_EVENT"}};
      const auto &f = faults[random.next() % 6];
      it->second.fault = make(f.first, f.second);
      it->second.faultUntil = now + random.range(600, 48 * kHour);
      log("node %u gets %d %s for %lu min", unsigned(it->first), f.first, f.second, (unsigned long)((it->second.faultUntil - now) / 60));
      break;
    }
    case 10: noise = random.range(0, 200); log("%u of 1000 requests fail", unsigned(noise)); break;
  }
}

void World::clients() {
  Gateway &g = *gateway;
  g.sink.setNow((now - g.bootAt) * 1000000ull);
  // Packets arrive one after the other. The storage task usually finishes with
  // one before the next is there.
  auto entry = nodes.begin();
  std::advance(entry, random.next() % nodes.size());
  for (size_t i = 0; i < nodes.size(); ++i, ++entry) {
    if (entry == nodes.end()) entry = nodes.begin();
    if (random.permille(900)) g.storageJob();
    const uint16_t node = entry->first;
    Node &n = entry->second;
    if (n.reportsIdentity && !g.reports[node].seen.load() && random.permille(300)) {
      app::Record status;
      status.kind = app::STATION_STATUS; status.profile = gasNode(node) ? app::GAS_PROFILE : uint8_t(0);
      status.key = 1; status.sequence = uint32_t(now) + 1; status.deviceFingerprint = tagOf(node);
      uint8_t bytes[app::MAX_BYTES];
      adaptive_lora::PayloadDelivery p;
      p.source = node; p.bytes = bytes; p.size = uint8_t(app::encode(status, bytes));
      require(p.size && g.sink.handle(p) == SinkResult::ACCEPTED, "status refused");
    }
    if (!gasNode(node) && now % 60 < 15) g.liveAt[node] = now + 1;
    if (n.next >= n.created) continue;
    if (!n.offered) { n.offered = true; n.offeredFrom = n.good; }
    const app::Record r = content(node, n.next, n.kinds[n.next]);
    uint8_t bytes[app::MAX_BYTES];
    adaptive_lora::PayloadDelivery p;
    p.source = node; p.bytes = bytes; p.size = uint8_t(app::encode(r, bytes));
    require(p.size != 0, "record %u/%u cannot be encoded", unsigned(node), unsigned(n.next));
    if (g.sink.handle(p) != SinkResult::DUPLICATE) continue;
    acknowledged[{node, n.next}] = now;
    if (random.permille(100)) continue;  // the ACK is lost on the radio; the node offers it again
    if (!n.lateCard) longestAdmission = std::max(longestAdmission, n.good - n.offeredFrom);
    ++n.next;
    n.offered = false;
  }
}

// ------------------------------------------------------------------- checks
void World::check(const char *when) {
  Outbox &box = gateway->box;
  if (!box.online()) return;
  std::set<Id> waiting;
  for (uint32_t seq = box.consumed() + 1; seq <= box.lastSequence(); ++seq) {
    SlotState state;
    StoredRecord r;
    if (box.readState(seq, state) && state.retired == Retired::None && box.read(seq, r)) waiting.insert(idOf(r));
    require(state.retired != Retired::Lost, "record %lu was given up as unreadable", (unsigned long)seq);
  }
  for (const auto &a : acknowledged)
    require(stored.count(a.first) || waiting.count(a.first) || refusedForGood.count(a.first),
            "%s: node %u record %lu was acknowledged and is gone", when, unsigned(a.first.node), (unsigned long)a.first.number);
}

void World::step() {
  surroundings();
  try {
    if (now % 15 == 0) clients();
    Gateway &g = *gateway;
    const uint64_t uptime = now - g.bootAt;
    if (g.again && uptime >= g.retryAt) { g.open(); g.retryAt = uptime + 60; }
    g.storageJob();
    g.storageTick(uptime);
    g.websiteStep(uptime);
  } catch (const PowerCut &) {
    restart("between two flash writes");
  }
  const uint64_t before = now;
  now = gateway->busy(now - gateway->bootAt, reachable()) ? now + 1 : (now / 15 + 1) * 15;
  for (auto &n : nodes)
    if (reachable() && !modeOn && !flash.failing && !loopRestarts && n.second.reportsIdentity && before >= n.second.faultUntil) n.second.good += now - before;
}

void World::run() {
  world = this;
  const uint16_t count = uint16_t(random.range(3, 8));
  for (uint16_t node = 2; node < 2 + count; ++node) nodes[node].reportsIdentity = random.permille(700);
  Node &late = nodes[uint16_t(random.range(2, 1u + count))];
  late.card = random.permille(400);
  late.lateCard = !late.card;
  noise = random.range(0, 50);
  gateway.reset(new Gateway);
  gateway->boot(0);
  const uint32_t interval = random.range(8, 40) * 60;
  uint64_t nextRecord = 0, nextCheck = 0;
  while (now < end) {
    if (now >= nextRecord) {
      nextRecord = now + interval;
      for (auto &entry : nodes) {
        Node &n = entry.second;
        const uint32_t burst = random.permille(20) ? random.range(2, 40) : 1;  // the node was out of reach
        for (uint32_t i = 0; i < burst; ++i) {
          const Id id{entry.first, n.created};
          // One at most: with more records that never leave, a node reaches its
          // share of a ring that other nodes fill. That is 5 records of 256.
          const bool wrong = random.permille(2) && !n.wrongKind;
          n.wrongKind |= wrong;
          n.kinds[n.created++] = wrong;
          static const std::pair<int, const char *> refusals[] = {
              {400, "INVALID_IOT_EVENT"}, {409, "EVENT_CONFLICT"}, {409, "ALREADY_EXISTS"}, {413, ""}, {500, ""}, {0, ""}, {425, "IOT_EVENT_TOO_EARLY"}};
          if (random.permille(8) && !n.badOpen) {
            n.badOpen = true;
            const auto &r = refusals[random.next() % 7];
            everBad.insert(id);
            bad[id] = make(r.first, r.second, r.first ? 1 : 10);
          }
        }
        if (!n.reportsIdentity && random.permille(5)) n.reportsIdentity = true;
      }
    }
    if (now >= nextCheck) { nextCheck = now + 6 * kHour; check("during the run"); }
    step();
  }
  finish();
}

void World::limits() {
  // The website gets a record again only after an answer that was lost, or
  // after a restart or a failed write before its result was in the flash, or
  // for a record that is stored twice (see storageJob()).
  require(repeats <= lostAnswers + 2 * restarts + flash.failed + copies, "%lu repeats", (unsigned long)repeats);
  // Four writes for each record: slot, append number, state row and cursor. A
  // move has four at most: slot, append number and the state rows of both.
  require(flash.writes <= 4 * admissions + 4 * moves + 8 * restarts + 2 * flash.failed + bindingWrites + 100,
          "%lu flash writes", (unsigned long)flash.writes);
  require(moves <= 8 * admissions + slots, "%lu moves", (unsigned long)moves);
  // Time in which nothing outside the Gateway was in the way.
  require(longestAdmission <= kHour, "an offered record waited %lu s", (unsigned long)longestAdmission);
}

// A healthy period: everything works, and the website takes each record except
// the ones it refuses for good.
void World::finish() {
  calm = true;
  modeOn = false; noise = 0; wifiUntil = clockUntil = 0; loopRestarts = 0;
  flash.failing = 0; flash.cutIn = 0;
  for (auto it = bad.begin(); it != bad.end();)
    if (delivery(it->second.status, it->second.code, "", "event") == Delivery::Reject) ++it;
    else it = bad.erase(it);
  for (auto &n : nodes) { n.second.faultUntil = 0; n.second.reportsIdentity = true; }
  log("healthy period starts");
  const auto left = [&](bool all) {
    size_t n = 0;
    Outbox &box = gateway->box;
    for (uint32_t seq = box.consumed() + 1; seq <= box.lastSequence(); ++seq) {
      SlotState state;
      StoredRecord r;
      if (!box.readState(seq, state) || state.retired != Retired::None || !box.read(seq, r)) continue;
      n += all || (nodes[r.client].card && !state.profileMismatch);
    }
    for (const auto &node : nodes) if (all || node.second.card) n += node.second.created - node.second.next;
    return n;
  };
  const auto settle = [&](uint64_t hours, bool all) {
    const uint64_t until = now + hours * kHour;
    uint64_t next = now;
    while (now < until) {
      if (now >= next) { next = now + 300; if (!left(all)) return; }
      // A record refused for good needs one accepted record to show that the website works.
      if (now % kHour < 15 && now + 2 * kHour < until) for (auto &n : nodes) if (n.second.next == n.second.created) n.second.kinds[n.second.created++] = false;
      step();
    }
    require(!left(all), "%lu records still wait after a healthy period", (unsigned long)left(all));
  };
  settle(24, false);
  check("after the healthy period");
  // The operator gives the last node its card and discards the records of the wrong kind.
  for (auto &n : nodes) n.second.card = true;
  Outbox &box = gateway->box;
  for (uint32_t seq = box.consumed() + 1; seq <= box.lastSequence(); ++seq) {
    SlotState state;
    StoredRecord r;
    if (!box.readState(seq, state) || !state.profileMismatch || state.retired != Retired::None || !box.read(seq, r)) continue;
    refusedForGood.insert(idOf(r));
    require(resolveQuarantined(box, r, state, kGeneration, 0, 0, true) == Resolution::Applied, "discard failed");
  }
  gateway->windowDirty = true;
  const auto discardMismatched = [&] {
    for (uint32_t seq = box.consumed() + 1; seq <= box.lastSequence(); ++seq) {
      SlotState state;
      StoredRecord r;
      if (!box.readState(seq, state) || !state.profileMismatch || state.retired != Retired::None || !box.read(seq, r)) continue;
      refusedForGood.insert(idOf(r));
      resolveQuarantined(box, r, state, kGeneration, 0, 0, true);
    }
  };
  for (unsigned hour = 0; hour < 72 && left(true); ++hour) {
    const uint64_t until = now + kHour;
    while (now < until) step();
    discardMismatched();
  }
  settle(24, true);
  check("at the end");
  for (const auto &entry : nodes)
    for (uint32_t i = 0; i < entry.second.created; ++i) {
      const Id id{entry.first, i};
      require(stored.count(id) || refusedForGood.count(id), "node %u record %lu never arrived", unsigned(id.node), (unsigned long)id.number);
    }
  require(!gateway->box.unsent(), "the outbox is not empty");
  limits();
}
}  // namespace

int main(int argc, char **argv) {
  std::vector<uint64_t> seeds{1, 2, 3, 4, 5, 6, 7, 35, 57, 66};  // the last three found faults within one day
  if (argc > 2) {
    const uint64_t first = strtoull(argv[1], nullptr, 10), count = strtoull(argv[2], nullptr, 10);
    seeds.clear();
    for (uint64_t i = 0; i < count; ++i) seeds.push_back(first + i);
  }
  const size_t slots = argc > 3 ? strtoul(argv[3], nullptr, 10) : 256;
  const uint64_t days = argc > 4 ? strtoull(argv[4], nullptr, 10) : 1;
  if (slots < 256 || slots > kOutboxSlots) {  // a smaller ring keeps no free slots for moves
    std::printf("SLOTS must be 256 to %u\n", unsigned(kOutboxSlots));
    return 2;
  }
  unsigned failures = 0;
  uint64_t delivery = 0, admission = 0;
  double perRecord = 0;
  for (const uint64_t seed : seeds) {
    World w(seed, slots, days);
    std::string error;
    try { w.run(); } catch (const Failure &f) { error = f.text; }
    const double ratio = w.admissions ? double(w.flash.writes) / double(w.admissions) : 0;
    perRecord = std::max(perRecord, ratio);
    delivery = std::max(delivery, w.longestDelivery);
    admission = std::max(admission, w.longestAdmission);
    if (argc > 2 || !error.empty())
      std::printf("seed %lu: nodes=%u stored=%lu delivered=%lu given_up=%lu repeats=%lu lost_answers=%lu restarts=%lu writes=%lu failed_writes=%lu "
                  "moves=%lu full=%lu used=%lu requests=%lu wait=%lu admit=%lu writes/record=%.2f\n",
                  (unsigned long)seed, unsigned(w.nodes.size()), (unsigned long)w.admissions, (unsigned long)w.stored.size(),
                  (unsigned long)w.refusedForGood.size(), (unsigned long)w.repeats, (unsigned long)w.lostAnswers, (unsigned long)w.restarts,
                  (unsigned long)w.flash.writes, (unsigned long)w.flash.failed, (unsigned long)w.moves, (unsigned long)w.fullAnswers,
                  (unsigned long)w.mostUsed, (unsigned long)w.requests, (unsigned long)w.longestDelivery, (unsigned long)w.longestAdmission, ratio);
    if (error.empty()) continue;
    ++failures;
    std::printf("FAIL seed %lu at day %.2f: %s\n", (unsigned long)seed, double(w.now) / 86400, error.c_str());
    for (const auto &e : w.events) std::printf("  %s\n", e.c_str());
  }
  std::printf("%s: %lu of %lu seeds, longest wait of a stored record %lu s, of an offered one %lu s, most writes per record %.2f\n",
              failures ? "FAIL" : "PASS", (unsigned long)(seeds.size() - failures), (unsigned long)seeds.size(), (unsigned long)delivery,
              (unsigned long)admission, perRecord);
  return failures ? 1 : 0;
}
