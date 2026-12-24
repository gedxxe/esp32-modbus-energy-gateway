// SPDX-License-Identifier: GPL-3.0-only
// Native tests of the Adaptive Gateway application layer: the Client codec as
// vendored (StationContract), the durable outbox, the sink ACK policy and the
// provisioning gate. Built by tools/test_adaptive_gateway.py.
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>
#include "adaptive/clock_policy.h"
#include "adaptive/enterprise_profile.h"
#include "adaptive/gateway_provisioning.h"
#include "adaptive/heap_admission.h"
#include "adaptive/heap_trace.h"
#include "core/access_settings.h"
#include "adaptive/pairing.h"
#include "adaptive/node_identity.h"
#include "adaptive/outbox.h"
#include "adaptive/record_page.h"
#include "adaptive/station_sink.h"
#include "adaptive/synced_file.h"
#include "adaptive/uplink_policy.h"
#include "adaptive/website_contract.h"
#include "adaptive/website_error.h"
#include "adaptive/website_heap.h"
#include "adaptive/website_sync.h"
#include "web/chunk_writer.h"
#include "web/serial_line.h"

using namespace gw::adaptive;
namespace app = fort::lora_app;
using adaptive_lora::SinkResult;

static int failures = 0, checks = 0;
#define CHECK(x) do { ++checks; if (!(x)) { ++failures; std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); } } while (0)

// ---------------------------------------------------------------- backends
struct MemoryFile final : OutboxFile {
  std::vector<uint8_t> data;
  bool exists = false, failWrite = false, corruptWrite = false, failCursor = false;
  uint32_t cursor = 0;
  bool cursorExists = false, failOpen = false, failRead = false;
  unsigned creations = 0;
  FileStatus open(size_t &size) override {
    size = data.size();
    if (failOpen) return FileStatus::Error;
    return exists ? FileStatus::Present : FileStatus::Missing;
  }
  bool create(size_t bytes) override { ++creations; data.assign(bytes, 0); exists = true; return true; }
  bool read(size_t off, uint8_t *b, size_t n) override {
    if (failRead || off + n > data.size()) return false;
    memcpy(b, data.data() + off, n); return true;
  }
  bool write(size_t off, const uint8_t *b, size_t n) override {
    if (failWrite || off + n > data.size()) return false;
    memcpy(data.data() + off, b, n);
    if (corruptWrite) data[off + 30] ^= 0x40;  // Torn/bit-flipped write that still "succeeds".
    return true;
  }
  std::vector<uint8_t> metadata;
  uint32_t last = 0;
  bool failMetadata = false;
  bool readState(size_t index, uint8_t *bytes, size_t size) override {
    const size_t offset = index * size;
    if (offset >= metadata.size()) memset(bytes, 0, size);
    else memcpy(bytes, metadata.data() + offset, size);
    return true;
  }
  bool writeState(size_t index, const uint8_t *bytes, size_t size) override {
    if (failMetadata) return false;
    const size_t offset = index * size;
    if (offset + size > metadata.size()) metadata.resize(offset + size);
    memcpy(metadata.data() + offset, bytes, size);
    return true;
  }
  FileStatus readLast(uint32_t &value) override { value = last; return last ? FileStatus::Present : FileStatus::Missing; }
  bool writeLast(uint32_t value) override { last = value; return true; }
  FileStatus readCursor(uint32_t &v) override { v = cursor; return cursorExists ? FileStatus::Present : FileStatus::Missing; }
  bool writeCursor(uint32_t v) override { if (failCursor) return false; cursor = v; cursorExists = true; return true; }
};

// --------------------------------------------------------------- fixtures
// Values the Client encoder produces (lora_app::encode is the Client's code).
static app::Record checkpoint(uint32_t day, uint8_t index, double energy, uint8_t profile = 0) {
  app::Record r; r.kind = app::POWER_CHECKPOINT; r.profile = profile; r.index = index; r.key = day;
  const uint32_t target = fort::captureTarget(day, index);
  r.started = target + 1; r.captured = target + 2; r.energy = energy;
  return r;
}
static app::Record gas(uint32_t day, uint8_t hour, double total) {
  app::Record r; r.kind = app::GAS_HOURLY; r.profile = app::GAS_PROFILE; r.index = hour; r.key = day;
  const uint32_t target = fort::flow_meter::hourAt(day, hour);
  r.started = target + 1; r.captured = target + 2;
  r.gas.total = total; r.gas.temperature = 28.5f; r.gas.pressure = 101.3f; r.gas.actual = 12.25f; r.gas.standard = 11.75f;
  return r;
}
static app::Record telemetry(uint32_t key, uint32_t seq, uint32_t captured, double energy, bool current, float amps = 0) {
  app::Record r; r.kind = app::POWER_TELEMETRY; r.profile = 0; r.key = key; r.sequence = seq; r.captured = captured;
  r.energy = energy; r.currentPresent = current; r.currentA = amps;
  return r;
}
static std::vector<uint8_t> bytes(const app::Record &r) {
  uint8_t out[app::MAX_BYTES];
  const size_t n = app::encode(r, out);
  return std::vector<uint8_t>(out, out + n);
}
static constexpr uint32_t DAY = 20430;  // A WIB day number inside the Client's valid clock range.

// ---------------------------------------------------------- codec contract
static void codecContract() {
  const auto cp = bytes(checkpoint(DAY, 3, 412691.125, 7));
  const auto tl = bytes(telemetry(0x80001234u, 5, 1796145327u, 54321.125, false));
  const auto tc = bytes(telemetry(0x80001234u, 6, 1796145387u, 54321.5, true, 12.5f));
  const auto gs = bytes(gas(DAY, 23, 98765.4321));
  CHECK(cp.size() == 17 && tl.size() == 25 && tc.size() == 29 && gs.size() == 32);
  CHECK(cp[0] == 0x4D && cp[1] == 1 && cp[2] == 1 && cp[3] == 7 && cp[4] == 3);
  CHECK(gs[0] == 0x4D && gs[2] == 3 && gs[3] == 23);
  // Byte-level golden fields: little-endian day key and IEEE-754 double energy.
  CHECK(cp[5] == uint8_t(DAY) && cp[6] == uint8_t(DAY >> 8) && cp[7] == 1 && cp[8] == 2);
  double energy; uint64_t raw = 0;
  for (int i = 0; i < 8; ++i) raw |= uint64_t(cp[9 + i]) << (8 * i);
  memcpy(&energy, &raw, 8);
  CHECK(energy == 412691.125);
  app::Record d;
  CHECK(app::decode(tc.data(), tc.size(), d) && d.currentPresent && d.currentA == 12.5f && d.sequence == 6);
  CHECK(app::decode(tl.data(), tl.size(), d) && !d.currentPresent);
  CHECK(app::decode(gs.data(), gs.size(), d) && d.gas.total == 98765.4321 && d.gas.standard == 11.75f);
  // Rejections that the Client codec defines.
  auto bad = cp; bad[0] = 0x4E; CHECK(!app::decode(bad.data(), bad.size(), d));
  bad = cp; bad[1] = 2; CHECK(!app::decode(bad.data(), bad.size(), d));
  bad = cp; bad[2] = 9; CHECK(!app::decode(bad.data(), bad.size(), d));
  bad = cp; bad[4] = 10; CHECK(!app::decode(bad.data(), bad.size(), d));        // checkpoint index
  bad = cp; bad[3] = 200; CHECK(!app::decode(bad.data(), bad.size(), d));       // profile
  bad = gs; bad[3] = 24; CHECK(!app::decode(bad.data(), bad.size(), d));        // hour index
  bad = tl; bad[4] = 2; CHECK(!app::decode(bad.data(), bad.size(), d));         // current flag
  bad = tc; bad[4] = 0; CHECK(!app::decode(bad.data(), bad.size(), d));         // flag/length mismatch
  CHECK(!app::decode(cp.data(), cp.size() - 1, d) && !app::decode(gs.data(), 31, d));
  uint8_t big[33] = {}; memcpy(big, gs.data(), 32); CHECK(!app::decode(big, 33, d));
  bad = cp; bad[5] = 0; bad[6] = 0; CHECK(!app::decode(bad.data(), bad.size(), d));  // day outside clock range
  bad = gs; for (int i = 8; i < 16; ++i) bad[i] = 0xFF; CHECK(!app::decode(bad.data(), bad.size(), d));  // NaN total
  bad = cp; bad[7] = 250; CHECK(!app::decode(bad.data(), bad.size(), d));       // start offset outside window
}

// ---------------------------------------------------------- outbox
static StoredRecord stored(uint16_t client, const std::vector<uint8_t> &b, uint32_t generation = 0xA1B2C3D4) {
  StoredRecord r; r.client = client; r.generation = generation; r.session = 7; r.uptimeS = 99;
  r.length = uint8_t(b.size()); memcpy(r.bytes, b.data(), b.size());
  return r;
}
static app::Record decodeOrDie(const std::vector<uint8_t> &b) { app::Record r; if (!app::decode(b.data(), b.size(), r)) std::abort(); return r; }

static void outboxTests() {
  static Outbox box;  // 32 KB index; static like the firmware object.
  MemoryFile f;
  CHECK(box.begin(f, 4) == nullptr && f.data.size() == 4 * kSlotBytes && box.stored() == 0);
  const auto a = bytes(checkpoint(DAY, 0, 100.5)), b = bytes(gas(DAY, 1, 5.25));
  const auto c = bytes(checkpoint(DAY, 1, 101.0)), e = bytes(checkpoint(DAY, 2, 102.0)), g = bytes(checkpoint(DAY, 3, 103.0));
  CHECK(box.admit(stored(2, a)) == Admit::STORED && box.lastSequence() == 1);
  CHECK(box.admit(stored(2, a)) == Admit::ALREADY && box.stored() == 1);
  auto conflict = checkpoint(DAY, 0, 999.0);
  CHECK(box.admit(stored(2, bytes(conflict))) == Admit::CONFLICT);
  CHECK(box.admit(stored(3, a)) == Admit::STORED);  // Same timestamp, different Client: distinct record.
  CHECK(box.admit(stored(2, a, 0x11111100)) == Admit::STORED);  // Reprovisioned generation: distinct.
  CHECK(box.admit(stored(2, b)) == Admit::NOT_ADMITTED && box.stored() == 3);
  CHECK(box.admit(stored(3, b)) == Admit::STORED && box.stored() == 4);
  CHECK(box.admit(stored(4, c)) == Admit::FULL);  // Nothing exported yet: never overwrite.
  CHECK(box.admit(stored(2, bytes(telemetry(1, 1, 1796145327u, 1, false)))) == Admit::INVALID);
  StoredRecord r;
  CHECK(box.read(1, r) && r.client == 2 && r.length == 17 && !memcmp(r.bytes, a.data(), 17));
  CHECK(box.consume(2) && box.consumed() == 2 && box.unconsumed() == 2);
  CHECK(!box.consume(99));
  CHECK(box.admit(stored(2, c)) == Admit::STORED && box.lastSequence() == 5);  // Reuses slot of seq 1.
  CHECK(!box.read(1, r));
  // Restart: the index is rebuilt from flash only.
  static Outbox again;
  CHECK(again.begin(f, 4) == nullptr && again.stored() == 4 && again.lastSequence() == 5 && again.consumed() == 2);
  const auto key = recordKey(2, 0xA1B2C3D4, decodeOrDie(c));
  CHECK(again.lookup(key, crc32(c.data(), c.size())) == Lookup::SAME);
  CHECK(again.lookup(key, crc32(e.data(), e.size())) == Lookup::CONFLICT);
  // A failed or silently corrupted write is never reported stored.
  CHECK(again.admit(stored(3, e)) == Admit::STORED);  // seq 6 into slot of seq 2 (consumed)
  f.corruptWrite = true;
  CHECK(again.admit(stored(4, g)) == Admit::FULL);   // seq 7 would hit unconsumed seq 3
  CHECK(again.consume(6));
  CHECK(again.admit(stored(2, g)) == Admit::IO_ERROR && again.ioErrors() == 1);
  f.corruptWrite = false;
  static Outbox third;
  CHECK(third.begin(f, 4) == nullptr && third.corrupt() == 1);  // Torn slot freed, not trusted.
  CHECK(third.lookup(recordKey(2, 0xA1B2C3D4, decodeOrDie(g)), crc32(g.data(), g.size())) == Lookup::NONE);
  CHECK(third.admit(stored(2, g)) == Admit::STORED);
  // Wrong-size file is left alone; cursor failure is reported.
  MemoryFile wrong; wrong.create(100);
  static Outbox offline;
  CHECK(offline.begin(wrong, 4) && !offline.online() && wrong.data.size() == 100);
  CHECK(offline.admit(stored(2, a)) == Admit::OFFLINE);
  f.failCursor = true; CHECK(!third.consume(third.lastSequence())); f.failCursor = false;

  const auto before = f.data;
  f.failOpen = true;
  CHECK(!strcmp(offline.begin(f, 4), "outbox_open_failed") && !offline.online());
  CHECK(f.creations == 1 && f.data == before);
  f.failOpen = false;
  f.last = 0;
  f.failRead = true;
  CHECK(!strcmp(offline.begin(f, 4), "outbox_read_failed") && f.creations == 1 && f.data == before);
  f.failRead = false;
  CHECK(!offline.begin(f, 4));
  MemoryFile orphan;
  orphan.cursorExists = true;
  CHECK(!strcmp(offline.begin(orphan, 4), "outbox_missing_with_sequence") && !orphan.creations);
  orphan.cursorExists = false;
  orphan.last = 9;
  CHECK(!strcmp(offline.begin(orphan, 4), "outbox_missing_with_sequence") && !orphan.creations);
  orphan.last = 0;
  orphan.exists = true;
  CHECK(!strcmp(offline.begin(orphan, 4), "outbox_size_mismatch") && !orphan.creations);
}

// ---------------------------------------------------------- sink policy
struct Harness {
  Outbox box;
  MemoryFile file;
  std::vector<PendingWrite> queue;
  size_t queueLimit = 4;
  bool indexBusy = false;
  StationSink sink;
  std::vector<gw::adaptive::ClientState> table;
  static bool lookup(void *self, uint64_t key, uint32_t crc, Lookup &out) {
    auto &h = *static_cast<Harness *>(self);
    if (h.indexBusy || !h.box.online()) return false;
    out = h.box.lookup(key, crc); return true;
  }
  static bool enqueue(void *self, const PendingWrite &w) {
    auto &h = *static_cast<Harness *>(self);
    if (h.queue.size() >= h.queueLimit) return false;
    h.queue.push_back(w); return true;
  }
  void begin(uint16_t population = 4) {
    box.begin(file, 64);
    table.assign(population, gw::adaptive::ClientState{});
    sink.configure(1, population, 0xA1B2C3D4, {lookup, enqueue, this}, table.data());
  }
  // Storage owner: write everything queued and report back.
  void drain() {
    for (const auto &w : queue) sink.completed(w.key, box.admit(w.record));
    queue.clear();
  }
  SinkResult offer(uint16_t source, const std::vector<uint8_t> &b) {
    adaptive_lora::PayloadDelivery p;
    p.source = source; p.bytes = b.data(); p.size = uint8_t(b.size());
    return StationSink::deliver(&sink, p);
  }
};

// The RAM index keeps no sequence number per slot; it derives the number from
// the high-water mark. Compare it with a reference that stores the numbers.
static void outboxIndexTests() {
  CHECK(sizeof(Outbox) <= 34 * 1024);
  constexpr size_t slots = 16;
  static Outbox box;
  uint32_t random = 0x2545F491;
  const auto next = [&](uint32_t limit) {
    random ^= random << 13; random ^= random >> 17; random ^= random << 5;
    return random % limit;
  };
  for (unsigned round = 0; round < 40; ++round) {
    MemoryFile f;
    CHECK(box.begin(f, slots) == nullptr);
    std::map<uint32_t, StoredRecord> kept;  // sequence -> record still in its slot
    uint32_t hour = 0;
    for (unsigned step = 0; step < 200; ++step) {
      const unsigned action = next(10);
      if (action < 6) {
        const auto r = stored(uint16_t(2 + next(3)), bytes(gas(DAY + hour / 24, uint8_t(hour % 24), hour)));
        ++hour;
        f.failWrite = next(12) == 0;
        const Admit result = box.admit(r);
        if (f.failWrite && result == Admit::IO_ERROR) { f.failWrite = false; continue; }
        f.failWrite = false;
        CHECK(result == Admit::STORED || result == Admit::FULL || result == Admit::NOT_ADMITTED);
        if (result != Admit::STORED) continue;
        const uint32_t seq = box.lastSequence();
        kept[seq] = r;
        if (seq > slots) kept.erase(seq - uint32_t(slots));
      } else if (action < 9) {
        const uint32_t span = box.lastSequence() - box.consumed();
        CHECK(box.consume(box.consumed() + (span ? next(span + 1) : 0)));
      } else CHECK(box.begin(f, slots) == nullptr);  // reboot
      size_t open = 0;
      for (const auto &k : kept) {
        open += k.first > box.consumed();
        app::Record decoded;
        CHECK(app::decode(k.second.bytes, k.second.length, decoded));
        CHECK(box.lookup(recordKey(k.second.client, k.second.generation, decoded),
                         crc32(k.second.bytes, k.second.length)) == Lookup::SAME);
      }
      CHECK(box.unconsumed() == open && box.stored() == kept.size());
      CHECK(box.oldestRetained() == (kept.empty() ? 0 : kept.begin()->first));
    }
  }
  // A damaged slot of the active range is not indexed, and a slot that still
  // holds the previous lap is not mistaken for the current number.
  MemoryFile f;
  CHECK(box.begin(f, slots) == nullptr);
  for (uint32_t i = 0; i < 20; ++i) {
    CHECK(box.admit(stored(2, bytes(gas(DAY, uint8_t(i), i)))) == Admit::STORED);
    if (i < 12) CHECK(box.consume(i + 1));
  }
  uint8_t old[kSlotBytes];
  encodeSlot([&] { auto r = stored(2, bytes(gas(DAY, 2, 2))); r.sequence = 3; return r; }(), old);
  memcpy(f.data.data() + 2 * kSlotBytes, old, sizeof(old));  // slot 2 should hold 19
  f.data[5 * kSlotBytes + 30] ^= 1;                          // slot 5 holds 6, consumed
  CHECK(box.begin(f, slots) == nullptr && box.lastSequence() == 20 && box.consumed() == 12);
  StoredRecord r;
  CHECK(box.inspect(19, r) == SlotRead::Damaged && box.inspect(20, r) == SlotRead::Valid && r.sequence == 20);
  CHECK(box.unconsumed() == 7 && box.oldestRetained() == 5);
  // Without the high-water file the mark grows while the scan runs.
  f.last = 0;
  CHECK(box.begin(f, slots) == nullptr && box.lastSequence() == 20 && box.unconsumed() == 7 && box.oldestRetained() == 5);
}

// Every write is one step; after `left` steps the power is gone.
struct PowerFile final : OutboxFile {
  MemoryFile inner;
  unsigned left = UINT32_MAX;
  bool torn = false;
  bool step() { if (!left) return false; --left; return true; }
  FileStatus open(size_t &size) override { return inner.open(size); }
  // Creation in four writes; the file keeps what was written before the cut.
  bool create(size_t n) override {
    if (!step()) return false;
    inner.create(0);
    for (unsigned part = 1; part <= 4; ++part) {
      if (!step()) return false;
      inner.data.assign(n * part / 4, 0);
    }
    return true;
  }
  FileStatus removeUnused() override {
    if (inner.cursorExists || inner.last || !inner.metadata.empty()) return FileStatus::Present;
    if (!step()) return FileStatus::Error;
    inner.exists = false;
    inner.data.clear();
    return FileStatus::Missing;
  }
  bool read(size_t o, uint8_t *b, size_t n) override { return inner.read(o, b, n); }
  bool write(size_t o, const uint8_t *b, size_t n) override {
    if (step()) return inner.write(o, b, n);
    if (torn) { torn = false; inner.write(o, b, n / 2); }
    return false;
  }
  FileStatus readCursor(uint32_t &v) override { return inner.readCursor(v); }
  bool writeCursor(uint32_t v) override { return step() && inner.writeCursor(v); }
  bool readState(size_t i, uint8_t *b, size_t n) override { return inner.readState(i, b, n); }
  bool writeState(size_t i, const uint8_t *b, size_t n) override { return step() && inner.writeState(i, b, n); }
  FileStatus readLast(uint32_t &v) override { return inner.readLast(v); }
  bool writeLast(uint32_t v) override { return step() && inner.writeLast(v); }
};
static app::Record gasNumber(uint32_t n) { return gas(DAY + n / 24, uint8_t(n % 24), n); }

// The file system takes the bytes but cannot commit them.
static bool commits = true;
struct RingFile final : OutboxFile {
  static constexpr const char *path = "outbox-commit-test.tmp";
  MemoryFile rest;
  SyncedFile ring{[](FILE *) { return commits; }};
  ~RingFile() override { ring.close(); std::remove(path); }
  FileStatus open(size_t &size) override {
    if (!ring && !ring.open(path, "w+b")) return FileStatus::Error;
    size = ring.size();
    return size ? FileStatus::Present : FileStatus::Missing;
  }
  bool create(size_t n) override { const std::vector<uint8_t> zero(n); return ring.write(0, zero.data(), n); }
  bool read(size_t o, uint8_t *b, size_t n) override { return ring.read(o, b, n); }
  bool write(size_t o, const uint8_t *b, size_t n) override { return ring.write(o, b, n); }
  bool readState(size_t i, uint8_t *b, size_t n) override { return rest.readState(i, b, n); }
  bool writeState(size_t i, const uint8_t *b, size_t n) override { return rest.writeState(i, b, n); }
  FileStatus readCursor(uint32_t &v) override { return rest.readCursor(v); }
  bool writeCursor(uint32_t v) override { return rest.writeCursor(v); }
  FileStatus readLast(uint32_t &v) override { return rest.readLast(v); }
  bool writeLast(uint32_t v) override { return rest.writeLast(v); }
};
static void failedCommitTests() {
  RingFile file;
  static Outbox box;
  CHECK(box.begin(file, 16) == nullptr);
  const auto record = stored(2, bytes(gasNumber(1)));
  commits = false;
  CHECK(box.admit(record) == Admit::IO_ERROR && !box.unsent());  // so the node keeps it
  uint8_t slot[kSlotBytes];
  CHECK(file.ring.read(0, slot, sizeof(slot)) && slot[0] == 'G');  // a readback alone would have passed
  CHECK(!file.ring.write(16 * kSlotBytes, slot, 1) && file.ring.size() == 16 * kSlotBytes);
  commits = true;
  CHECK(box.admit(record) == Admit::STORED && box.unsent() == 1);
  CHECK(!file.ring.read(100 * kSlotBytes, slot, sizeof(slot)));
  file.ring.close();
  CHECK(!file.ring && !file.ring.write(0, slot, 1) && !file.ring.read(0, slot, 1));
}

// A failed change can leave LittleFS with open handles that no longer belong to
// their file. Later writes then succeed and store nothing.
static void keptFileTests() {
  constexpr const char *path = "outbox-kept-test.tmp";
  KeptFiles files([](FILE *) { return commits; });
  uint8_t one = 1;
  CHECK(files.ring.open(path, "w+b") && files.state.open(path, "r+b"));
  files.refresh();
  CHECK(files.ring && files.state);  // nothing failed, so the handles stay
  commits = false;
  CHECK(!files.changed(files.ring.write(0, &one, 1)));
  commits = true;
  files.refresh();
  CHECK(!files.ring && !files.state);  // both: the file of the failed change does not matter
  CHECK(files.ring.open(path, "r+b"));
  CHECK(files.changed(files.ring.write(0, &one, 1)));
  files.refresh();
  CHECK(files.ring);
  files.suspect();  // the website task saw a failed change
  files.refresh();
  CHECK(!files.ring);
  std::remove(path);
}

// A damaged pointer inside the ring file: slots that can never be read, and
// slots before `writable` that can never be written. A copy has new pointers.
struct BrokenChain final : OutboxFile {
  MemoryFile inner;
  std::vector<size_t> unreadable;
  size_t writable = 0;
  unsigned copies = 0;
  bool get(size_t o, uint8_t *b, size_t n) {
    return std::find(unreadable.begin(), unreadable.end(), o / kSlotBytes) == unreadable.end() && inner.read(o, b, n);
  }
  FileStatus open(size_t &size) override { return inner.open(size); }
  bool create(size_t n) override { return inner.create(n); }
  bool read(size_t o, uint8_t *b, size_t n) override { return get(o, b, n); }
  bool write(size_t o, const uint8_t *b, size_t n) override { return o / kSlotBytes >= writable && inner.write(o, b, n); }
  FileStatus readCursor(uint32_t &v) override { return inner.readCursor(v); }
  bool writeCursor(uint32_t v) override { return inner.writeCursor(v); }
  bool readState(size_t i, uint8_t *b, size_t n) override { return inner.readState(i, b, n); }
  bool writeState(size_t i, const uint8_t *b, size_t n) override { return inner.writeState(i, b, n); }
  FileStatus readLast(uint32_t &v) override { return inner.readLast(v); }
  bool writeLast(uint32_t v) override { return inner.writeLast(v); }
  bool renew(const uint8_t *slots, const uint8_t *) override {
    std::vector<uint8_t> copy;
    if (!copyUnits(inner.data.size(), kSlotBytes, slots,
                   [&](size_t o, uint8_t *b, size_t n) { return get(o, b, n); },
                   [&](size_t, const uint8_t *b, size_t n) { copy.insert(copy.end(), b, b + n); return true; })) return false;
    inner.data = copy;
    unreadable.clear();
    writable = 0;
    ++copies;
    return true;
  }
};
static void brokenChainTests() {
  const auto entry = [](uint32_t day) {
    StoredRecord r; r.client = 2; r.generation = 7;
    const auto b = bytes(checkpoint(day, 1, day));
    r.length = uint8_t(b.size()); std::copy(b.begin(), b.end(), r.bytes);
    return r;
  };
  constexpr uint32_t hour = Outbox::kRenewSeconds;
  static Outbox box;
  for (const bool unsentLost : {false, true}) {
    BrokenChain f;
    CHECK(!box.begin(f, 16));
    for (uint32_t i = 0; i < 16; ++i) {
      CHECK(box.admit(entry(DAY + i)) == Admit::STORED);
      if (i < 12) CHECK(box.updateState(i + 1, {0, Retired::Accepted}) && box.consume(i + 1));
    }
    box.renew(0);
    // Slot 1 was sent long ago; slot 14 still waits.
    f.unreadable = {1};
    if (unsentLost) f.unreadable.push_back(14);
    f.writable = 12;
    const auto before = f.inner.data;
    uint64_t now = 100;
    for (; now < 100 + hour; now += 60) {
      CHECK(box.admit(entry(DAY + 16)) == Admit::IO_ERROR);
      CHECK(box.renew(now) == nullptr);
    }
    CHECK(box.admit(entry(DAY + 16)) == Admit::IO_ERROR);
    CHECK(box.renew(now) != nullptr && f.copies == !unsentLost);
    if (unsentLost) {
      CHECK(f.inner.data == before);  // nothing is given up
      CHECK(box.admit(entry(DAY + 16)) == Admit::IO_ERROR && box.renew(now + 60) == nullptr);
      f.unreadable.pop_back();  // readable again: the next attempt helps
      CHECK(box.admit(entry(DAY + 16)) == Admit::IO_ERROR && box.renew(now + hour) && f.copies == 1);
    }
    CHECK(box.admit(entry(DAY + 16)) == Admit::STORED);
    CHECK(!box.begin(f, 16) && box.consumed() == 12 && box.lastSequence() == 17);
    for (uint32_t s = 13; s <= 17; ++s) {
      StoredRecord r;
      const auto expected = entry(DAY + s - 1);
      CHECK(box.read(s, r) && !memcmp(r.bytes, expected.bytes, sizeof(r.bytes)));
    }
    // Failures that end by themselves do not lead to a copy.
    const unsigned copies = f.copies;
    CHECK(box.renew(now += 3 * hour) == nullptr);
    for (int i = 0; i < 6; ++i) {
      f.unreadable = {15};
      StoredRecord r;
      CHECK(!box.read(16, r) && box.renew(now) == nullptr);
      f.unreadable.clear();
      CHECK(box.read(16, r));
      CHECK(box.renew(now + 60) == nullptr && box.renew(now + 60 + hour) == nullptr);
      now += 2 * hour;
    }
    CHECK(f.copies == copies);
  }
}

// A move failed after its slot was verified. Its state row holds the identity
// that the operator gave, and a copy of the files must not lose this row.
struct FailedMove final : OutboxFile {
  MemoryFile inner;
  bool failLast = false;
  size_t unreadableRow = SIZE_MAX;
  FileStatus open(size_t &size) override { return inner.open(size); }
  bool create(size_t n) override { return inner.create(n); }
  bool read(size_t o, uint8_t *b, size_t n) override { return inner.read(o, b, n); }
  bool write(size_t o, const uint8_t *b, size_t n) override { return inner.write(o, b, n); }
  FileStatus readCursor(uint32_t &v) override { return inner.readCursor(v); }
  bool writeCursor(uint32_t v) override { return inner.writeCursor(v); }
  bool readState(size_t i, uint8_t *b, size_t n) override { return i != unreadableRow && inner.readState(i, b, n); }
  bool writeState(size_t i, const uint8_t *b, size_t n) override { return inner.writeState(i, b, n); }
  FileStatus readLast(uint32_t &v) override { return inner.readLast(v); }
  bool writeLast(uint32_t v) override { return !failLast && inner.writeLast(v); }
  bool renew(const uint8_t *, const uint8_t *rows) override {
    std::vector<uint8_t> copy;
    if (!copyUnits(inner.metadata.size(), kOutboxStateBytes, rows,
                   [&](size_t o, uint8_t *b, size_t n) { return readState(o / n, b, n); },
                   [&](size_t, const uint8_t *b, size_t n) { copy.insert(copy.end(), b, b + n); return true; })) return false;
    inner.metadata = copy;
    unreadableRow = SIZE_MAX;
    return true;
  }
};
static void copyDuringMoveTests() {
  static Outbox box;
  FailedMove f;
  SlotState attached;
  attached.attachment = 77;
  CHECK(!box.begin(f, 16) && box.admit(stored(2, bytes(checkpoint(DAY, 0, 1)))) == Admit::STORED);
  CHECK(box.updateState(1, attached) && box.admit(stored(3, bytes(checkpoint(DAY, 0, 1)))) == Admit::STORED);
  box.renew(0);
  f.failLast = true;
  CHECK(box.relocate(1) == Admit::IO_ERROR && box.renew(100) == nullptr);
  f.unreadableRow = 2;  // the row of the copy, number 3
  CHECK(box.relocate(1) == Admit::IO_ERROR && box.renew(100 + Outbox::kRenewSeconds) != nullptr);
  f.failLast = false;
  f.unreadableRow = SIZE_MAX;
  CHECK(box.relocate(1) == Admit::STORED);
  unsigned copies = 0;
  for (uint32_t s = 1; s <= box.lastSequence(); ++s) {
    SlotState state;
    StoredRecord r;
    if (!box.readState(s, state) || state.retired != Retired::None || !box.read(s, r) || r.client != 2) continue;
    ++copies;
    CHECK(state.attachment == 77);
  }
  CHECK(copies == 1);
}

// Storage pass of the firmware, reduced to nodes that cannot deliver.
static uint32_t storagePass(Outbox &box, uint16_t stuckNode, uint16_t lastStuckNode = 0) {
  uint32_t release = box.consumed(), stuck[website::kWindow], count = 0;
  bool leading = true;
  for (uint32_t seq = box.consumed() + 1; seq <= box.lastSequence() && (leading || seq == release + 1); ++seq) {
    SlotState state;
    CHECK(box.readState(seq, state));
    release = Outbox::contiguousRelease(release, seq, state.retired);
    StoredRecord r;
    if (state.retired != Retired::None || !leading) continue;
    CHECK(box.read(seq, r));
    leading = (r.client == stuckNode || (r.client > stuckNode && r.client <= lastStuckNode)) && count < website::kWindow;
    if (leading) stuck[count++] = seq;
  }
  CHECK(box.consume(release));
  if (!box.crowdedByFinished()) return 0;
  for (uint32_t i = 0; i < count; ++i) CHECK(box.relocate(stuck[i]) == Admit::STORED);
  return count;
}

static void stuckNodeTests() {
  static Outbox box;
  static MemoryFile f;
  CHECK(box.begin(f) == nullptr);
  // Node 2 has no binding; node 3 delivers at once.
  uint32_t kept = 0, refused = 0, moves = 0;
  for (uint32_t n = 0; n < 5000; ++n) {
    if (n % 3 == 0) {
      auto r = stored(2, bytes(gasNumber(n)));
      r.session = n; r.identityTag = 0xCAFE0000 + n;
      const Admit a = box.admit(r);
      CHECK(a == (kept < kOutboxSlots / 2 ? Admit::STORED : Admit::NOT_ADMITTED));
      if (a == Admit::STORED) {
        ++kept;
        if (n == 0) { SlotState s; s.attachment = 0x1234; CHECK(box.updateState(box.lastSequence(), s)); }
      }
    } else {
      const Admit a = box.admit(stored(3, bytes(gasNumber(n))));
      if (a != Admit::STORED) { ++refused; continue; }
      SlotState s; s.retired = Retired::Accepted;
      CHECK(box.updateState(box.lastSequence(), s));
    }
    while (const uint32_t count = storagePass(box, 2)) moves += count;
    if (n % 1000 == 999) CHECK(box.begin(f) == nullptr);  // reboot
  }
  CHECK(refused == 0 && kept == kOutboxSlots / 2 && box.unsent() == kept && moves > 0);
  std::map<uint32_t, StoredRecord> found;
  for (uint32_t seq = box.consumed() + 1; seq <= box.lastSequence(); ++seq) {
    SlotState s; StoredRecord r;
    CHECK(box.readState(seq, s) && box.read(seq, r));
    if (s.retired != Retired::None) continue;
    CHECK(r.client == 2 && r.identityTag == 0xCAFE0000 + r.session && s.attachment == (r.session ? 0u : 0x1234u));
    const auto expected = bytes(gasNumber(r.session));
    CHECK(r.length == expected.size() && !memcmp(r.bytes, expected.data(), r.length));
    found[r.session] = r;
  }
  CHECK(found.size() == kept);

  // Several nodes that cannot deliver do not shut out a healthy one.
  static MemoryFile many;
  CHECK(box.begin(many) == nullptr);
  for (uint32_t n = 0; n < 3000; ++n) box.admit(stored(uint16_t(10 + n % 3), bytes(gasNumber(n / 3))));
  CHECK(box.admit(stored(10, bytes(gasNumber(2000)))) == Admit::NOT_ADMITTED);
  CHECK(box.admit(stored(3, bytes(gasNumber(0)))) == Admit::STORED);

  // Power loss before each write, and halfway through a slot write.
  for (unsigned torn = 0; torn < 2; ++torn) {
    for (unsigned at = 0; at < 6; ++at) {
      PowerFile p;
      CHECK(box.begin(p, 16) == nullptr);
      auto r = stored(2, bytes(gasNumber(7)));
      r.identityTag = 77;
      CHECK(box.admit(r) == Admit::STORED);
      SlotState s; s.attachment = 99;
      CHECK(box.updateState(1, s));
      CHECK(box.admit(stored(3, bytes(gasNumber(8)))) == Admit::STORED);
      p.left = at; p.torn = torn;
      const Admit moved = box.relocate(1);
      CHECK((moved == Admit::STORED) == (at >= 4));
      p.left = UINT32_MAX;
      for (unsigned again = 0; again < 2; ++again) {
        CHECK(box.begin(p, 16) == nullptr);
        unsigned copies = 0;
        for (uint32_t seq = box.consumed() + 1; seq <= box.lastSequence(); ++seq) {
          StoredRecord c; SlotState cs;
          CHECK(box.readState(seq, cs));
          if (cs.retired != Retired::None || !box.read(seq, c) || c.client != 2) continue;
          ++copies;
          CHECK(cs.attachment == 99 && c.identityTag == 77 && c.session == r.session && c.uptimeS == r.uptimeS &&
                c.generation == r.generation && !memcmp(c.bytes, r.bytes, sizeof(r.bytes)));
        }
        CHECK(copies >= 1 && copies <= 2 && (!again || copies == 1));
        // The next pass finishes the move without a further copy.
        SlotState first;
        if (box.readState(1, first) && first.retired == Retired::None) CHECK(box.relocate(1) == Admit::STORED);
      }
      CHECK(box.lastSequence() == 3);
      CHECK(box.admit(stored(4, bytes(gasNumber(9)))) == Admit::STORED);
      CHECK(box.readState(box.lastSequence(), s) && !s.attachment);
    }
    PowerFile p;  // interrupted before the slot: the next record takes the number
    CHECK(box.begin(p, 16) == nullptr && box.admit(stored(2, bytes(gasNumber(7)))) == Admit::STORED);
    SlotState s; s.attachment = 99;
    CHECK(box.updateState(1, s));
    p.left = 1; p.torn = torn;
    CHECK(box.relocate(1) == Admit::IO_ERROR);
    p.left = UINT32_MAX;
    CHECK(box.begin(p, 16) == nullptr && box.admit(stored(4, bytes(gasNumber(9)))) == Admit::STORED);
    CHECK(box.readState(2, s) && !s.attachment);
  }
}

// Records that cannot leave are moved again and again. Two nodes that fill
// their share must not turn each record of a healthy node into many writes.
static void moveCostTests() {
  static Outbox box;
  for (uint16_t blocked = 1; blocked <= 2; ++blocked) {
    MemoryFile f;
    CHECK(box.begin(f, 256) == nullptr);
    uint32_t delivered = 0, refused = 0, moves = 0;
    for (uint32_t n = 0; n < 3000; ++n) {
      const auto content = bytes(gasNumber(n));
      for (uint16_t node = 2; node < 2 + blocked; ++node) box.admit(stored(node, content));
      if (box.admit(stored(9, content)) == Admit::STORED) {
        SlotState s; s.retired = Retired::Accepted;
        CHECK(box.updateState(box.lastSequence(), s));
        delivered += n >= 1000;
      } else ++refused;
      while (const uint32_t count = storagePass(box, 2, uint16_t(1 + blocked))) moves += n >= 1000 ? count : 0;
    }
    CHECK(!refused && delivered == 2000 && box.unsent() >= 128u * blocked - 64);
    CHECK(moves <= (blocked == 1 ? 2 : 7) * delivered);
  }
}

// A move that failed after the copy was written is finished by the next pass.
// The hold belongs to that copy, not to a record stored in the meantime.
static void interruptedMoveTests() {
  static Outbox box;
  MemoryFile f;
  CHECK(box.begin(f, 16) == nullptr);
  CHECK(box.admit(stored(2, bytes(gasNumber(1)))) == Admit::STORED);
  website::ForwardingHolds holds;
  holds.deferRecord(1, 2, 0);
  f.failMetadata = true;
  uint32_t copy = 0;
  CHECK(box.relocate(1, &copy) == Admit::IO_ERROR);
  f.failMetadata = false;
  CHECK(box.admit(stored(3, bytes(gasNumber(1)))) == Admit::STORED);
  CHECK(box.relocate(1, &copy) == Admit::STORED && copy == 2 && box.lastSequence() == 3);
  holds.moved(1, copy);
  CHECK(holds.until(2) && !holds.until(3));
}

static void damagedStateTests() {
  static Outbox box;
  PowerFile p;
  CHECK(box.begin(p, 16) == nullptr);
  for (uint32_t n = 0; n < 3; ++n) CHECK(box.admit(stored(uint16_t(2 + n), bytes(gasNumber(n)))) == Admit::STORED);
  SlotState s;
  s.retired = Retired::Accepted;
  CHECK(box.updateState(1, s) && box.updateState(3, s));
  p.inner.metadata[4] ^= 1;  // row of record 1
  CHECK(box.begin(p, 16) == nullptr);
  CHECK(box.inspectState(1, s) == SlotRead::Damaged && box.inspectState(3, s) == SlotRead::Valid);
  CHECK(!box.noteDamagedState(1) && !box.noteDamagedState(1) && box.inspectState(1, s) == SlotRead::Damaged);
  CHECK(box.noteDamagedState(1) && box.inspectState(1, s) == SlotRead::Valid && s.retired == Retired::None);
  StoredRecord r;
  CHECK(box.read(1, r) && box.readState(3, s) && s.retired == Retired::Accepted);
  // The row is damaged between the answer of the website and the completion.
  {
    PowerFile q;
    CHECK(box.begin(q, 16) == nullptr);
    for (uint32_t n = 0; n < 4; ++n) CHECK(box.admit(stored(2, bytes(gasNumber(n)))) == Admit::STORED);
    s = {};
    s.attachment = 0x77;
    for (uint32_t seq = 1; seq <= 3; ++seq) {
      CHECK(box.updateState(seq, s));
      q.inner.metadata[(seq - 1) * kOutboxStateBytes + 4] ^= 1;
      CHECK(box.inspectState(seq, s) == SlotRead::Damaged);
      s.attachment = 0x77;
    }
    unsigned saved = 0;
    CHECK(!website::writeResult(box, 1, Retired::Rejected, false, [&] { ++saved; return false; }));
    CHECK(box.inspectState(1, s) == SlotRead::Damaged);  // the diagnostics come first
    CHECK(website::writeResult(box, 1, Retired::Accepted, false, [&] { ++saved; return true; }) && saved == 2);
    CHECK(website::writeResult(box, 2, Retired::Rejected, false, [] { return true; }));
    CHECK(website::writeResult(box, 3, Retired::None, true, [] { return true; }));
    CHECK(box.readState(1, s) && s.retired == Retired::Accepted);
    CHECK(box.readState(2, s) && s.retired == Retired::Rejected);
    CHECK(box.readState(3, s) && s.retired == Retired::None && s.profileMismatch);
    CHECK(box.consume(2) && box.consumed() == 2);  // the cursor passes them and the next record is there
    StoredRecord next;
    CHECK(box.read(4, next) && box.readState(4, s) && s.retired == Retired::None);
    q.left = 0;  // no write possible: reported, and repeated later
    CHECK(!website::writeResult(box, 4, Retired::Accepted, false, [] { return true; }));
    q.left = UINT32_MAX;
    CHECK(website::writeResult(box, 4, Retired::Accepted, false, [] { return true; }));
  }
  CHECK(box.begin(p, 16) == nullptr);
  // A failed file access is reported as such and nothing is written.
  struct Unreadable final : OutboxFile {
    PowerFile &f; bool fail = false;
    explicit Unreadable(PowerFile &file) : f(file) {}
    FileStatus open(size_t &n) override { return f.open(n); }
    bool create(size_t n) override { return f.create(n); }
    bool read(size_t o, uint8_t *b, size_t n) override { return f.read(o, b, n); }
    bool write(size_t o, const uint8_t *b, size_t n) override { return f.write(o, b, n); }
    FileStatus readCursor(uint32_t &v) override { return f.readCursor(v); }
    bool writeCursor(uint32_t v) override { return f.writeCursor(v); }
    bool readState(size_t i, uint8_t *b, size_t n) override { return !fail && f.readState(i, b, n); }
    bool writeState(size_t i, const uint8_t *b, size_t n) override { return f.writeState(i, b, n); }
    FileStatus readLast(uint32_t &v) override { return f.readLast(v); }
    bool writeLast(uint32_t v) override { return f.writeLast(v); }
  } unreadable(p);
  CHECK(box.begin(unreadable, 16) == nullptr);
  unreadable.fail = true;
  CHECK(box.inspectState(1, s) == SlotRead::IoError);
  CHECK(!website::writeResult(box, 1, Retired::Accepted, false, [] { return true; }));
  unreadable.fail = false;
  CHECK(box.readState(1, s) && s.retired == Retired::None);

  // A slot that stays unreadable is given up after a day without a restart.
  PowerFile d;
  CHECK(box.begin(d, 16) == nullptr);
  for (uint32_t n = 0; n < 3; ++n) CHECK(box.admit(stored(2, bytes(gasNumber(n)))) == Admit::STORED);
  d.inner.data[30] ^= 1;
  SlotState first, second;
  constexpr uint64_t day = Outbox::kDamagedSeconds;
  for (uint64_t now = 1000; now < 1000 + day; now += 600)
    CHECK(box.inspect(1, r) == SlotRead::Damaged && box.noteDamaged(1, first, now) && first.retired == Retired::None);
  // A slot that starts to fail later gets its own full day.
  d.inner.data[kSlotBytes + 30] ^= 1;
  CHECK(box.noteDamaged(2, second, 1000 + day - 10) && box.noteDamaged(2, second, 1000 + day) &&
        box.noteDamaged(2, second, 1000 + day) && second.failedReads == 3 && second.retired == Retired::None);
  CHECK(box.noteDamaged(2, second, 1000 + 2 * day - 10) && second.retired == Retired::Lost);
  CHECK(box.noteDamaged(1, first, 1000 + 2 * day) && first.retired == Retired::Lost);
  CHECK(box.readState(1, s) && s.retired == Retired::Lost && !s.failedOnTwoBoots);
  // One good read in between starts again.
  SlotState third;
  CHECK(box.noteDamaged(3, third, 5000));
  third = {};
  CHECK(box.updateState(3, third));
  for (unsigned i = 0; i < 3; ++i) CHECK(box.noteDamaged(3, third, 5000 + 2 * day));
  CHECK(third.failedReads == 3 && third.retired == Retired::None);
}

// The file system takes a state row, but the commit fails: the open file shows
// the row and a power loss takes it back. The next commit covers all rows.
struct UncommittedRows final : OutboxFile {
  MemoryFile rest;
  std::vector<uint8_t> committed;
  bool commits = true;
  void powerLoss() { rest.metadata = committed; commits = true; }
  FileStatus open(size_t &size) override { return rest.open(size); }
  bool create(size_t n) override { return rest.create(n); }
  bool read(size_t o, uint8_t *b, size_t n) override { return rest.read(o, b, n); }
  bool write(size_t o, const uint8_t *b, size_t n) override { return rest.write(o, b, n); }
  bool readState(size_t i, uint8_t *b, size_t n) override { return rest.readState(i, b, n); }
  bool writeState(size_t i, const uint8_t *b, size_t n) override {
    rest.writeState(i, b, n);
    if (commits) committed = rest.metadata;
    return commits;
  }
  FileStatus readCursor(uint32_t &v) override { return rest.readCursor(v); }
  bool writeCursor(uint32_t v) override { return rest.writeCursor(v); }
  FileStatus readLast(uint32_t &v) override { return rest.readLast(v); }
  bool writeLast(uint32_t v) override { return rest.writeLast(v); }
};
// The identity is saved after attachUntagged() succeeded and the step is then
// never repeated, so success must mean that the rows survive a power loss.
static void uncommittedIdentityTests() {
  constexpr uint32_t generation = 0xA1B2C3D4, tag = 0x12345678;
  static Outbox box;
  UncommittedRows f;
  CHECK(box.begin(f, 16) == nullptr);
  for (unsigned n = 1; n <= 3; ++n) CHECK(box.admit(stored(2, bytes(gasNumber(n)))) == Admit::STORED);
  uint32_t attached = 0;
  f.commits = false;
  for (unsigned n = 0; n < 5; ++n) CHECK(!box.attachUntagged(2, generation, tag, attached));
  f.commits = true;
  CHECK(box.attachUntagged(2, generation, tag, attached));
  f.powerLoss();
  CHECK(box.begin(f, 16) == nullptr);
  for (uint32_t seq = 1; seq <= 3; ++seq) {
    SlotState s;
    CHECK(box.readState(seq, s) && s.attachment == tag);
  }
}

// A slot is written, but its append number is not. The next record gets the same
// number. If its slot cannot be written, the earlier slot must not be left with
// the state row of the later record.
struct FailingAppend final : OutboxFile {
  MemoryFile rest;
  bool failSlot = false, failLast = false, hideLast = false;  // hideLast: written, but reported as failed
  FileStatus open(size_t &size) override { return rest.open(size); }
  bool create(size_t n) override { return rest.create(n); }
  bool read(size_t o, uint8_t *b, size_t n) override { return rest.read(o, b, n); }
  bool write(size_t o, const uint8_t *b, size_t n) override { return !(failSlot && b[0]) && rest.write(o, b, n); }
  bool readState(size_t i, uint8_t *b, size_t n) override { return rest.readState(i, b, n); }
  bool writeState(size_t i, const uint8_t *b, size_t n) override { return rest.writeState(i, b, n); }
  FileStatus readCursor(uint32_t &v) override { return rest.readCursor(v); }
  bool writeCursor(uint32_t v) override { return rest.writeCursor(v); }
  FileStatus readLast(uint32_t &v) override { return rest.readLast(v); }
  bool writeLast(uint32_t v) override { return !failLast && rest.writeLast(v) && !hideLast; }
};
static void reusedNumberTests() {
  static Outbox box;
  for (unsigned run = 0; run < 4; ++run) {
    const bool moveFirst = run & 1;
    bool FailingAppend::*const fault = run & 2 ? &FailingAppend::hideLast : &FailingAppend::failLast;
    FailingAppend f;
    CHECK(box.begin(f, 16) == nullptr);
    CHECK(box.admit(stored(2, bytes(gasNumber(1)))) == Admit::STORED);
    SlotState s;
    s.attachment = 0x77;
    CHECK(box.updateState(1, s));
    const auto other = stored(3, bytes(gasNumber(2)));
    f.*fault = true;
    CHECK((moveFirst ? box.relocate(1) : box.admit(other)) == Admit::IO_ERROR);
    f.*fault = false;
    f.failSlot = true;
    CHECK((moveFirst ? box.admit(other) : box.relocate(1)) == Admit::IO_ERROR);
    f.failSlot = false;
    CHECK(box.begin(f, 16) == nullptr);  // power loss
    for (uint32_t seq = 1; seq <= box.lastSequence(); ++seq) {
      StoredRecord r;
      CHECK(box.read(seq, r) && box.readState(seq, s) && s.attachment == (r.client == 2 ? 0x77u : 0u));
    }
    CHECK(box.unsent() >= 1 && box.admit(other) != Admit::IO_ERROR);
  }
  // Without a power loss the record of the failed append is stored once, and it
  // gets the first identity like the records before it.
  FailingAppend f;
  CHECK(box.begin(f, 16) == nullptr);
  f.failLast = true;
  CHECK(box.admit(stored(2, bytes(gasNumber(1)))) == Admit::IO_ERROR && !box.unsent());
  uint32_t attached = 0;
  CHECK(!box.attachUntagged(2, 0xA1B2C3D4, 0x55, attached));
  f.failLast = false;
  CHECK(box.attachUntagged(2, 0xA1B2C3D4, 0x55, attached) && attached == 1);
  CHECK(box.admit(stored(2, bytes(gasNumber(1)))) == Admit::ALREADY && box.unsent() == 1);
}

static void firstIdentityTests() {
  using website::quarantineReason;
  constexpr uint32_t generation = 0xA1B2C3D4, tag = 0x12345678;
  static Outbox box;
  {
    // Offline: the step fails, so the identity is not saved and it is repeated.
    uint32_t attached = 99;
    CHECK(!box.online() && !box.attachUntagged(2, generation, tag, attached) && !attached);
  }
  for (unsigned cut = 0; cut < 4; ++cut) {
    PowerFile p;
    CHECK(box.begin(p, 16) == nullptr);
    // Two records before the first status, one of another node, one of an older
    // credential, and one that an operator attached to another card.
    CHECK(box.admit(stored(2, bytes(gasNumber(1)))) == Admit::STORED);
    CHECK(box.admit(stored(2, bytes(gasNumber(2)))) == Admit::STORED);
    CHECK(box.admit(stored(3, bytes(gasNumber(1)))) == Admit::STORED);
    CHECK(box.admit(stored(2, bytes(gasNumber(3)), generation ^ 0x100)) == Admit::STORED);
    CHECK(box.admit(stored(2, bytes(gasNumber(4)))) == Admit::STORED);
    SlotState s;
    s.attachment = 0x99;
    CHECK(box.updateState(5, s));
    StoredRecord r;
    CHECK(box.read(1, r) && box.readState(1, s) && quarantineReason(r, s, generation, tag));
    p.left = cut;
    uint32_t attached = 99, repeated = 99;
    CHECK(box.attachUntagged(2, generation, tag, attached) == (cut >= 2) && attached == std::min(cut, 2u));
    p.left = UINT32_MAX;
    CHECK(box.begin(p, 16) == nullptr && box.attachUntagged(2, generation, tag, repeated));  // after the restart
    CHECK(attached + repeated == 2);  // each record is reported once
    for (uint32_t seq = 1; seq <= 5; ++seq) {
      CHECK(box.read(seq, r) && box.readState(seq, s));
      CHECK(s.attachment == (seq <= 2 ? tag : seq == 5 ? 0x99u : 0u) && !r.identityTag);
      CHECK((quarantineReason(r, s, generation, tag) == nullptr) == (seq <= 2));
    }
    // Another card is bound: the records stay quarantined as before.
    CHECK(box.read(1, r) && box.readState(1, s) && quarantineReason(r, s, generation, tag + 1));
  }
}

// Power loss at every write between the radio ACK and the website receipt. A
// record reported as stored is still there, or its delivery was recorded.
static void powerLossTests() {
  static Outbox box;
  for (unsigned torn = 0; torn < 2; ++torn) {
    for (unsigned cut = 0; cut < 160; ++cut) {
      PowerFile p;
      CHECK(box.begin(p, 8) == nullptr);
      p.left = cut;
      p.torn = torn;
      std::map<uint32_t, bool> acknowledged;  // gas number -> website receipt was given
      const auto pass = [&] {
        for (uint32_t seq = box.consumed() + 1; seq <= box.lastSequence(); ++seq) {
          SlotState s;
          StoredRecord r;
          if (!box.readState(seq, s) || s.retired != Retired::None || !box.read(seq, r)) continue;
          app::Record a;
          CHECK(app::decode(r.bytes, r.length, a));
          acknowledged[uint32_t(a.gas.total)] = true;
          s.retired = Retired::Accepted;
          box.updateState(seq, s);
        }
        uint32_t release = box.consumed();
        for (uint32_t seq = release + 1; seq <= box.lastSequence(); ++seq) {
          SlotState s;
          if (box.readState(seq, s)) release = Outbox::contiguousRelease(release, seq, s.retired);
        }
        box.consume(release);
      };
      for (uint32_t n = 0; n < 30; ++n) {
        if (box.admit(stored(uint16_t(2 + n % 3), bytes(gasNumber(n)))) == Admit::STORED) acknowledged[n];
        if (n % 3 == 2) pass();
        if (!p.left) break;
      }
      p.left = UINT32_MAX;
      CHECK(box.begin(p, 8) == nullptr);
      pass();
      for (const auto &a : acknowledged) CHECK(a.second);
      CHECK(box.unsent() == 0 && box.admit(stored(2, bytes(gasNumber(99)))) == Admit::STORED);
    }
  }
}

static void outboxStartTests() {
  static Outbox box;
  const auto record = stored(2, bytes(gasNumber(1)));
  // Power loss at each step of the creation, also during the repair itself.
  for (unsigned first = 0; first < 5; ++first) {
    for (unsigned second = 0; second < 7; ++second) {
      PowerFile p;
      p.left = first;
      const char *error = box.begin(p, 16);
      CHECK(error && Outbox::retryable(error) && !box.online());
      p.left = second;
      error = box.begin(p, 16);
      CHECK(!error || !box.online());
      p.left = UINT32_MAX;
      CHECK(box.begin(p, 16) == nullptr && box.admit(record) == Admit::STORED);
    }
  }
  // Any sign of earlier use keeps the file and the error.
  for (unsigned sign = 0; sign < 4; ++sign) {
    PowerFile p;
    p.inner.create(5 * kSlotBytes);
    if (sign == 0) p.inner.cursorExists = true;
    if (sign == 1) p.inner.last = 3;
    if (sign == 2) p.inner.metadata.resize(16);
    if (sign == 3) p.inner.data[4 * kSlotBytes] = 'G';
    const auto before = p.inner.data;
    CHECK(!strcmp(box.begin(p, 16), "outbox_size_mismatch") && p.inner.data == before && p.inner.exists);
  }
  PowerFile large;
  large.inner.create(17 * kSlotBytes);
  CHECK(!strcmp(box.begin(large, 16), "outbox_size_mismatch") && !Outbox::retryable("outbox_size_mismatch"));
  CHECK(!Outbox::retryable("outbox_active_range_invalid") && !Outbox::retryable("outbox_missing_with_sequence"));
  // The repair of a short file fails once. That is no reason to stay offline.
  for (const bool readFails : {false, true}) {
    PowerFile p;
    p.inner.create(5 * kSlotBytes);
    p.left = 0;
    p.inner.failRead = readFails;
    const char *error = box.begin(p, 16);
    CHECK(Outbox::retryable(error));
    p.left = UINT32_MAX;
    p.inner.failRead = false;
    CHECK(box.begin(p, 16) == nullptr);
  }
  // One failed open, then a normal attempt in the same boot.
  MemoryFile f;
  CHECK(box.begin(f, 16) == nullptr && box.admit(record) == Admit::STORED);
  f.failOpen = true;
  CHECK(Outbox::retryable(box.begin(f, 16)) && box.admit(record) == Admit::OFFLINE);
  f.failOpen = false;
  CHECK(box.begin(f, 16) == nullptr && box.admit(record) == Admit::ALREADY);
}

static void sinkTests() {
  static Harness h;
  h.begin();
  const auto cp = bytes(checkpoint(DAY, 4, 777.75));
  // Durable: refused until verified, then the identical retry gets the ACK.
  CHECK(h.offer(2, cp) == SinkResult::REFUSED && h.queue.size() == 1);
  CHECK(h.offer(2, cp) == SinkResult::REFUSED && h.queue.size() == 1);  // pending: not queued twice
  CHECK(!adaptive_lora::sinkAcknowledges(SinkResult::REFUSED));
  h.drain();
  CHECK(h.box.stored() == 1 && h.sink.counters().durableStored == 1);
  const SinkResult second = h.offer(2, cp);
  CHECK(second == SinkResult::DUPLICATE && adaptive_lora::sinkAcknowledges(second));
  CHECK(h.offer(2, cp) == SinkResult::DUPLICATE && h.box.stored() == 1);  // lost ACK: still one record
  // Conflicting immutable record with the same identity is refused, never stored.
  CHECK(h.offer(2, bytes(checkpoint(DAY, 4, 1.0))) == SinkResult::REFUSED && h.queue.empty());
  CHECK(h.sink.client(0).conflicts == 1);
  // Same timestamp from a different Client is a different record.
  CHECK(h.offer(3, cp) == SinkResult::REFUSED && h.queue.size() == 1);
  h.drain();
  CHECK(h.offer(3, cp) == SinkResult::DUPLICATE && h.box.stored() == 2);
  // Gas and power from different stations.
  const auto gs = bytes(gas(DAY, 7, 4321.5));
  CHECK(h.offer(4, gs) == SinkResult::REFUSED); h.drain();
  CHECK(h.offer(4, gs) == SinkResult::DUPLICATE);
  CHECK(h.sink.client(2).hasGas && h.sink.client(2).gas.standard == 11.75f && h.sink.client(2).gas.hour == 7);
  // Gateway restart: index from flash, identical retransmission is acknowledged.
  static Outbox rebooted;
  CHECK(rebooted.begin(h.file, 64) == nullptr && rebooted.stored() == 3);
  CHECK(rebooted.lookup(recordKey(2, 0xA1B2C3D4, decodeOrDie(cp)), crc32(cp.data(), cp.size())) == Lookup::SAME);
  // Store failure: the record stays un-ACKed and is queued again on the next offer.
  h.file.failWrite = true;
  const auto cp2 = bytes(checkpoint(DAY, 5, 778.0));
  CHECK(h.offer(2, cp2) == SinkResult::REFUSED); h.drain();
  CHECK(h.sink.counters().storeFailed == 1 && h.offer(2, cp2) == SinkResult::REFUSED && h.queue.size() == 1);
  h.file.failWrite = false; h.drain();
  CHECK(h.offer(2, cp2) == SinkResult::DUPLICATE);
  // Queue full and index busy refuse without fabricating an ACK.
  h.queueLimit = 0;
  CHECK(h.offer(2, bytes(checkpoint(DAY, 6, 779.0))) == SinkResult::REFUSED && h.sink.counters().queueFull == 1);
  h.queueLimit = 4; h.indexBusy = true;
  CHECK(h.offer(2, bytes(checkpoint(DAY, 6, 779.0))) == SinkResult::REFUSED && h.sink.counters().indexBusy == 1);
  h.indexBusy = false;
  // Telemetry: ephemeral, never in the outbox, never replaced by an older one.
  const size_t storedBefore = h.box.stored();
  CHECK(h.offer(2, bytes(telemetry(0x80000001u, 10, 1796145400u, 500.0, false))) == SinkResult::ACCEPTED);
  CHECK(h.queue.empty() && h.box.stored() == storedBefore);
  CHECK(std::isnan(h.sink.client(0).live.current) && !h.sink.client(0).live.currentPresent);  // missing current is not zero
  CHECK(h.offer(2, bytes(telemetry(0x80000001u, 10, 1796145400u, 500.0, false))) == SinkResult::DUPLICATE);
  CHECK(h.offer(2, bytes(telemetry(0x80000001u, 9, 1796145300u, 499.0, false))) == SinkResult::ACCEPTED);
  CHECK(h.sink.client(0).live.sequence == 10 && h.sink.client(0).live.energy == 500.0 && h.sink.client(0).stale == 1);
  CHECK(h.offer(2, bytes(telemetry(0x80000002u, 1, 1796145200u, 498.0, true, 3.5f))) == SinkResult::ACCEPTED);
  CHECK(h.sink.client(0).live.key == 0x80000001u);  // new boot key, older capture: kept newer
  CHECK(h.offer(2, bytes(telemetry(0x80000002u, 2, 1796145500u, 501.0, true, 3.5f))) == SinkResult::ACCEPTED);
  CHECK(h.sink.client(0).live.current == 3.5f && h.sink.client(0).live.energy == 501.0);
  // Status heartbeat: accepted as flags only, no outbox, never touches the live kWh.
  {
    app::Record st; st.kind = app::STATION_STATUS; st.profile = 0;
    st.index = app::STATUS_CLOCK_VALID; st.key = 0x80000003u; st.sequence = 4;
    st.deviceFingerprint = app::deviceFingerprint("dev_source");
    CHECK(st.deviceFingerprint == 0x7c98d70e);
    auto sb = bytes(st);
    CHECK(sb.size() == 17 && sb[13] == 0x0e && sb[14] == 0xd7 && sb[15] == 0x98 && sb[16] == 0x7c);
    auto legacy = sb;
    legacy.resize(13);
    app::Record decoded;
    CHECK(app::decode(legacy.data(), legacy.size(), decoded) && decoded.deviceFingerprint == 0);
    CHECK(!app::decode(sb.data(), 16, decoded));
    const size_t before = h.box.stored();
    CHECK(h.offer(2, legacy) == SinkResult::ACCEPTED);
    CHECK(h.queue.empty() && h.box.stored() == before);
    const auto &c0 = h.sink.client(0);
    CHECK(c0.hasStatus && c0.statusFlags == app::STATUS_CLOCK_VALID && c0.statuses == 1);
    CHECK(!c0.reportsFingerprint && c0.deviceFingerprint == 0);
    CHECK(c0.live.energy == 501.0 && c0.lastReason == SinkReason::STATUS_NEW);
    st.sequence++;
    sb = bytes(st);
    CHECK(h.offer(2, sb) == SinkResult::ACCEPTED && c0.reportsFingerprint && c0.deviceFingerprint == 0x7c98d70e);
    CHECK(h.offer(2, legacy) == SinkResult::ACCEPTED && c0.deviceFingerprint == 0x7c98d70e);
    CHECK(h.offer(2, sb) == SinkResult::DUPLICATE && h.sink.client(0).lastReason == SinkReason::STATUS_REPEAT);
    CHECK(h.box.admit(stored(2, sb)) == Admit::INVALID);  // never durable
    auto badStatus = sb; badStatus[4] = 0x80;
    CHECK(h.offer(2, badStatus) == SinkResult::REFUSED);
  }
  // Invalid bytes and an unregistered source are refused.
  const uint8_t junk[] = {0x4D, 1, 9, 0};
  adaptive_lora::PayloadDelivery p; p.source = 2; p.bytes = junk; p.size = sizeof(junk);
  CHECK(StationSink::deliver(&h.sink, p) == SinkResult::REFUSED && h.sink.client(0).invalid == 2);
  CHECK(h.offer(9, cp) == SinkResult::REFUSED && h.sink.counters().unregistered == 1);
  CHECK(h.offer(1, cp) == SinkResult::REFUSED);  // The Gateway's own ID is never a Client.
  // Registry IDs skip the Gateway ID.
  CHECK(h.sink.client(0).id == 2 && h.sink.client(3).id == 5);
  CHECK(h.sink.client(4).id == 0);  // Outside the provisioned registry: empty, never another Client.
}

// ---------------------------------------------------------- provisioning
static std::string hex(const uint8_t *b, size_t n) {
  static const char *d = "0123456789abcdef"; std::string s;
  for (size_t i = 0; i < n; ++i) { s += d[b[i] >> 4]; s += d[b[i] & 15]; }
  return s;
}
// Synthetic, public test credential: a fixed private scalar, never for an installation.
static std::string gatewayCsv(uint16_t clients, uint8_t ceiling = 32, bool bound = true, uint8_t role = 1,
                              const char *floor = nullptr, int digestFlip = -1) {
  using namespace adaptive_lora;
  DeviceConfig c; c.role = DeviceRole::GATEWAY; c.networkId = 7; c.gatewayId = 1; c.nodeId = 1;
  c.payloadCeiling = ceiling; c.workload = Workload::APPLICATION;
  c.site.profile = regulatory::ProfileId::US_FCC_15_249;
  c.site.revision = regulatory::find(c.site.profile)->revision;
  c.site.antennaGainDdbi = regulatory::kMinAntennaGainDdbi; c.site.feederLossDdb = regulatory::kMaxFeederLossDdb;
  uint8_t device[kConfigBlobSize];
  if (!encodeConfig(c, device, sizeof(device))) std::abort();
  std::vector<uint8_t> rec;
  const char *magic = bound ? "AL08" : "AL07";
  rec.insert(rec.end(), magic, magic + 4);
  rec.push_back(role); rec.push_back(7); rec.push_back(0); rec.push_back(1); rec.push_back(0);
  rec.push_back(1); rec.push_back(0); rec.push_back(uint8_t(clients));
  for (int i = 0; i < 16; ++i) rec.push_back(uint8_t(0x30 + i));  // generation
  for (int i = 0; i < 32; ++i) rec.push_back(uint8_t(i == 31 ? 7 : 0x11));  // valid P-256 scalar (test only)
  for (uint16_t k = 0; k < clients; ++k) for (int i = 0; i < 16; ++i) rec.push_back(uint8_t(k * 17 + i + 1));
  if (bound) {
    uint8_t digest[32]; networkProfileDigest(c, digest);
    if (digestFlip >= 0) digest[digestFlip] ^= 1;
    rec.insert(rec.end(), digest, digest + 32);
  }
  std::string s = "key,type,encoding,value\r\nalora_v7cfg,namespace,,\r\ndevice,data,hex2bin," + hex(device, sizeof(device)) +
      "\r\nalora_sec,namespace,,\r\nv7,data,hex2bin," + hex(rec.data(), rec.size()) + "\r\n";
  if (floor) s += std::string("alora_ses,namespace,,\r\ngateway,data,hex2bin,") + floor + "\r\n";
  return s;
}
static int entropy(void *, unsigned char *b, size_t n) { for (size_t i = 0; i < n; ++i) b[i] = uint8_t(i * 29 + 3); return 0; }

static void provisioningTests() {
  static GatewayBundle b;
  std::string csv = gatewayCsv(4, 32, true, 1, "05000000");
  CHECK(parseGatewayCsv(csv.data(), csv.size(), b) == nullptr);
  CHECK(b.clients == 4 && b.hasFloor && b.floor == 5 && b.recordSize == gatewayRecordSize(4));
  static adaptive_lora::SecureLink link;
  BundleStorage storage(b);
  const char *loaded = link.load(storage, b.config, entropy);
  CHECK(loaded == nullptr && link.population() == 4 && link.profileBound());
  csv = gatewayCsv(4, 31); CHECK(!strcmp(parseGatewayCsv(csv.data(), csv.size(), b), "gateway_payload_ceiling_must_be_32"));
  csv = gatewayCsv(4, 32, false); CHECK(!strcmp(parseGatewayCsv(csv.data(), csv.size(), b), "gateway_requires_al08_credential"));
  csv = gatewayCsv(4, 32, true, 2); CHECK(!strcmp(parseGatewayCsv(csv.data(), csv.size(), b), "credential_role_not_gateway"));
  csv = gatewayCsv(4, 32, true, 1, nullptr, 0); CHECK(!strcmp(parseGatewayCsv(csv.data(), csv.size(), b), "security_profile_mismatch"));
  csv = gatewayCsv(128); CHECK(parseGatewayCsv(csv.data(), csv.size(), b) == nullptr && b.clients == 128);
  csv = gatewayCsv(4); csv.replace(csv.find("device,"), 7, "devicx,");
  CHECK(parseGatewayCsv(csv.data(), csv.size(), b) != nullptr);
  csv = gatewayCsv(4); csv.insert(csv.find("v7,"), "v7,data,hex2bin,00\r\n");
  CHECK(parseGatewayCsv(csv.data(), csv.size(), b) != nullptr);
  const char clientCsv[] = "key,type,encoding,value\nalora_v7cfg,namespace,,\ndevice,data,hex2bin,00\n";
  CHECK(parseGatewayCsv(clientCsv, sizeof(clientCsv) - 1, b) != nullptr);
}

static void europeTests() {
  using namespace adaptive_lora;
  // Owner patch: the Heltec V3.4 HF band is 863-928 MHz.
  CHECK(board::validFrequency(868100) && board::validFrequency(915000) && !board::validFrequency(862000));
  gw::adaptive::PairingSettings eu;
  eu.profile = regulatory::ProfileId::EU_868_SRD;
  eu.frequency = 868100;
  eu.power = 10;
  eu.antenna = 30;
  eu.feeder = 3;
  eu.capacity = 2;
  DeviceConfig c;
  const char *error = gw::adaptive::wizardConfig(eu, c);
  if (error) std::printf("EU_868_SRD 868.100 MHz refused: %s\n", error);
  CHECK(error == nullptr);
  eu.frequency = 867000;                                     // outside the EU_868_SRD channel
  CHECK(gw::adaptive::wizardConfig(eu, c) != nullptr);
  eu.frequency = 868100;
  eu.power = 22;                                             // above the 16.1 dBm EIRP limit
  CHECK(gw::adaptive::wizardConfig(eu, c) != nullptr);
  gw::adaptive::PairingSettings us;                          // existing profiles unchanged
  us.profile = regulatory::ProfileId::US_FCC_15_249;
  us.frequency = 915000;
  us.power = -9;
  CHECK(gw::adaptive::wizardConfig(us, c) == nullptr);
}

static void accessTests() {
  namespace ac = gw::access;
  CHECK(!ac::valid("short") && !ac::valid("has space1") && !ac::valid(nullptr));
  CHECK(ac::valid("factory-pass-01"));
  std::string longest(63, 'x'), tooLong(64, 'x');
  CHECK(ac::valid(longest.c_str()) && !ac::valid(tooLong.c_str()));
  ac::Settings in, out;
  strcpy(in.ap, "factory-pass-01");
  strcpy(in.code, "another-code-22");
  uint8_t rec[ac::kRecordMax];
  const size_t n = ac::encode(in, rec);
  CHECK(n && ac::decode(rec, n, out) && !strcmp(out.ap, in.ap) && !strcmp(out.code, in.code));
  rec[6] ^= 1;
  ac::Settings bad;
  CHECK(!ac::decode(rec, n, bad));                       // CRC catches a flipped byte
  CHECK(!ac::decode(rec, n - 1, bad));                   // truncated record
  ac::Settings invalid;
  strcpy(invalid.ap, "short");
  strcpy(invalid.code, "another-code-22");
  CHECK(ac::encode(invalid, rec) == 0);                  // never stores an unusable password
}

static void websiteTests() {
  using namespace gw::adaptive::website;
  Card card{};
  strcpy(card.identity.device, "dev_source");
  strcpy(card.identity.meter, "meter_test");
  strcpy(card.identity.profile, fort::profiles::get(7).key);
  strcpy(card.plant, "TEST");
  strcpy(card.name, "Test meter");
  strcpy(card.location, "Bench \"A\"");
  card.node = 2;
  card.fingerprint = 0x7c98d70e;
  uint8_t cache[1024]{};
  const size_t count = encodeCard(card, cache + kCacheHeader, sizeof(cache) - kCacheHeader - kCacheFooter);
  const size_t size = kCacheHeader + count + kCacheFooter;
  CHECK(count > 0);
  sealCache(cache, size, 0xaabbccdd, 0x11223344);
  CHECK(get32(cache + 8) == 0x11223344 && validCache(cache, size, 0xaabbccdd));
  CHECK(!validCache(cache, size, 0xaabbccde) && !validCache(cache, size - 1, 0xaabbccdd));
  Card saved;
  memset(saved.identity.device, 'x', sizeof(saved.identity.device));
  CHECK(decodeCard(cache + kCacheHeader, count, saved) == count &&
        !strcmp(saved.identity.device, card.identity.device) && !strcmp(saved.name, card.name) &&
        !strcmp(saved.location, card.location) && saved.node == 2 && saved.fingerprint == 0x7c98d70e &&
        !memcmp(&saved.identity, &card.identity, sizeof(card.identity)));
  cache[kCacheHeader + 12] ^= 1;
  CHECK(!validCache(cache, size, 0xaabbccdd));
  card.node = 129;
  CHECK(!encodeCard(card, cache, sizeof(cache)));

  fort::iot::Event event;
  auto live = telemetry(0x80000001u, 2, 1765166400u, 123.5, false);
  live.profile = 7;
  CHECK(app::toWebsiteEvent(live, card.identity, event));
  char body[1024];
  const char expected[] = "{\"action\":\"ingest\",\"lora_node_id\":2,\"event\":{"
      "\"schema_version\":1,\"event_id\":\"live_80000001_00000002\",\"device_id\":\"dev_source\","
      "\"meter_id\":\"meter_test\",\"meter_profile\":\"schneider-pm5100-dr\",\"event_type\":\"telemetry\","
      "\"captured_at\":\"2025-12-08T04:00:00Z\",\"quality\":\"valid\",\"readings\":{\"active_energy_kwh\":\"123.500000\"}}}";
  CHECK(ingestRequest(2, event, body, sizeof(body)) == sizeof(expected) - 1 && !strcmp(body, expected));
  CHECK(!ingestRequest(1, event, body, sizeof(body)) && !ingestRequest(2, event, body, 20));
  struct ReplyCase { int status; const char *code, *receipt; Delivery action; };
  for (const auto &c : {
      ReplyCase{200, "", event.id, Delivery::Consume}, {201, "", event.id, Delivery::Consume},
      {200, "", "wrong_receipt", Delivery::Retry}, {201, "", "", Delivery::Retry},
      {400, "INVALID_IOT_EVENT", "", Delivery::Reject}, {409, "EVENT_CONFLICT", "", Delivery::Reject},
      {400, "", "", Delivery::Retry}, {409, "NODE_TAKEN", "", Delivery::Retry},
      {425, "IOT_EVENT_TOO_EARLY", "", Delivery::HoldRecord}, {425, "", "", Delivery::Retry},
      {403, "anything", "", Delivery::HoldNode}, {404, "", "", Delivery::HoldNode},
      {503, "IOT_GAS_NOT_READY", "", Delivery::HoldNode}, {503, "", "", Delivery::Retry},
      {0, "", "", Delivery::Retry}, {408, "", "", Delivery::Retry}, {429, "", "", Delivery::Retry},
      {401, "", "", Delivery::Retry}, {202, "", "", Delivery::Retry}, {415, "", "", Delivery::Retry},
      {500, "", "", Delivery::Retry}, {307, "", "", Delivery::Retry}, {413, "", "", Delivery::Retry},
  }) CHECK(delivery(c.status, c.code, c.receipt, event.id) == c.action);
  for (const auto *value : {"<html>ok</html>", "{\"event_id\":\"expected\"", "{}{}"})
    CHECK(!singleJsonObject(reinterpret_cast<const uint8_t *>(value), strlen(value)));
  const char validReceipt[] = " { \"event_id\":\"x}x\" } \r\n";
  CHECK(singleJsonObject(reinterpret_cast<const uint8_t *>(validReceipt), sizeof(validReceipt) - 1));
  CHECK(bindIntent(false, Bound::No, false) == BindIntent::Send);  // No candidate-list lookup.
  CHECK(bindIntent(false, Bound::Yes, true) == BindIntent::AlreadySatisfied);
  CHECK(bindIntent(false, Bound::Yes, false) == BindIntent::NodeOccupied);
  CHECK(bindIntent(true, Bound::Yes, true) == BindIntent::Send);
  CHECK(bindIntent(true, Bound::Yes, false) == BindIntent::AlreadySatisfied);
  CHECK(bindIntent(true, Bound::No, false) == BindIntent::AlreadySatisfied);
  // An index that is not loaded or a row that cannot be read is not "no card".
  CHECK(boundState(true, true, false, false) == Bound::No && boundState(true, true, true, true) == Bound::Yes);
  CHECK(boundState(true, false, false, false) == Bound::Unknown);
  CHECK(boundState(true, true, true, false) == Bound::Unknown);
  CHECK(boundState(false, false, false, false) == Bound::No);  // no website: Clients can be removed
  for (bool unbind : {false, true}) CHECK(bindIntent(unbind, Bound::Unknown, false) == BindIntent::Unknown);
  for (bool pending : {false, true}) {
    CHECK(removal(Bound::Unknown, pending) == Removal::Refuse);
    CHECK(removal(Bound::Yes, pending) == Removal::UnbindCard);
  }
  CHECK(removal(Bound::No, true) == Removal::UnbindRequested && removal(Bound::No, false) == Removal::DropRequest);

  CHECK(retryAfterSeconds("120") == 120 && retryAfterSeconds("0") == 0);
  CHECK(retryAfterSeconds("") == UINT32_MAX && retryAfterSeconds("junk") == UINT32_MAX &&
        retryAfterSeconds("9999999999999") == UINT32_MAX);
  ForwardingHolds holds;
  StoredRecord first{}, next{}, other{};
  first.client = next.client = 2; first.sequence = 1; next.sequence = 2;
  other.client = 3; other.sequence = 3;
  holds.deferRecord(first.sequence, 2, 100, 68);
  CHECK(!holds.ready(first, 167) && holds.ready(first, 168) && holds.ready(next, 100));
  holds.deferRecord(next.sequence, 2, 100);
  CHECK(!holds.ready(next, 159) && holds.ready(next, 160));
  holds.holdNode(2);
  CHECK(!holds.ready(first, 200) && !holds.ready(next, 200) && holds.ready(other, 100));
  holds.synced();
  CHECK(holds.ready(first, 200) && !holds.ready(first, 167));
  holds.holdNode(2);
  holds.retryNode(2);
  CHECK(holds.ready(first, 200));
  // Bounded record holds: a full table drops the hold that expires first,
  // and a cursor advance clears every hold at or below it.
  ForwardingHolds bounded;
  const uint32_t cap = uint32_t(ForwardingHolds::kRecordHolds);
  for (uint32_t seq = 1; seq <= cap; ++seq) bounded.deferRecord(seq, 2, 1000, 100 + seq);
  CHECK(bounded.until(1) == 1101 && bounded.until(cap) == 1100 + cap);
  bounded.deferRecord(cap + 1, 2, 1000, 500);
  CHECK(bounded.until(1) == 0 && bounded.until(2) == 1102 && bounded.until(cap + 1) == 1500);
  bounded.deferRecord(2, 2, 1000);  // second refusal: the delay doubles
  CHECK(bounded.until(2) == 1120);
  bounded.releasedThrough(1, 10);
  CHECK(bounded.until(2) == 0 && bounded.until(10) == 0 && bounded.until(11) == 1111);
  bounded.released(11);
  CHECK(bounded.until(11) == 0 && bounded.until(cap + 1) == 1500);
  bounded.deferRecord(0, 2, 1000, 10);
  CHECK(bounded.until(0) == 0);
  uint32_t delay = 0;
  Backoff backoff;
  uint64_t now = 100;
  CHECK(backoff.ready(now));
  for (uint32_t next : {2, 4, 8, 16, 32, 64, 128, 256, 300, 300}) {
    delay = retrySeconds(delay);
    CHECK(delay == next);
    backoff.retry(now);
    CHECK(!backoff.ready(now));
    CHECK(!backoff.ready(now + next - 1));
    CHECK(backoff.ready(now + next));
    now += next;
  }
  backoff.reset();
  CHECK(backoff.ready(now));
  backoff.retry(now, 60);
  CHECK(!backoff.ready(now + 59) && backoff.ready(now + 60));
  backoff.retry(now + 60);
  CHECK(!backoff.ready(now + 63) && backoff.ready(now + 64));

  // `Retry-After` comes from outside: one bad answer must not stop the uplink for a year.
  const auto waits = [](const char *header) {
    ForwardingHolds none;
    RefusalStreak streak;
    StoredRecord record{};
    record.sequence = 1; record.client = 2;
    const Verdict v = judge(none, streak, record, Delivery::Retry, 503, retryAfterSeconds(header), 1000);
    Backoff path;
    if (v.wait) path.retry(1000, v.minimum);
    uint64_t end = 1000;
    while (end < 1000 + 10000 && !path.ready(end)) ++end;
    return uint32_t(end - 1000);
  };
  CHECK(waits("31536000") == 3600 && waits("4294967294") == 3600 && waits("3601") == 3600);
  CHECK(waits("3600") == 3600 && waits("120") == 120);
  CHECK(waits("junk") == 2 && waits("") == 2 && waits("Fri, 31 Dec 2027 23:59:59 GMT") == 2);
}

// The operator releases exported records by hand when no website is configured.
static void recordExportTests() {
  struct GapFile final : OutboxFile {  // one slot that cannot be read
    MemoryFile inner;
    size_t bad = SIZE_MAX;
    FileStatus open(size_t &size) override { return inner.open(size); }
    bool create(size_t n) override { return inner.create(n); }
    bool read(size_t at, uint8_t *b, size_t n) override { return at / kSlotBytes != bad && inner.read(at, b, n); }
    bool write(size_t at, const uint8_t *b, size_t n) override { return inner.write(at, b, n); }
    bool readState(size_t i, uint8_t *b, size_t n) override { return inner.readState(i, b, n); }
    bool writeState(size_t i, const uint8_t *b, size_t n) override { return inner.writeState(i, b, n); }
    FileStatus readLast(uint32_t &v) override { return inner.readLast(v); }
    bool writeLast(uint32_t v) override { return inner.writeLast(v); }
    FileStatus readCursor(uint32_t &v) override { return inner.readCursor(v); }
    bool writeCursor(uint32_t v) override { return inner.writeCursor(v); }
  } f;
  static Outbox box;
  static RecordPage page;
  ReadOut readOut;
  size_t described = 0;
  const auto load = [&](uint32_t after) { readRecordPage(box, after, page, readOut, [&](RecordPage &, size_t) { ++described; }); };
  CHECK(box.begin(f, 64) == nullptr);
  load(0);
  CHECK(page.ok && !page.count && readOut.covers(0) && !readOut.covers(1));
  for (uint32_t i = 0; i < 20; ++i) CHECK(box.admit(stored(2, bytes(checkpoint(DAY + i, 0, 500)))) == Admit::STORED);
  CHECK(!readOut.covers(1));  // no page has shown it
  load(0);
  CHECK(page.count == 16 && described == 16 && page.records[15].sequence == 16 && readOut.covers(16) && !readOut.covers(17));
  load(18);  // a page behind a gap does not count
  CHECK(page.count == 2 && page.records[0].sequence == 19 && readOut.covers(16) && !readOut.covers(17));
  load(16);
  CHECK(page.count == 4 && readOut.covers(20));
  // A record that arrives later is not released with the others.
  CHECK(box.admit(stored(2, bytes(checkpoint(DAY + 20, 0, 500)))) == Admit::STORED && !readOut.covers(21));
  CHECK(box.consume(20));

  // Record 23 cannot be read: the page names it and the release ends before it.
  for (uint32_t i = 21; i < 25; ++i) CHECK(box.admit(stored(2, bytes(checkpoint(DAY + i, 0, 500)))) == Admit::STORED);
  f.bad = 22;
  described = 0;
  load(20);
  CHECK(page.count == 5 && described == 4 && page.records[2].sequence == 23 && !page.records[2].length);
  CHECK(page.records[3].sequence == 24 && page.records[3].length);
  CHECK(readOut.covers(22) && !readOut.covers(23) && !readOut.covers(25));
  // The same when it was not readable at the start and is the first one that waits.
  CHECK(box.consume(22));
  static Outbox again;
  CHECK(again.begin(f, 64) == nullptr);
  ReadOut fresh;
  readRecordPage(again, 22, page, fresh, [](RecordPage &, size_t) {});
  CHECK(page.count == 3 && page.records[0].sequence == 23 && !page.records[0].length && !fresh.covers(23));
  // After the next good read, or when it is given up as lost, the release goes on.
  SlotState state;
  state.retired = Retired::Lost;
  CHECK(again.updateState(23, state));
  readRecordPage(again, 22, page, fresh, [](RecordPage &, size_t) {});
  CHECK(page.count == 2 && page.records[0].sequence == 24 && fresh.covers(25));
  f.bad = SIZE_MAX;
  load(22);
  CHECK(page.count == 3 && page.records[0].length && readOut.covers(25));
}

static void websiteDurableTests() {
  using namespace gw::adaptive::website;
  static Outbox box, restarted;
  MemoryFile f;
  CHECK(box.begin(f, 256) == nullptr);
  const auto first = bytes(checkpoint(DAY, 0, 500));
  auto record = stored(2, first);
  record.identityTag = 0x12345678;
  CHECK(box.admit(record) == Admit::STORED);
  const uint32_t generation = record.generation;
  CHECK(!quarantined(record, 0, generation, 0x12345678));
  CHECK(quarantined(record, 0, generation, 0xabcdef01));

  // All records after a held head can finish and persist across a restart.
  for (uint32_t i = 0; i < 81; ++i) {
    record = stored(3, bytes(checkpoint(DAY + i, 0, 500 + i)));
    record.identityTag = 0xabcdef01;
    CHECK(box.admit(record) == Admit::STORED);
  }
  for (uint32_t seq = box.lastSequence(); seq > 1; --seq) {
    SlotState state;
    state.retired = Retired::Accepted;
    CHECK(box.updateState(seq, state));
  }
  CHECK(restarted.begin(f, 256) == nullptr && restarted.consumed() == 0);
  unsigned reposts = 0;
  for (uint32_t seq = 2; seq <= restarted.lastSequence(); ++seq) {
    SlotState state;
    if (!restarted.readState(seq, state) || state.retired == Retired::None) ++reposts;
  }
  CHECK(reposts == 0 && restarted.lastSequence() == 82);

  // A same-tag, wrong-profile record stays intact and can be resolved even after reboot.
  CHECK(restarted.read(1, record));
  const fort::iot::Binding wrongProfile{"dev", "meter", "not_the_archived_profile"};
  fort::iot::Binding rightProfile{"dev", "meter", {}};
  strcpy(rightProfile.profile, fort::profiles::get(0).key);
  fort::iot::Event event;
  CHECK(!buildDurableEvent(record, wrongProfile, event));
  CHECK(buildDurableEvent(record, rightProfile, event));
  SlotState profileHold;
  profileHold.profileMismatch = true;
  CHECK(restarted.updateState(1, profileHold));
  CHECK(restarted.begin(f, 256) == nullptr && restarted.readState(1, profileHold));
  CHECK(!strcmp(quarantineReason(record, profileHold, generation, record.identityTag), "record_profile_mismatch"));
  CHECK(resolveQuarantined(restarted, record, profileHold, generation, record.identityTag, record.identityTag,
                            false, false) == Resolution::Ineligible);
  CHECK(resolveQuarantined(restarted, record, profileHold, generation, record.identityTag, 0, true) ==
        Resolution::Applied);
  CHECK(restarted.readState(1, profileHold) && profileHold.retired == Retired::Discarded);
  CHECK(restarted.read(1, record) && !memcmp(record.bytes, first.data(), first.size()));
  profileHold.retired = Retired::None;
  CHECK(restarted.updateState(1, profileHold));
  CHECK(resolveQuarantined(restarted, record, profileHold, generation, record.identityTag, record.identityTag,
                            false, true) == Resolution::Applied);
  CHECK(restarted.readState(1, profileHold) && !profileHold.profileMismatch);
  CHECK(restarted.updateState(1, {}));

  // The mark is worked out again when the card changes: same device, network and profile.
  const auto recheck = [&](uint32_t network, uint32_t binding, const fort::iot::Binding &card) {
    CHECK(restarted.readState(1, profileHold));
    return recheckProfile(restarted, record, profileHold, network, binding,
                          [&] { return buildDurableEvent(record, card, event); });
  };
  const uint32_t tag = record.identityTag;
  CHECK(recheck(generation, tag, rightProfile) == Resolution::Ineligible);  // no mark
  profileHold = {};
  profileHold.profileMismatch = true;
  CHECK(restarted.updateState(1, profileHold));
  CHECK(recheck(generation, tag, wrongProfile) == Resolution::Ineligible);
  CHECK(recheck(generation, tag + 1, rightProfile) == Resolution::Ineligible);
  CHECK(recheck(generation, 0, rightProfile) == Resolution::Ineligible);
  CHECK(recheck(generation + 1, tag, rightProfile) == Resolution::Ineligible);
  f.failMetadata = true;
  CHECK(recheck(generation, tag, rightProfile) == Resolution::StorageError && profileHold.profileMismatch);
  f.failMetadata = false;
  CHECK(restarted.readState(1, profileHold) && profileHold.profileMismatch);
  CHECK(recheck(generation, tag, rightProfile) == Resolution::Applied && !profileHold.profileMismatch);
  CHECK(restarted.begin(f, 256) == nullptr && restarted.readState(1, profileHold));
  CHECK(!quarantineReason(record, profileHold, generation, tag));  // sent again, also after a restart
  profileHold.profileMismatch = true;
  profileHold.retired = Retired::Discarded;  // a finished record stays finished
  CHECK(restarted.updateState(1, profileHold));
  CHECK(recheck(generation, tag, rightProfile) == Resolution::Ineligible && profileHold.retired == Retired::Discarded);
  CHECK(restarted.updateState(1, {}));

  // One Client in each scan. A failed read is tried again and stops no other Client.
  {
    struct Mark { uint16_t node; bool fits, marked; };
    std::vector<Mark> marks;
    for (uint16_t i = 0; i < 90; ++i) marks.push_back({uint16_t(i % 2 ? 128 : 5), i % 3 != 0, true});
    marks.push_back({7, true, true});
    ProfileRecheck profiles;
    bool broken = true;  // the card of Client 5
    unsigned scans = 0, paced = 0;
    const auto scan = [&] {
      ProfileRecheck::Pass pass;
      uint16_t card = 0;
      for (auto &m : marks) {
        if (!m.marked || !profiles.checks(m.node, pass)) continue;
        CHECK(!card || card == m.node);
        card = m.node;
        if (m.node == 5 && broken) { pass.failed = true; continue; }
        if (m.fits) { m.marked = false; ++pass.released; }
      }
      CHECK(pass.released <= ProfileRecheck::kReleases);
      ++scans;
      if (!profiles.finish(pass)) ++paced;
    };
    const auto left = [&](uint16_t node) {
      size_t n = 0;
      for (const auto &m : marks) n += m.node == node && m.marked && m.fits;
      return n;
    };
    while (!paced || left(7) || left(128)) { scan(); if (scans > 20) break; }
    CHECK(scans <= 6 && !left(7) && !left(128) && left(5) == 30);
    broken = false;
    for (int i = 0; i < 12; ++i) scan();
    CHECK(!left(5));
    ProfileRecheck::Pass idle;
    CHECK(!profiles.checks(5, idle) && !profiles.checks(128, idle) && !profiles.finish(idle));  // done until a card changes
    for (const auto &m : marks) CHECK(m.marked == !m.fits);
  }

  SlotState head;
  CHECK(restarted.readState(1, head) && head.retired == Retired::None);
  CHECK(restarted.read(1, record) && record.identityTag == 0x12345678);
  CHECK(resolveQuarantined(restarted, record, head, generation, 0xabcdef01, 0x12345678, false) == Resolution::Ineligible);
  f.failMetadata = true;
  CHECK(resolveQuarantined(restarted, record, head, generation, 0xabcdef01, 0xabcdef01, false) == Resolution::StorageError);
  CHECK(restarted.readState(1, head) && !head.attachment && head.retired == Retired::None);
  f.failMetadata = false;
  CHECK(resolveQuarantined(restarted, record, head, generation, 0xabcdef01, 0xabcdef01, false) == Resolution::Applied);
  CHECK(restarted.readState(1, head) && head.attachment == 0xabcdef01 &&
        !quarantined(record, head.attachment, generation, 0xabcdef01));
  CHECK(resolveQuarantined(restarted, record, head, generation, 0x87654321, 0, true) == Resolution::Applied);
  CHECK(restarted.readState(1, head) && head.retired == Retired::Discarded);
  uint32_t end = restarted.consumed();
  for (uint32_t seq = end + 1; seq <= restarted.lastSequence(); ++seq) {
    SlotState state;
    if (restarted.readState(seq, state)) end = Outbox::contiguousRelease(end, seq, state.retired);
  }
  CHECK(end == 82 && restarted.consume(end));

  // Verify NVS persistence before using a new fallback tag.
  IdentityState identity{generation, 0x12345678, true};
  CHECK(!rememberFingerprint(identity, generation, 0xabcdef01, [](const void *, size_t) { return false; }));
  CHECK(identity.fingerprint == 0x12345678 && restarted.consumed() == 82);
  CHECK(rememberFingerprint(identity, generation, 0xabcdef01, [&](const void *data, size_t size) {
    const auto *value = static_cast<const uint8_t *>(data);
    return size == 8 && get32(value) == generation && get32(value + 4) == 0xabcdef01;
  }));
  CHECK(identity.fingerprint == 0xabcdef01);

  // Legacy rings have the same size and their original CRC layout is readable.
  MemoryFile legacy;
  CHECK(legacy.create(8 * kSlotBytes));
  uint8_t slot[kSlotBytes];
  record = stored(2, first);
  record.sequence = 1;
  encodeSlot(record, slot);
  slot[2] = 1;
  memset(slot + 58, 0, 6);
  put32(slot + 54, crc32(slot, 54));
  CHECK(legacy.write(0, slot, sizeof(slot)));
  CHECK(box.begin(legacy, 8) == nullptr && box.lastSequence() == 1);
  CHECK(box.read(1, record) && !record.identityTag && quarantined(record, 0, generation, 0xabcdef01));
  record.identityTag = 0xabcdef01;
  CHECK(box.admit(record) == Admit::STORED); // New identity in a reused node and capture slot.
  CHECK(legacy.last == 2);
  legacy.data[kSlotBytes + 24] ^= 1; // CRC failure in an acknowledged last slot.
  CHECK(box.inspect(2, record) == SlotRead::Damaged);
  SlotState damaged;
  CHECK(box.readState(2, damaged));
  CHECK(box.noteDamaged(2, damaged) && box.noteDamaged(2, damaged) && box.noteDamaged(2, damaged));
  CHECK(damaged.failedReads == 3 && damaged.retired == Retired::None && !damaged.failedOnTwoBoots);
  CHECK(restarted.begin(legacy, 8) == nullptr && restarted.lastSequence() == 2);
  CHECK(restarted.readState(2, damaged) && damaged.failedReads == 3);
  CHECK(restarted.inspect(2, record) == SlotRead::Damaged && restarted.noteDamaged(2, damaged) &&
        damaged.failedOnTwoBoots && damaged.retired == Retired::Lost);
  CHECK(restarted.consumed() == 0);

  MemoryFile quota;
  CHECK(box.begin(quota, 8) == nullptr);
  for (unsigned i = 0; i < 4; ++i)
    CHECK(box.admit(stored(2, bytes(checkpoint(DAY + i, 0, 500 + i)))) == Admit::STORED);
  CHECK(box.admit(stored(2, bytes(checkpoint(DAY + 4, 0, 504)))) == Admit::NOT_ADMITTED);
  CHECK(box.admit(stored(3, first)) == Admit::STORED && box.lastSequence() == 5);
}

// Forwarding against a simulated server: the storage task's window, the order,
// the verdict and the shared backoff.
struct ForwardingRun {
  website::ForwardingHolds holds;
  website::RefusalStreak streak;
  website::Backoff retry;
  unsigned requests = 0;
  uint64_t uptime = website::ForwardingHolds::kSettled;  // at second 0 of the run; 0 for a fresh start
  std::vector<StoredRecord> waiting;
  std::vector<uint32_t> accepted, rejected;
  template <typename Server>
  void run(uint64_t from, uint64_t until, Server server) {
    using namespace website;
    for (uint64_t second = from; second < until; ++second) {
      const uint64_t now = uptime + second;
      if (!retry.ready(now)) continue;
      ForwardingWindow window;
      window.begin(holds.round());
      uint8_t order[kWindow];
      for (const auto &r : waiting) if (holds.ready(r, now)) window.offer(r);
      if (!window.count) continue;
      holds.order(window.rows, window.count, order);
      const StoredRecord r = window.rows[order[0]];
      ++requests;
      const std::pair<int, const char *> answer = server(r);
      const Delivery action = delivery(answer.first, answer.second, answer.first == 201 ? "event" : "", "event");
      const Verdict v = judge(holds, streak, r, action, answer.first, UINT32_MAX, now);
      if (v.retire != Retired::None) {
        (v.retire == Retired::Accepted ? accepted : rejected).push_back(r.sequence);
        for (size_t i = 0; i < waiting.size(); ++i)
          if (waiting[i].sequence == r.sequence) { waiting.erase(waiting.begin() + long(i)); break; }
        retry.reset();
      } else if (v.wait) retry.retry(now, v.minimum);
    }
  }
  void add(uint32_t sequence, uint16_t client) {
    StoredRecord r; r.sequence = sequence; r.client = client;
    waiting.push_back(r);
  }
};

static void bindingRowsTests() {
  using namespace website;
  using Action = BindingRows::Action;
  {
    BindingRows rows;  // bad row of a known node: only that node keeps its old binding
    CHECK(rows.row(2, true) == Action::Store && rows.row(3, false) == Action::KeepPrevious);
    CHECK(rows.row(4, true) == Action::Store && rows.row(4, true) == Action::Skip && rows.skipped() == 2);
    CHECK(!rows.keepsMissing(3) && !rows.keepsMissing(5));  // 5 was unbound on the website
  }
  for (uint16_t node : {uint16_t(0), uint16_t(1), uint16_t(kLastNode + 1)}) {
    BindingRows rows;  // the row could belong to any node that is missing
    CHECK(rows.row(2, true) == Action::Store && rows.row(node, false) == Action::Skip);
    CHECK(!rows.keepsMissing(2) && rows.keepsMissing(5) && !rows.keepsMissing(0) && !rows.keepsMissing(1));
  }
  // The parser reports a row that is too long and continues with the next one.
  struct Reader { const std::string &s; size_t at; int read() { return at < s.size() ? uint8_t(s[at++]) : -1; } };
  const std::string wire = "{\"bindings\":[{\"a\":1},{\"b\":\"" + std::string(kSyncRowMax, 'Z') +
                           "\"},{\"c\":3}],\"candidates\":[]}";
  Reader reader{wire, 0};
  static char row[kSyncRowMax];
  bool unavailable = false, tail = false;
  std::vector<size_t> lengths;
  CHECK(readSync(reader, row, [&](bool bound, const char *, size_t n) { CHECK(bound); lengths.push_back(n); return true; },
                 [](const char *, const char *, size_t) {}, unavailable, tail));
  CHECK(lengths == (std::vector<size_t>{7, 0, 7}) && !unavailable && !tail);
}

// One shared page, a storage task that serves requests in order and may be
// slow, and an answer box that holds the latest ticket.
static void pageTicketTests() {
  struct Job { uint32_t ticket, after; };
  struct Storage {
    std::vector<Job> jobs;
    RecordPage page;
    std::vector<uint32_t> box;
    void serve() {  // one request
      page.oldest = jobs.front().after;
      box = {jobs.front().ticket};
      jobs.erase(jobs.begin());
    }
  };
  {
    // Request A times out and B follows. The answer to A arrives first.
    Storage s;
    PageTickets tickets;
    s.jobs.push_back({tickets.issue(), 100});
    CHECK(!tickets.answered([](uint32_t &) { return false; }));  // the storage task does not answer
    s.jobs.push_back({tickets.issue(), 200});
    CHECK(tickets.answered([&](uint32_t &t) { s.serve(); t = s.box[0]; return true; }));
    CHECK(s.page.oldest == 200 && s.jobs.empty());  // no request is left that could write the page
    // The answer to A was already waiting when B was sent.
    s.jobs.push_back({tickets.issue(), 300});
    s.serve();
    const uint32_t old = s.box[0];
    s.jobs.push_back({tickets.issue(), 400});
    bool first = true;
    CHECK(tickets.answered([&](uint32_t &t) {
      if (first) { first = false; t = old; return true; }
      s.serve(); t = s.box[0]; return true;
    }));
    CHECK(s.page.oldest == 400 && s.jobs.empty());
    // Only the late answer comes: the page must not be read.
    s.jobs.push_back({tickets.issue(), 500});
    s.serve();
    s.jobs.push_back({tickets.issue(), 600});
    first = true;
    CHECK(!tickets.answered([&](uint32_t &t) { if (!first) return false; first = false; t = s.box[0]; return true; }));
  }
  {
    // Any speed of the storage task: a page is read only when it belongs to
    // the request and nothing is left to write it.
    Storage s;
    PageTickets tickets;
    unsigned shown = 0, refused = 0;
    uint32_t seed = 1;
    for (uint32_t after = 1; after <= 5000; ++after) {
      if (s.jobs.size() < 6) {
        s.jobs.push_back({tickets.issue(), after});
        seed = seed * 1103515245u + 12345u;
        unsigned steps = (seed >> 16) % 5;
        const bool ready = tickets.answered([&](uint32_t &t) {
          if (!s.box.empty()) { t = s.box[0]; s.box.clear(); return true; }
          if (!steps || s.jobs.empty()) return false;
          --steps;
          s.serve(); t = s.box[0]; s.box.clear();
          return true;
        });
        if (ready) { ++shown; CHECK(s.page.oldest == after && s.jobs.empty()); }
        else ++refused;
      }
      if (after % 3 == 0 && !s.jobs.empty()) s.serve();  // while no page is being read
    }
    CHECK(shown > 1000 && refused > 100);
  }
}

static void publishedIdentityTests() {
  using namespace website;
  static ReportedIdentity entry;
  constexpr uint32_t generation = 0xA1B2C3D4;
  const auto fails = [](const void *, size_t) { return false; };
  const auto works = [](const void *, size_t) { return true; };
  const auto is = [&](uint32_t g, uint32_t f, bool seen) {
    const IdentityState s = entry.state();
    return s.generation == g && s.fingerprint == f && s.loaded == seen;
  };
  // A first save that fails publishes nothing.
  CHECK(is(0, 0, false) && !rememberIdentity(entry, generation, 0x11, fails) && is(0, 0, false));
  entry.publish({0, 0, true});  // flash holds no identity
  CHECK(is(0, 0, true) && !rememberIdentity(entry, generation, 0x11, fails) && is(0, 0, true));
  // Other tasks do not see the new value while it is being written.
  CHECK(rememberIdentity(entry, generation, 0x11, [&](const void *, size_t) { return is(0, 0, true); }));
  CHECK(is(generation, 0x11, true));
  // A failed change leaves the published identity as it was, and can be repeated.
  CHECK(!rememberIdentity(entry, generation, 0x22, fails) && is(generation, 0x11, true));
  CHECK(!rememberIdentity(entry, generation + 1, 0x11, fails) && is(generation, 0x11, true));
  CHECK(rememberIdentity(entry, generation + 1, 0x22, works) && is(generation + 1, 0x22, true));
  CHECK(rememberIdentity(entry, generation + 1, 0x22, fails));  // unchanged: nothing is written
  CHECK(entry.holds(generation + 1, 0x22) && !entry.holds(generation, 0x22) && !entry.holds(generation + 1, 0x11));
  entry.seen.store(false);  // as at each start: old values are not valid data
  CHECK(!entry.holds(generation + 1, 0x22) && !entry.state().loaded);
  unsigned writes = 0;
  CHECK(rememberIdentity(entry, generation + 1, 0x22, [&](const void *, size_t) { ++writes; return true; }) && writes == 1);
}

static void backlogTests() {
  website::Backlog b;
  CHECK(!b.filling() && !b.oldestAge(1796145327u) && !b.ready());
  b.capacity = kOutboxSlots;
  b.unsent = b.used = 511;
  CHECK(!b.filling());
  // The warning comes long before the first refusal at half of the ring.
  b.unsent = b.used = 512;
  CHECK(b.filling() && b.unsent < kOutboxSlots / 2);
  b.unsent = 10; b.used = 1792;  // finished records behind one that cannot leave
  CHECK(b.filling());
  b.quarantined = 1; b.unbound = 2; b.nodeHeld = 3; b.delayed = 1;
  CHECK(b.ready() == 3);
  b.waiting(4, 5000); b.waiting(5, 4000); b.waiting(6, 6000);
  CHECK(b.oldestNode == 5 && b.oldestAge(4600) == 600 && b.oldestAge(3000) == 0 && b.oldestAge(0) == 0);
}

static void retryScopeTests() {
  using namespace website;
  constexpr uint64_t start = ForwardingHolds::kSettled;
  // Contract section 10.1, plus the codes it does not name.
  struct Case { int status; const char *code; const char *receipt; Retired retire; bool wait, nodeHeld; uint32_t held; };
  for (const Case &c : std::initializer_list<Case>{
      {201, "", "event", Retired::Accepted, false, false, 0}, {200, "", "event", Retired::Accepted, false, false, 0},
      {200, "", "", Retired::None, true, false, 0}, {201, "", "other", Retired::None, true, false, 0},
      {400, "INVALID_IOT_EVENT", "", Retired::Rejected, false, false, 0},
      {409, "EVENT_CONFLICT", "", Retired::Rejected, false, false, 0},
      {425, "IOT_EVENT_TOO_EARLY", "", Retired::None, false, false, 60},
      {403, "", "", Retired::None, false, true, 0}, {403, "ANY", "", Retired::None, false, true, 0},
      {404, "", "", Retired::None, false, true, 0}, {503, "IOT_GAS_NOT_READY", "", Retired::None, false, true, 0},
      {401, "", "", Retired::None, true, false, 0}, {408, "", "", Retired::None, true, false, 0},
      {429, "", "", Retired::None, true, false, 0}, {500, "", "", Retired::None, true, false, 0},
      {502, "", "", Retired::None, true, false, 0}, {503, "", "", Retired::None, true, false, 0},
      {0, "", "", Retired::None, true, false, 0}, {-1, "", "", Retired::None, true, false, 0},
      {302, "", "", Retired::None, true, false, 0},
      {400, "", "", Retired::None, false, false, 60}, {400, "OTHER", "", Retired::None, false, false, 60},
      {409, "OTHER", "", Retired::None, false, false, 60}, {413, "", "", Retired::None, false, false, 60},
      {422, "", "", Retired::None, false, false, 60}, {425, "", "", Retired::None, false, false, 60}}) {
    ForwardingHolds holds;
    StoredRecord r; r.sequence = 5; r.client = 2;
    RefusalStreak streak;
    const Verdict v = judge(holds, streak, r, delivery(c.status, c.code, c.receipt, "event"), c.status, UINT32_MAX, start);
    CHECK(v.retire == c.retire && v.wait == c.wait && holds.nodeHeld(2) == c.nodeHeld);
    CHECK(holds.until(5) == (c.held ? start + c.held : 0));
  }
  {
    // Retry-After is honoured for the path and for the record.
    ForwardingHolds holds;
    StoredRecord r; r.sequence = 5; r.client = 2;
    RefusalStreak streak;
    CHECK(judge(holds, streak, r, Delivery::Retry, 429, 120, 0).minimum == 120);
    judge(holds, streak, r, Delivery::Retry, 422, 300, 1000);
    CHECK(holds.until(5) == 1300);
    // One answer cannot put the record aside for longer than the path.
    judge(holds, streak, r, Delivery::HoldRecord, 425, 31536000, 1000);
    CHECK(holds.until(5) == 1000 + Backoff::kLongestWait);
    // It holds only the refused records. The good ones of the same node go on
    // after the pause of refusing nodes, which has its own delay.
    ForwardingHolds many;
    RefusalStreak refusals;
    for (r.sequence = 1; r.sequence <= 6; ++r.sequence) judge(many, refusals, r, Delivery::HoldRecord, 425, 3600, 1000);
    r.sequence = 20;
    CHECK(!many.ready(r, 1001) && many.ready(r, 1002));
    r.sequence = 5;
    // The delay doubles up to its limit and the record is never given up.
    ForwardingHolds growing;
    for (uint32_t expected : {60, 120, 240, 480, 900, 900}) {
      CHECK(judge(growing, streak, r, Delivery::Retry, 422, UINT32_MAX, 1000).retire == Retired::None);
      CHECK(growing.until(5) == 1000 + expected);
    }
  }
  // Node 2 has many records the server cannot take; node 3 is behind them.
  for (int status : {422, 500, 503}) {
    ForwardingRun run;
    for (uint32_t i = 1; i <= 20; ++i) run.add(i, 2);
    for (uint32_t i = 21; i <= 24; ++i) run.add(i, 3);
    run.run(0, 600, [&](const StoredRecord &r) { return std::make_pair(r.client == 2 ? status : 201, ""); });
    CHECK(run.accepted == (std::vector<uint32_t>{21, 22, 23, 24}) && run.rejected.empty() && run.waiting.size() == 20);
  }
  {
    // One such record does not stop the other records of its own node.
    ForwardingRun run;
    for (uint32_t i = 1; i <= 20; ++i) run.add(i, 2);
    run.run(0, 600, [](const StoredRecord &r) { return std::make_pair(r.sequence == 1 ? 500 : 201, ""); });
    CHECK(run.accepted.size() == 19 && run.waiting.size() == 1 && run.waiting[0].sequence == 1);
    // The server is repaired: the held record leaves as well.
    run.run(600, 1600, [](const StoredRecord &) { return std::make_pair(201, ""); });
    CHECK(run.waiting.empty());
  }
}

// A day with refused records at the front, one attempt every 3 s at most.
// Node 3 gets one good record per hour; node 2 has 20 good ones behind the bad.
static void refusedFrontTests() {
  using namespace website;
  for (const auto &answer : {std::make_pair(425, "IOT_EVENT_TOO_EARLY"), std::make_pair(422, ""),
                             std::make_pair(400, "INVALID_IOT_EVENT"), std::make_pair(500, "")}) {
    for (uint32_t bad : {3, 6, 8, 12, 20, 33, 100}) {
      ForwardingRun run;
      for (uint32_t i = 1; i <= bad + 20; ++i) run.add(i, 2);
      uint64_t added = 0, longest = 0;
      for (uint64_t now = 0; now < 24 * 3600; now += 3) {
        const uint32_t next = bad + 21 + uint32_t(now / 3600);
        if (now && now % 3600 == 0) { run.add(next - 1, 3); added = now; }
        run.run(now, now + 1, [&](const StoredRecord &r) { return r.sequence <= bad ? answer : std::make_pair(201, ""); });
        bool open = false;
        for (const auto &r : run.waiting) open |= r.client == 3;
        if (open) longest = std::max(longest, now - added);
      }
      CHECK(run.accepted.size() == 43 && longest <= 300 && run.requests <= 650);
      // 400 INVALID_IOT_EVENT is final for five records of the node in a row;
      // the others wait until one of its records is accepted.
      CHECK(run.waiting.size() + run.rejected.size() == bad);
      if (answer.first != 400) { CHECK(run.rejected.empty()); continue; }
      CHECK(run.rejected.size() >= std::min(bad, 5u) && (bad > 5 || run.rejected.size() == bad));
      // The node goes on with one good record per hour: all bad ones leave.
      for (uint32_t hour = 24; hour < 4 * 24 && run.rejected.size() < bad; ++hour) {
        run.add(1000 + hour, 2);
        run.run(hour * 3600, (hour + 1) * 3600,
                [&](const StoredRecord &r) { return r.sequence <= bad ? answer : std::make_pair(201, ""); });
      }
      CHECK(run.rejected.size() == bad && run.waiting.empty());
    }
  }
}

// Several nodes with refused records at the front; node 100 is healthy and gets
// one record per hour.
static void refusingNodesTests() {
  using namespace website;
  for (const auto &answer : {std::make_pair(425, "IOT_EVENT_TOO_EARLY"), std::make_pair(422, ""),
                             std::make_pair(400, "INVALID_IOT_EVENT"), std::make_pair(500, "")}) {
    for (uint32_t nodes : {2, 3, 10}) {
      for (uint32_t each : {33, 100}) {
        ForwardingRun run;
        for (uint32_t i = 0; i < nodes * each; ++i) run.add(i + 1, uint16_t(2 + i % nodes));
        uint64_t added = 0, longest = 0;
        for (uint64_t now = 0; now < 24 * 3600; now += 3) {
          if (now && now % 3600 == 0) { run.add(nodes * each + uint32_t(now / 3600), 100); added = now; }
          run.run(now, now + 1, [&](const StoredRecord &r) { return r.client == 100 ? std::make_pair(201, "") : answer; });
          if (!run.waiting.empty() && run.waiting.back().client == 100) longest = std::max(longest, now - added);
        }
        CHECK(run.accepted.size() == 23 && longest <= 300 && run.requests <= 650);
      }
    }
  }
}

// Refusing nodes with 40 kept records each. Healthy nodes get one record per
// hour, and each node has an accepted live reading every ten minutes. `outage`
// is the time of a single timeout for the first healthy node, 0 for none.
struct FleetResult { unsigned refused = 0; size_t left = 0; uint64_t longest = 0; };
static FleetResult fleetDay(uint32_t refusing, uint32_t healthy, std::pair<int, const char *> answer, uint64_t outage) {
  ForwardingRun run;
  for (uint32_t i = 0; i < refusing * 40; ++i) run.add(i + 1, uint16_t(2 + i % refusing));
  uint32_t sequence = refusing * 40;
  std::map<uint32_t, uint64_t> added;
  FleetResult result;
  const uint64_t spacing = 600 / (refusing + healthy);
  uint64_t nextLive = 0;
  for (uint64_t now = 0; now < 24 * 3600; now += 3) {
    if (now && now % 3600 == 0)
      for (uint32_t n = 0; n < healthy; ++n) { run.add(++sequence, uint16_t(100 + n)); added[sequence] = now; }
    // An accepted live reading shows that the path works.
    if (now >= nextLive && run.retry.ready(run.uptime + now)) { run.retry.reset(); nextLive = now + spacing; }
    run.run(now, now + 1, [&](const StoredRecord &r) {
      if (r.client < 100) { ++result.refused; return answer; }
      if (outage && now >= outage && r.client == 100) { outage = 0; return std::make_pair(-1, ""); }
      result.longest = std::max(result.longest, now - added[r.sequence]);
      return std::make_pair(201, "");
    });
  }
  for (const auto &r : run.waiting) result.left += r.client >= 100;
  return result;
}
static void refusalPauseTests() {
  using namespace website;
  struct Case { uint32_t refusing, healthy; std::pair<int, const char *> answer; uint64_t outage; };
  for (const Case &c : std::initializer_list<Case>{{1, 3, {400, "INVALID_IOT_EVENT"}, 0},
                                                   {3, 10, {400, "INVALID_IOT_EVENT"}, 0},
                                                   {1, 3, {422, ""}, 0},
                                                   {3, 3, {425, "IOT_EVENT_TOO_EARLY"}, 0},
                                                   // One timeout must not put a healthy node behind the refusing ones.
                                                   {1, 3, {400, "INVALID_IOT_EVENT"}, 7200},
                                                   {10, 3, {422, ""}, 7200}}) {
    const FleetResult day = fleetDay(c.refusing, c.healthy, c.answer, c.outage);
    CHECK(day.refused && day.refused <= 600 && day.longest <= 300 && !day.left);
  }
  ForwardingHolds holds;
  RefusalStreak streak;
  const auto record = [](uint32_t sequence, uint16_t client) {
    StoredRecord r; r.sequence = sequence; r.client = client; return r;
  };
  const auto answer = [&](const StoredRecord &r, int status, uint64_t now) {
    return judge(holds, streak, r, delivery(status, "", status == 201 ? "event" : "", "event"), status, UINT32_MAX, now);
  };
  for (uint32_t i = 1; i <= 5; ++i) CHECK(!answer(record(i, 2), 422, 1000).wait);
  CHECK(holds.ready(record(20, 2), 1000));  // five different records may be refused without a pause
  CHECK(!answer(record(6, 2), 422, 1000).wait);  // never a wait for all nodes
  CHECK(!holds.ready(record(20, 2), 1001) && holds.ready(record(20, 2), 1002) && holds.ready(record(21, 3), 1000));
  answer(record(7, 2), 422, 1002);
  CHECK(!holds.ready(record(20, 2), 1005) && holds.ready(record(20, 2), 1006));  // 2 s, then 4 s
  // A path error slows all down and does not pause its node. An acceptance of
  // another node ends no pause.
  CHECK(answer(record(22, 3), 0, 1003).wait && holds.ready(record(22, 3), 1003));
  CHECK(answer(record(22, 3), 201, 1003).retire == Retired::Accepted && !holds.ready(record(20, 2), 1005));
  CHECK(answer(record(23, 2), 201, 1003).retire == Retired::Accepted && holds.ready(record(20, 2), 1003));
  // New credentials end it as well; the next refusal starts at 2 s again.
  for (uint32_t i = 30; i < 38; ++i) answer(record(i, 2), 422, 2000);
  CHECK(!holds.ready(record(20, 2), 2002));
  holds.endPause();
  CHECK(holds.ready(record(20, 2), 2000));
}

// Three nodes with 100 records each that are always refused. Node 100 gets one
// record per hour. After six hours either all its records are too early for ten
// minutes, or one record is refused for good. How long do its good ones wait?
struct GoodRecords { uint64_t longest = 0; size_t left = 0; unsigned sent = 0; };
static GoodRecords besideRefusedNodes(bool oneForGood, uint32_t healthy) {
  constexpr uint64_t hour = 3600, at = 6 * hour, disturbed = at + 600, end = 48 * hour;
  ForwardingRun run;
  uint32_t sequence = 0, poison = 0;
  std::map<uint32_t, uint64_t> added;
  for (uint32_t i = 0; i < 300; ++i) run.add(++sequence, uint16_t(2 + i % 3));
  GoodRecords result;
  uint64_t nextLive = 0;
  for (uint64_t now = 0; now < end; now += 6) {
    if (now && now % hour == 0 && now < end - 2 * hour) {
      for (uint32_t n = 0; n < healthy; ++n) {
        run.add(++sequence, uint16_t(100 + n));
        added[sequence] = now;
        if (oneForGood && !poison && now >= at) poison = sequence;
      }
    }
    if (now >= nextLive && run.retry.ready(run.uptime + now)) { run.retry.reset(); nextLive = now + 60; }
    run.run(now, now + 1, [&](const StoredRecord &r) {
      if (r.client < 100 || r.sequence == poison) return std::make_pair(400, "INVALID_IOT_EVENT");
      if (!oneForGood && r.client == 100 && now >= at && now < disturbed) return std::make_pair(425, "IOT_EVENT_TOO_EARLY");
      // Time during which the website itself refused the record does not count.
      const uint64_t from = !oneForGood && now >= disturbed ? std::max(added[r.sequence], disturbed) : added[r.sequence];
      if (now > from) result.longest = std::max(result.longest, now - from);
      ++result.sent;
      return std::make_pair(201, "");
    });
  }
  for (const auto &r : run.waiting) result.left += r.client >= 100 && r.sequence != poison;
  return result;
}

// Node 2 has 40 records that are always refused and 40 good ones behind them,
// `spacing` numbers apart, as when other nodes store records in between.
static size_t goodBehindRefused(uint32_t spacing) {
  constexpr uint32_t bad = 40, good = 40;
  ForwardingRun run;
  for (uint32_t i = 0; i < bad + good; ++i) run.add(1 + i * spacing, 2);
  for (uint64_t now = 0; now < 2 * 24 * 3600 && run.accepted.size() < good; now += 6)
    run.run(now, now + 1, [&](const StoredRecord &r) {
      return r.sequence <= bad * spacing ? std::make_pair(422, "") : std::make_pair(201, "");
    });
  return run.accepted.size();
}

static void turnByNodeTests() {
  using namespace website;
  for (bool oneForGood : {false, true}) {
    for (uint32_t healthy : {1, 5}) {
      const GoodRecords r = besideRefusedNodes(oneForGood, healthy);
      CHECK(!r.left && r.longest <= 1800 && r.sent == 45 * healthy - oneForGood);
    }
  }
  for (uint32_t spacing : {1, 10, 16, 32}) CHECK(goodBehindRefused(spacing) == 40);

  // The place in the round for every record that can wait at the same time. The
  // last refused record can be long gone; the numbers can pass 16 bits.
  for (uint32_t consumed : {0u, 64000u, 200000u}) {
    for (uint32_t tried : {consumed + 1, consumed + 700, consumed + uint32_t(kOutboxSlots), consumed + 70000}) {
      Round round;
      ForwardingHolds holds;
      StoredRecord r;
      r.client = 2;
      r.sequence = tried;
      holds.notAccepted(r, true);
      round = holds.round();
      std::map<uint64_t, uint32_t> places;
      for (uint32_t i = 1; i <= kOutboxSlots; ++i) { r.sequence = consumed + i; places[round.turn(r)] = r.sequence; }
      CHECK(places.size() == kOutboxSlots);  // no two records share a place
      unsigned jumps = 0;
      uint32_t previous = places.begin()->second;
      for (const auto &p : places) { jumps += p.second < previous; previous = p.second; }
      CHECK(jumps <= 1);  // in the order of their numbers, starting anywhere
      if (tried < consumed + kOutboxSlots) CHECK(places.begin()->second == tried + 1 && previous == tried);
    }
  }
}

// The website wrongly refuses every record of node 2 and takes those of node 3.
static void refusedNodeTests() {
  using namespace website;
  ForwardingRun run;
  for (uint32_t i = 1; i <= 100; ++i) run.add(i, 2);
  bool wrong = true;
  const auto server = [&](const StoredRecord &r) {
    return wrong && r.client == 2 ? std::make_pair(400, "INVALID_IOT_EVENT") : std::make_pair(201, "");
  };
  for (uint32_t hour = 0; hour < 24; ++hour) {
    run.add(101 + hour, 3);
    run.run(hour * 3600, (hour + 1) * 3600, server);
  }
  CHECK(run.rejected.size() == 5 && run.accepted.size() == 24 && run.waiting.size() == 95);
  wrong = false;  // repaired: all that was kept is delivered
  run.run(24 * 3600, 26 * 3600, server);
  CHECK(run.waiting.empty() && run.accepted.size() == 119);
}

// Ten starts in a row, 50 minutes each. The counts are in RAM, so each start
// begins with none; the website wrongly refuses node 2.
static void restartLoopTests() {
  using namespace website;
  const auto server = [](const StoredRecord &r) {
    return r.client == 2 ? std::make_pair(400, "INVALID_IOT_EVENT") : std::make_pair(201, "");
  };
  std::vector<StoredRecord> kept;
  uint32_t sequence = 100;
  { ForwardingRun first; for (uint32_t i = 1; i <= 100; ++i) first.add(i, 2); kept = first.waiting; }
  for (unsigned boot = 0; boot < 10; ++boot) {
    ForwardingRun run;
    run.uptime = 0;
    run.waiting = kept;
    for (unsigned i = 0; i < 5; ++i) run.add(++sequence, 3);
    run.run(0, 3000, server);
    CHECK(run.rejected.empty() && run.accepted.size() == 5 && run.waiting.size() == 100);
    kept = run.waiting;
  }
  // The Gateway stays on: the normal rule applies after the first hour.
  ForwardingRun run;
  run.uptime = 0;
  run.waiting = kept;
  run.run(0, ForwardingHolds::kSettled, server);
  CHECK(run.rejected.empty());
  for (uint32_t hour = 1; hour < 24; ++hour) {
    run.add(++sequence, 3);
    run.run(hour * 3600, (hour + 1) * 3600, server);
  }
  CHECK(run.rejected.size() == 5 && run.waiting.size() == 95 && run.accepted.size() == 23);
}

static void refusalStreakTests() {
  using namespace website;
  // A server that answers 400 INVALID_IOT_EVENT, or an unknown 4xx, to everything.
  for (const auto &answer : {std::make_pair(400, "INVALID_IOT_EVENT"), std::make_pair(409, "EVENT_CONFLICT"),
                             std::make_pair(422, "")}) {
    ForwardingRun run;
    for (uint32_t i = 1; i <= 100; ++i) run.add(i, uint16_t(2 + i % 4));
    run.run(0, 24 * 3600, [&](const StoredRecord &) { return answer; });
    CHECK(run.waiting.size() >= 95 && run.accepted.empty());
    CHECK(run.requests < 320);  // the shared backoff limits the load of a day
    // The server works again and takes all that is left.
    const size_t left = run.waiting.size();
    run.run(24 * 3600, 26 * 3600, [](const StoredRecord &) { return std::make_pair(201, ""); });
    CHECK(run.waiting.empty() && run.accepted.size() == left);
  }
  // Single invalid records between valid ones are still released as rejected.
  ForwardingRun run;
  for (uint32_t i = 1; i <= 100; ++i) run.add(i, 2);
  run.run(0, 600, [](const StoredRecord &r) {
    return r.sequence % 10 == 0 ? std::make_pair(400, "INVALID_IOT_EVENT") : std::make_pair(201, "");
  });
  CHECK(run.rejected.size() == 10 && run.accepted.size() == 90 && run.waiting.empty());
}

static void websiteSyncTests() {
  using namespace gw::adaptive::website;
  constexpr TlsHeapBudget tls{16 * 1024 + 384, 4 * 1024 + 384, 32 * 1024, 12 * 1024};
  constexpr size_t benchFree = 70 * 1024, benchLargest = 32461, benchSecond = 25088;
  CHECK(tls.admits({benchFree, benchLargest, benchSecond}));
  CHECK(tls.admits({benchFree, benchSecond, 0}));   // Both buffers fit after fragmentation.
  CHECK(tls.admits({benchFree, tls.in, tls.out}));  // One buffer in each block.
  CHECK(tls.admits({benchFree, tls.in + tls.out, 0}));
  CHECK(!tls.admits({benchFree, tls.in - 1, tls.in - 1}));
  CHECK(!tls.admits({benchFree, tls.in + tls.out - 1, tls.out - 1}));
  CHECK(!tls.admits({tls.minimumFree() - 1, benchLargest, benchSecond}));
  CHECK(tls.minimumFree() == 66304);
  CHECK(tls.admits({67648, 34804, 0}));  // v0.2.2 bench, AP+STA, before TLS.
  CHECK(!tls.admits({66303, 34804, 0}));
  CHECK(tls.admits({tls.minimumFree(), benchLargest, benchSecond}));
  // Limits of the firmware. The idle range after 802.1X (57.6 KB) must pass.
  CHECK(kSyncBudget.minimumFree() == 50176 && kUploadBudget.minimumFree() == 50176);
  CHECK(kSyncBudget.admits({50176, 17396, 0}) && !kSyncBudget.admits({50175, 34804, 34804}));
  CHECK(!kSyncBudget.admits({65536, 17395, 17395}) && kUploadBudget.admits({65536, 12276, 0}));
  CHECK(!kUploadBudget.admits({65536, 12275, 12275}) && kSyncBudget.admits({57600, 17396, 0}));
  HeapBlocks blocks;
  for (size_t bytes : {benchSecond, benchLargest, size_t(1024), benchLargest}) blocks.add(bytes);
  CHECK(blocks.largest == benchLargest && blocks.second == benchLargest &&
        blocks.free == 2 * benchLargest + benchSecond + 1024);
  CHECK(blocks.usable == 2 * benchLargest + benchSecond && layoutAdmits(blocks));
  HeapBlocks pieces;  // 50 KB free in small pieces next to one 20 KB block
  for (unsigned i = 0; i < 30; ++i) pieces.add(1024);
  pieces.add(20 * 1024);
  CHECK(kSyncBudget.admits({pieces.free + 4096, pieces.largest, 0}) && !layoutAdmits(pieces));
  pieces.add(6 * 1024);
  CHECK(layoutAdmits(pieces));
  char counters[80];
  CHECK(syncCounters(counters, 0, 0));
  CHECK(!strcmp(counters, ",\"quota_not_admitted\":0,\"quarantined_records\":0"));
  CHECK(syncCounters(counters, UINT32_MAX, UINT32_MAX));
  CHECK(!strcmp(counters, ",\"quota_not_admitted\":4294967295,\"quarantined_records\":4294967295"));
  CHECK((kLastNode - 1) * kSyncRequestRowMax + 512 < kSyncRequestMax);
  unsigned drops = 0;
  bool hasHeap = true;
  const auto enough = [&] { return hasHeap; };
  CHECK(tlsHeadroom(enough, [&] { ++drops; }) && drops == 0);
  hasHeap = false;
  CHECK(tlsHeadroom(enough, [&] { ++drops; hasHeap = true; }) && drops == 1);
  hasHeap = false;
  CHECK(!tlsHeadroom(enough, [&] { ++drops; }) && drops == 2);
  std::string text, escaped;
  for (unsigned i = 0; i < 80; ++i) { text += "\xF0\x9F\x94\x8B"; escaped += "\\uD83D\\uDD0B"; }
  const std::string id(64, 'A'), meter(64, 'B'), profile(64, 'C'), plant(64, 'D');
  auto base = [&](const std::string &name) {
    return "\"device_id\":\"" + id + "\",\"meter_id\":\"" + meter + "\",\"meter_profile\":\"" + profile +
        "\",\"plant\":\"" + plant + "\",\"display_name\":\"" + name + "\",\"location\":\"" + name + "\"";
  };
  std::string payload = "{\"poll_interval_s\":60,\"bindings\":[";
  char fingerprint[9];
  fingerprintText(app::deviceFingerprint(id.c_str()), fingerprint);
  for (unsigned n = 2; n <= kLastNode; ++n) {
    if (n > 2) payload += ',';
    payload += "{\"lora_node_id\":" + std::to_string(n) + ",\"device_fingerprint\":\"" + fingerprint + "\"," + base(text) + "}";
  }
  payload += "],\"candidates\":[";
  const size_t candidateStart = payload.size();
  for (size_t n = 0; n < kMaxCandidates; ++n) {
    if (n) payload += ',';
    payload += "{" + base(n % 2 ? escaped : text) + "}";
  }
  payload += "],\"candidates_truncated\":true}";
  struct Reader {
    const std::string &s;
    size_t at = 0;
    int read() { return at == s.size() ? -1 : uint8_t(s[at++]); }
  };
  CHECK(payload.size() > 32 * 1024 && payload.size() < kSyncBodyMax);
  for (unsigned scenario = 0; scenario < 3; ++scenario) {
    std::string wire = payload;
    if (scenario == 2) wire.insert(candidateStart, "{\"display_name\":\"" + std::string(kSyncRowMax, 'Z') + "\"},");
    Reader reader{wire};
    size_t bound = 0, candidate = 0, cacheBytes = kCacheHeader + kCacheFooter;
    bool unavailable = false, tail = false, poll = false, truncated = false;
    char rowBuffer[kSyncRowMax];
    CHECK(readSync(reader, rowBuffer, [&](bool binding, const char *row, size_t size) {
      const std::string json(row, size);
      if (binding) ++bound; else ++candidate;
      CHECK(json.find(id) != std::string::npos && json.find(meter) != std::string::npos &&
            json.find(profile) != std::string::npos && json.find(plant) != std::string::npos);
      CHECK(json.find(text) != std::string::npos || json.find(escaped) != std::string::npos);
      Card card;
      strcpy(card.identity.device, id.c_str()); strcpy(card.identity.meter, meter.c_str());
      strcpy(card.identity.profile, profile.c_str()); strcpy(card.plant, plant.c_str());
      strcpy(card.name, text.c_str()); strcpy(card.location, text.c_str());
      if (binding) {
        card.node = uint16_t(bound + 1);
        card.fingerprint = app::deviceFingerprint(id.c_str());
      }
      uint8_t packed[kPackedCardMax];
      const auto written = encodeCard(card, packed, sizeof(packed));
      CHECK(written == sizeof(packed));
      Card roundtrip;
      CHECK(decodeCard(packed, written, roundtrip) == written &&
            !strcmp(roundtrip.name, text.c_str()) && !strcmp(roundtrip.location, text.c_str()));
      if (binding) cacheBytes += written;
      return binding || scenario != 1;
    }, [&](const char *key, const char *value, size_t size) {
      if (!strcmp(key, "\"poll_interval_s\"")) poll = std::string(value, size) == "60";
      if (!strcmp(key, "\"candidates_truncated\"")) truncated = std::string(value, size) == "true";
    }, unavailable, tail));
    CHECK(bound == kLastNode - 1 && cacheBytes == kBindingCacheMax && poll && truncated && !tail);
    CHECK(unavailable == (scenario != 0) && candidate == (scenario == 0 ? kMaxCandidates : scenario == 1 ? 1 : 0));
  }
}

static void serialLineTests() {
  gw::SerialLine<8> input;
  for (char c : std::string("command")) CHECK(input.push(c) == gw::SerialLineResult::Reading);
  CHECK(input.push('x') == gw::SerialLineResult::Reading && input.data()[0] == 0);
  CHECK(input.push('\r') == gw::SerialLineResult::Rejected);
  CHECK(input.push('\n') == gw::SerialLineResult::Reading);
  CHECK(input.push('o') == gw::SerialLineResult::Reading && input.push('k') == gw::SerialLineResult::Reading);
  CHECK(input.push('\n') == gw::SerialLineResult::Ready && !strcmp(input.data(), "ok"));
  input.clear();
  for (unsigned i = 0; i < 8; ++i) CHECK(!input.data()[i]);
}

// A login or an exchange that did not start for lack of memory must not
// lengthen the delay that network and account failures build up.
static void heapRefusalTests() {
  using namespace website;
  ExchangePacing pacing, untouched;
  uint64_t now = 100;
  for (unsigned i = 0; i < 20; ++i) {
    pacing.refused(now);
    CHECK(!pacing.ready(now + ExchangePacing::kHeapWait - 1) && pacing.ready(now + ExchangePacing::kHeapWait));
    now += ExchangePacing::kHeapWait;
  }
  pacing.failed(now);
  untouched.failed(now);
  CHECK(!pacing.ready(now + 1) && pacing.ready(now + 2) && untouched.ready(now + 2));  // first backoff step
  for (unsigned i = 0; i < 4; ++i) pacing.failed(now);  // 4, 8, 16, 32 s
  pacing.refused(now);
  CHECK(!pacing.ready(now + 31) && pacing.ready(now + 32));  // a refusal does not shorten it either
  pacing.opened();
  CHECK(pacing.ready(now + ExchangePacing::kHeapWait));
  pacing.failed(now);
  CHECK(pacing.ready(now + ExchangePacing::kHeapWait));

  enterprise::Retry login;
  for (unsigned i = 0; i < 20; ++i) {
    CHECK(login.defer(now) == enterprise::Retry::kHeapWait);
    CHECK(!login.due(now + enterprise::Retry::kHeapWait - 1) && login.due(now + enterprise::Retry::kHeapWait));
  }
  CHECK(!login.locked() && !login.authFailures());
  CHECK(login.fail(now, false, 0) == enterprise::Retry::kFirstDelay);
}

static void uplinkPolicyTests() {
  using namespace website;
  using P = UplinkPhase;
  // A profile change in any phase: a held turn always ends in the teardown.
  for (P phase : {P::Fallback, P::Prepare, P::Connecting, P::Online, P::Cleanup, P::Learning}) {
    CHECK(!holdsTurn(phase) || needsTeardown(phase));
    CHECK(needsTeardown(phase) == (phase != P::Fallback && phase != P::Prepare));
  }
  CHECK(holdsTurn(P::Learning) && holdsTurn(P::Connecting) && !holdsTurn(P::Online));
  // The interface keeps its address, but the event of the lost connection never
  // came: the next answer of the driver ends the connection.
  using D = DriverAnswer;
  using L = StationLink;
  for (D answer : {D::None, D::Unknown, D::Connected, D::NotConnected})
    for (uint64_t age : {uint64_t(0), uint64_t(kDriverAnswerSeconds), uint64_t(UINT32_MAX) + 1}) {
      CHECK(stationLink(false, true, answer, age) == L::Down && stationLink(true, false, answer, age) == L::Down);
      CHECK((stationLink(true, true, answer, age) == L::Ask) == (answer == D::None || age != 0));
    }
  CHECK(stationLink(true, true, D::Connected, kDriverAnswerSeconds - 1) == L::Up);
  CHECK(stationLink(true, true, D::NotConnected, kDriverAnswerSeconds - 1) == L::Down);
  CHECK(stationLink(true, true, D::Unknown, 0) == L::Up);  // no connection is dropped for a driver error
  {
    // The timeout after it is no login failure: the tunnel record was cleared
    // when the connection went online, and the station had been associated.
    enterprise::LoginResult lost;
    lost.linkUp = true;
    CHECK(!enterprise::countsAgainstAccount(lost));
  }
  // A refusal never leaves the fallback network.
  for (unsigned i = 0; i < 8; ++i) {
    const bool inUse = i & 1, turn = i & 2, heap = i & 4;
    const LoginStep step = loginStep(inUse, turn, heap);
    CHECK((step == LoginStep::Stay) == (!turn || !heap));
    CHECK((step == LoginStep::Prepare) == (inUse && turn && heap));
  }
  // The login follows the same rule as a sync, and only for the block size.
  BlockWait login;
  CHECK(login.admits(HeapVerdict::Ready, 0) && !login.admits(HeapVerdict::Short, 0));
  CHECK(!login.due(10000));
  CHECK(!login.admits(HeapVerdict::BlockTooSmall, 100) && !login.admits(HeapVerdict::BlockTooSmall, 699));
  CHECK(login.admits(HeapVerdict::BlockTooSmall, 700) && !login.admits(HeapVerdict::Short, 700));
  CHECK(login.admits(HeapVerdict::BlockTooSmall, 701));  // checked again after leaving the fallback network
  login.started(701);
  CHECK(!login.admits(HeapVerdict::BlockTooSmall, 760) && login.admits(HeapVerdict::BlockTooSmall, 761));
}

static void blockWaitTests() {
  using namespace website;
  // A Gateway whose largest block stays at 16,372 bytes after a boot: the usual
  // limit never lets a sync start, although an upload would be admitted.
  const HeapBlocks heap{60000, 16372, 9000, 40000};
  CHECK(!kSyncBudget.admits(heap) && kUploadBudget.admits(heap) && layoutAdmits(heap));
  BlockWait rescue;
  std::vector<uint64_t> starts;
  for (uint64_t now = 100; now < 100 + 900; now += ExchangePacing::kHeapWait) {
    if (!kSyncBudget.admits(heap) && rescue.due(now)) { rescue.started(now); starts.push_back(now); }
    else if (!kSyncBudget.admits(heap)) rescue.blocked(now);
  }
  CHECK(starts.size() == 5 && starts.front() == 700);
  for (size_t i = 1; i < starts.size(); ++i) CHECK(starts[i] - starts[i - 1] == BlockWait::kEvery);
  // A completed sync ends the period; a new one takes the full time again.
  rescue.completed();
  CHECK(!rescue.due(5000));
  rescue.blocked(5000);
  rescue.blocked(5300);
  CHECK(!rescue.due(5599) && rescue.due(5600));
  // Blocked since the very first second.
  BlockWait early;
  early.blocked(0);
  CHECK(!early.due(599) && early.due(600));
}

static void heapAdmissionTests() {
  HeapAdmission admission;
  CHECK(admission.enter(HeapUser::Website) && admission.owner() == HeapUser::Website);
  for (const auto other : {HeapUser::Website, HeapUser::RadiusLogin, HeapUser::Pairing, HeapUser::Provisioning, HeapUser::None})
    CHECK(!admission.enter(other));
  CHECK(!admission.leave(HeapUser::Pairing) && !admission.leave(HeapUser::None) && admission.owner() == HeapUser::Website);
  CHECK(admission.leave(HeapUser::Website) && !admission.leave(HeapUser::Website));
  {
    HeapTurn first(admission, HeapUser::Pairing), second(admission, HeapUser::Website);
    CHECK(first.enter() && first.enter() && first.held() && !second.enter() && !second.held());
    second.leave();  // Never held: must not end the turn of the first.
    CHECK(admission.owner() == HeapUser::Pairing);
    first.leave();
    CHECK(second.enter() && admission.owner() == HeapUser::Website);
  }
  CHECK(admission.owner() == HeapUser::None);  // end of scope
  {
    HeapTurn sender(admission, HeapUser::Provisioning);
    CHECK(sender.enter());
    sender.handOver();
  }
  CHECK(admission.owner() == HeapUser::Provisioning);  // the job of another task still runs
  HeapTurn next(admission, HeapUser::RadiusLogin);
  CHECK(!next.enter() && admission.leave(HeapUser::Provisioning) && next.enter());
}

static void chunkWriterTests() {
  struct Sink { std::string all; size_t largest = 0, calls = 0, failAt = 0; } sink;
  const auto send = [](void *context, const char *bytes, size_t size) {
    auto &s = *static_cast<Sink *>(context);
    if (s.failAt && ++s.calls >= s.failAt) return false;
    s.all.append(bytes, size);
    if (size > s.largest) s.largest = size;
    return true;
  };
  const auto json = [](gw::ChunkWriter &w, const std::string &s) {
    w.write(reinterpret_cast<const uint8_t *>(s.data()), s.size());
  };
  char buffer[16];
  {
    gw::ChunkWriter out(buffer, sizeof(buffer), send, &sink);
    std::string expected = "{", section;
    out.text("{");
    for (unsigned i = 0; i < 30; ++i) {
      section = "\"key" + std::to_string(i) + "\":{\"nested\":[" + std::to_string(i) + "],\"s\":\"}{\"}";
      if (i) { out.text(","); expected += ","; }
      out.beginSection();
      json(out, "{" + section + "}");
      out.endSection();
      expected += section;
    }
    out.text(",\"clients\":[]}");
    expected += ",\"clients\":[]}";
    CHECK(out.flush() && out.ok() && sink.all == expected && sink.largest <= sizeof(buffer));
  }
  sink = {};
  gw::ChunkWriter empty(buffer, sizeof(buffer), send, &sink);
  empty.beginSection(); json(empty, "{}"); empty.endSection();
  CHECK(empty.flush() && sink.all.empty());
  sink.failAt = 2;
  gw::ChunkWriter failing(buffer, sizeof(buffer), send, &sink);
  json(failing, std::string(200, 'x'));
  CHECK(!failing.ok() && !failing.flush() && sink.all.size() == 16 && sink.calls == 2);  // nothing after a failure
}

static void heapTraceTests() {
  HeapTrace trace;
  const HeapSample before{60000, 28000, 31732}, after{59000, 27000, 31732};
  CHECK(trace.note(HeapOp::Upload, before, after, 30000));  // the first result of a class
  CHECK(!trace.note(HeapOp::Upload, before, after, 29500) && trace.row(HeapOp::Upload).worstMinimum == 30000);
  CHECK(trace.note(HeapOp::Upload, before, after, 28900) && trace.row(HeapOp::Upload).worstMinimum == 28900);
  CHECK(trace.note(HeapOp::Upload, before, {59000, 27000, 17396}, 40000));  // a block that stays split
  CHECK(!trace.note(HeapOp::Upload, before, {59000, 27000, 17396}, 40000));
  const auto &row = trace.row(HeapOp::Upload);
  CHECK(row.count == 5 && row.minimum == 40000 && row.worstMinimum == 28900 && row.worstLargest == 17396);
  CHECK(trace.note(HeapOp::Status, before, after, HeapTrace::kUnmeasured));
  CHECK(trace.row(HeapOp::Status).minimum == HeapTrace::kUnmeasured && trace.row(HeapOp::Status).worstMinimum == 59000);
  CHECK(!trace.row(HeapOp::Logs).count && !trace.note(HeapOp::Count, before, after, 1));
}

static void loginFailureTests() {
  using namespace enterprise;
  // tunnel, link up, rejected, key exchange -> counts
  const struct { LoginResult result; bool counts; const char *name; } cases[] = {
      {{false, false, false, false}, false, "RADIUS silent, timeout"},
      {{false, false, true, false}, false, "RADIUS down or TLS out of memory, reason 23"},
      {{false, true, true, false}, false, "deauthentication without a new login"},
      {{true, false, true, false}, true, "password rejected"},
      {{true, false, false, false}, true, "rejected, but reported as another reason or a timeout"},
      {{true, false, false, true}, false, "login accepted, key exchange lost"},
      {{true, true, false, false}, false, "link up, no address or beacon lost"},
      {{true, true, true, false}, true, "re-authentication rejected"},
  };
  for (const auto &c : cases) {
    CHECK(countsAgainstAccount(c.result) == c.counts);
    if (countsAgainstAccount(c.result) != c.counts) std::printf("  case: %s\n", c.name);
  }
  Retry retry;
  uint64_t now = 0;
  for (unsigned i = 0; i < 10; ++i) now += retry.fail(now, countsAgainstAccount({false, false, true, false}), i);
  CHECK(!retry.locked() && !retry.authFailures() && retry.due(now));
  for (unsigned i = 0; i < 3; ++i) {
    CHECK(!retry.locked());
    now += retry.fail(now, countsAgainstAccount({true, false, i != 1, false}), i);
  }
  CHECK(retry.locked() && !retry.due(now + 100000000));
}

static void clockPolicyTests() {
  using namespace website;
  using S = ClockSource;
  const int64_t build = civilDays(2026, 12, 21) * kDay;
  ClockFloor floor{build, 0};
  // Before the floor, on it, normal, and absurdly far ahead.
  CHECK(!acceptsNetworkTime(0, floor) && !acceptsNetworkTime(build - 1, floor) && acceptsNetworkTime(build, floor));
  CHECK(acceptsNetworkTime(build + 200 * kDay, floor) && !acceptsNetworkTime(build + kClockHorizon + 1, floor));
  // Going backwards: allowed until a server has confirmed the date, then not.
  const int64_t now = build + 100 * kDay;
  CHECK(acceptsNetworkTime(now - 50 * kDay, floor));
  CHECK(!floor.verify(now + 2 * kDay, now) && !floor.verify(now - 2 * kDay, now) && floor.value() == build);
  CHECK(floor.verify(now - 5, now) && floor.value() == now - 5 - kDay);
  CHECK(!acceptsNetworkTime(now - 50 * kDay, floor) && acceptsNetworkTime(now - 3600, floor));
  CHECK(!floor.verify(now - 10 * kDay, now - 10 * kDay) && floor.value() == now - 5 - kDay);  // never lowered
  CHECK(acceptsNetworkTime(build + kClockHorizon, floor));  // the horizon follows the build, not the floor

  const auto is = [](const NtpPlan &p, S a, S b, S c) { return p.slots[0] == a && p.slots[1] == b && p.slots[2] == c; };
  CHECK(is(planNtp(false, false, 0), S::Pool, S::PoolBackup, S::None));  // as before this change
  CHECK(is(planNtp(false, true, 0), S::Dhcp, S::Pool, S::PoolBackup));
  CHECK(is(planNtp(true, true, 0), S::SavedHost, S::Dhcp, S::Pool));
  CHECK(is(planNtp(true, true, sourceBit(S::SavedHost)), S::Dhcp, S::Pool, S::PoolBackup));
  CHECK(is(planNtp(false, true, sourceBit(S::Dhcp)), S::Pool, S::PoolBackup, S::None));
  // Every source refused: ask all of them again instead of none.
  CHECK(is(planNtp(true, true, 0xff), S::SavedHost, S::Dhcp, S::Pool));

  const auto parse = [](const char *s) { return parseServerTime(s, strlen(s)); };
  CHECK(parse("\"2026-12-22T15:04:05.678Z\"") == civilDays(2026, 12, 22) * kDay + 15 * 3600 + 4 * 60 + 5);
  CHECK(parse("2026-12-22T15:04:05Z") == parse("\"2026-12-22T15:04:05.678Z\""));
  for (const char *bad : {"", "\"", "null", "1798000000", "2026-12-22", "2026-13-22T15:04:05Z", "2026-12-22 15:04:05Z",
                          "2026-12-22T15:04:05+07:00", "2026-12-22T15:04:05", "2026-12-22T15:04:05."})
    CHECK(parse(bad) == 0);
}

// Record 1 of node 2 always gets the same answer. Records of the same node wait
// behind it, and nodes 2 and 3 store a new one every hour.
struct OneRefused {
  uint64_t longest = 0, ended = 0;  // of the others; when record 1 was given up
  unsigned left = 0, requests = 0;  // others not delivered; requests for record 1
  bool repaired = false;            // record 1 arrived after the website took it
};
static OneRefused oneRefused(int status, const char *code, uint64_t uptime) {
  constexpr uint64_t hour = 3600, end = 24 * hour;
  ForwardingRun run;
  run.uptime = uptime;
  std::map<uint32_t, uint64_t> added;
  uint32_t sequence = 0;
  while (sequence < 41) { run.add(++sequence, 2); added[sequence] = 0; }
  OneRefused result;
  for (uint64_t now = 0; now < end; ++now) {
    if (now % 60 == 0) run.holds.synced();
    if (now % hour == 0 && now < end - hour)
      for (uint16_t node : {uint16_t(2), uint16_t(3)}) { run.add(++sequence, node); added[sequence] = now; }
    run.run(now, now + 1, [&](const StoredRecord &r) {
      if (r.sequence == 1) { ++result.requests; return std::make_pair(status, code); }
      result.longest = std::max(result.longest, now - added[r.sequence]);
      return std::make_pair(201, "");
    });
    if (!result.ended && !run.rejected.empty()) result.ended = now;
  }
  for (const auto &r : run.waiting) result.left += r.sequence != 1;
  CHECK(run.rejected.size() <= 1 && run.accepted.size() + run.rejected.size() + run.waiting.size() == sequence);
  run.holds.synced();
  run.run(end, end + website::ForwardingHolds::kLongestHold + 1, [](const StoredRecord &) { return std::make_pair(201, ""); });
  result.repaired = run.waiting.empty() && run.accepted.back() == 1;
  return result;
}

static void oneRefusedRecordTests() {
  const struct { int status; const char *code; bool final; } answers[] = {
      {400, "INVALID_IOT_EVENT", true}, {409, "EVENT_CONFLICT", true}, {400, "INVALID_INPUT", false},
      {409, "ALREADY_EXISTS", false}, {413, "", false}, {422, "", false}, {425, "IOT_EVENT_TOO_EARLY", false},
      {403, "DEVICE_BINDING_MISMATCH", false}, {404, "", false}, {503, "IOT_GAS_NOT_READY", false},
      {500, "", false}, {503, "SERVICE_UNAVAILABLE", false}, {200, "", false}, {0, "", false}};
  for (const auto &a : answers) {
    for (uint64_t uptime : {uint64_t(0), uint64_t(website::ForwardingHolds::kSettled)}) {
      const OneRefused r = oneRefused(a.status, a.code, uptime);
      const bool node = website::delivery(a.status, a.code, "", "event") == website::Delivery::HoldNode;
      CHECK(!r.left && r.longest <= 300);  // the others never wait longer than one backoff
      CHECK(r.requests <= (node ? 24 * 60 : 24 * 20));
      if (a.final) CHECK(r.ended && uptime + r.ended >= website::ForwardingHolds::kSettled && r.ended <= 3700);
      else CHECK(!r.ended && r.repaired);  // kept, and sent once the website takes it
    }
  }
}

// Node 3 has one record that the website never takes and cannot refuse
// properly. Node 2 has a refused record and good ones behind it. No other node
// sends anything, so no accepted record puts node 3 back.
static void failingBesideRefusedTests() {
  for (const auto &failure : {std::make_pair(500, ""), std::make_pair(0, "")}) {
    for (const auto &refusal : {std::make_pair(400, "INVALID_INPUT"), std::make_pair(425, "IOT_EVENT_TOO_EARLY")}) {
      ForwardingRun run;
      run.add(1, 3);
      for (uint32_t sequence = 2; sequence <= 12; ++sequence) run.add(sequence, 2);
      run.run(0, 24 * 3600, [&](const StoredRecord &r) {
        return r.sequence == 1 ? failure : r.sequence == 2 ? refusal : std::make_pair(201, "");
      });
      CHECK(run.accepted.size() == 10 && run.rejected.empty());
    }
  }
}

// The website does not know node 2, which is tried again after each sync, and
// refuses every record of nodes 3 and 4. Node 5 has one refused record and good
// ones behind it. The attempts of node 2 must not give node 3 every turn.
static void turnsBesideUnknownNodeTests() {
  ForwardingRun run;
  for (uint32_t sequence = 1; sequence <= 400; ++sequence) run.add(sequence, uint16_t(2 + sequence % 3));
  for (uint64_t at = 0; at < 6 * 3600; at += 60) {
    if (at == 3600)  // the pause has its full length
      for (uint32_t sequence = 401; sequence <= 406; ++sequence) run.add(sequence, 5);
    run.run(at, at + 60, [](const StoredRecord &r) {
      return r.client == 2 ? std::make_pair(404, "") : r.client < 5 || r.sequence == 401 ? std::make_pair(422, "") : std::make_pair(201, "");
    });
    run.holds.synced();
  }
  CHECK(run.accepted.size() == 5 && run.rejected.empty());
}

// Four nodes have a backlog, and the first record of each never gets a proper
// answer. It must not cost an attempt, and with it a timeout, after each good
// record of its node.
static void deadRecordInBacklogTests() {
  for (const int status : {500, 0, -1, 200}) {
    ForwardingRun run;
    for (uint32_t sequence = 1; sequence <= 400; ++sequence) run.add(sequence, uint16_t(2 + sequence % 4));
    run.run(0, 7200, [&](const StoredRecord &r) { return r.sequence <= 4 ? std::make_pair(status, "") : std::make_pair(201, ""); });
    CHECK(run.accepted.size() == 396 && run.requests <= 396 + 100);
  }
}

// After an outage the ring is full, because the nodes also send their backlog.
// The website takes every record except the oldest ones, which node 2 sent. No
// other node can store a record that would be accepted next, so the records of
// node 2 must make room by themselves.
static void fullRingTests() {
  using namespace website;
  static Outbox box;
  const struct { int status; const char *code; uint32_t bad; uint16_t nodes; } cases[] = {
      {500, "", 1, 1}, {0, "", 1, 1}, {400, "INVALID_INPUT", 1, 1}, {400, "INVALID_INPUT", 100, 1}, {425, "IOT_EVENT_TOO_EARLY", 100, 1},
      {500, "", 100, 1}, {500, "", 100, 8}, {0, "", 100, 8}};
  for (const auto &c : cases) {
    MemoryFile f;
    CHECK(box.begin(f, 256) == nullptr);
    uint32_t number = 0;
    while (number < 192) {
      const uint16_t node = number < c.bad ? uint16_t(2 + number % c.nodes) : uint16_t(100 + number % 8);
      CHECK(box.admit(stored(node, bytes(gasNumber(number++)))) == Admit::STORED);
    }
    ForwardingHolds holds;
    RefusalStreak streak;
    Backoff retry;
    unsigned kept = 0;
    bool intact = true;
    for (uint64_t now = 0; now < 7200; ++now) {
      ForwardingWindow window;
      window.begin(holds.round());
      uint32_t stuck[kWindow];
      uint8_t stuckCount = 0;
      bool leading = true;
      for (uint32_t seq = box.consumed() + 1; seq <= box.lastSequence(); ++seq) {
        SlotState state;
        StoredRecord r;
        intact &= box.readState(seq, state) && box.read(seq, r);
        if (state.retired != Retired::None) continue;
        leading = leading && stuckCount < kWindow && holds.waits(r, now);
        if (leading) stuck[stuckCount++] = seq;
        if (holds.ready(r, now)) window.offer(r);
      }
      if (box.crowdedByFinished())
        for (uint32_t i = 0, copy = 0; i < stuckCount && box.relocate(stuck[i], &copy) == Admit::STORED; ++i)
          holds.moved(stuck[i], copy);
      if (window.count && retry.ready(now)) {
        const StoredRecord r = window.rows[0];
        const bool taken = r.client >= 100;
        const int answer = taken ? 201 : c.status;
        const Verdict v = judge(holds, streak, r, delivery(answer, taken ? "" : c.code, taken ? "event" : "", "event"),
                                answer, UINT32_MAX, now);
        if (v.wait) retry.retry(now, v.minimum);
        else retry.reset();
        SlotState state;
        state.retired = v.retire;
        if (v.retire != Retired::None) intact &= box.updateState(r.sequence, state);
      }
      uint32_t release = box.consumed();
      for (uint32_t seq = release + 1; seq <= box.lastSequence(); ++seq) {
        SlotState state;
        intact &= box.readState(seq, state);
        release = Outbox::contiguousRelease(release, seq, state.retired);
      }
      intact &= box.consume(release);
      if (now % 2 == 0) kept += box.admit(stored(100, bytes(gasNumber(number++)))) == Admit::STORED;
    }
    CHECK(intact && kept >= 3300 && box.unsent() <= c.bad + 2);
  }
}

// The website route is switched off for hours, then on.
static void routeSwitchedOffTests() {
  using namespace website;
  constexpr uint64_t hour = 3600, on = 12 * hour + 17;
  Backoff sync;
  unsigned syncs = 0;
  uint64_t synced = 0;
  for (uint64_t now = 0; !synced; ++now) {
    if (!sync.ready(now)) continue;
    ++syncs;
    if (now >= on) synced = now;
    else sync.retry(now);
  }
  // It can also be switched off between two syncs: then the uploads get the answer.
  ForwardingRun run;
  uint32_t sequence = 0;
  while (sequence < 50) { ++sequence; run.add(sequence, uint16_t(2 + sequence % 2)); }
  for (uint64_t at = 0; at < 12 * hour; at += hour) {
    run.add(++sequence, 2);
    run.add(++sequence, 3);
    run.run(at, at + hour, [](const StoredRecord &) { return std::make_pair(503, "IOT_GATEWAY_NOT_CONFIGURED"); });
  }
  CHECK(syncs <= 12 * 13 && synced - on <= 300);
  CHECK(run.requests <= 12 * 13);
  CHECK(run.waiting.size() == sequence && run.accepted.empty() && run.rejected.empty());
  const auto working = [](const StoredRecord &) { return std::make_pair(201, ""); };
  run.run(12 * hour, 12 * hour + 301, working);
  CHECK(!run.accepted.empty());  // starts by itself
  run.run(12 * hour + 301, 12 * hour + 1300, working);
  CHECK(run.waiting.empty() && run.accepted.size() == sequence && run.rejected.empty());
}

static void websiteErrorTests() {
  using namespace website;
  char stored[48], line[48];
  const auto shown = [&](const char *text) {
    memset(stored, 'x', sizeof(stored));
    memset(line, 'x', sizeof(line));
    snprintf(stored, sizeof(stored), "%s", text);
    serialErrorText(line, stored);
    return std::string(line);
  };
  requestError(stored, sizeof(stored), "sync", 503);
  serialErrorText(line, stored);
  CHECK(!strcmp(line, "sync HTTP 503"));
  requestError(stored, sizeof(stored), "telemetry", 0);
  serialErrorText(line, stored);
  CHECK(!strcmp(line, "telemetry connection failed"));
  CHECK(shown("").empty() && shown("website_refuses_every_record") == "website_refuses_every_record");
  CHECK(shown("a\" b=\"c\\\r\nOUTPUT: d") == "a? b??c???OUTPUT? d");
  CHECK(shown("https://192.0.2.1/x") == "https???192.0.2.1?x");
  CHECK(shown("\xC3\xA9\x7F\t%s") == "?????s");
  // An array without an end, and a shorter target.
  memset(stored, 'e', sizeof(stored));
  serialErrorText(line, stored);
  CHECK(std::string(line) == std::string(47, 'e'));
  char small[5];
  serialErrorText(small, stored);
  CHECK(!strcmp(small, "eeee"));
}

int main() {
  codecContract();
  outboxTests();
  outboxIndexTests();
  stuckNodeTests();
  outboxStartTests();
  failedCommitTests();
  keptFileTests();
  brokenChainTests();
  copyDuringMoveTests();
  moveCostTests();
  interruptedMoveTests();
  damagedStateTests();
  firstIdentityTests();
  uncommittedIdentityTests();
  reusedNumberTests();
  powerLossTests();
  sinkTests();
  provisioningTests();
  accessTests();
  europeTests();
  websiteTests();
  recordExportTests();
  websiteDurableTests();
  bindingRowsTests();
  backlogTests();
  publishedIdentityTests();
  pageTicketTests();
  retryScopeTests();
  refusalStreakTests();
  refusedFrontTests();
  refusingNodesTests();
  refusedNodeTests();
  refusalPauseTests();
  restartLoopTests();
  turnByNodeTests();
  websiteSyncTests();
  serialLineTests();
  oneRefusedRecordTests();
  failingBesideRefusedTests();
  turnsBesideUnknownNodeTests();
  deadRecordInBacklogTests();
  fullRingTests();
  routeSwitchedOffTests();
  websiteErrorTests();
  heapRefusalTests();
  uplinkPolicyTests();
  blockWaitTests();
  heapAdmissionTests();
  chunkWriterTests();
  heapTraceTests();
  loginFailureTests();
  clockPolicyTests();
  std::printf("%s: %d/%d gateway core checks\n", failures ? "FAIL" : "PASS", checks - failures, checks);
  return failures ? 1 : 0;
}
