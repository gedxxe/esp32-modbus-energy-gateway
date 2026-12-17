// SPDX-License-Identifier: GPL-3.0-only
// Cross-repository host integration: Energy Station Client <-> Adaptive Gateway.
//
// Built only by tools/test_client_gateway_compatibility.py in a disposable tree:
//  * Adaptive-LoRa c95ee94 sources and host fixtures from the upstream checkout
//    (git archive). Both peers vendor these exact blobs (tools/check_vendor.py).
//  * Client headers from the Client checkout at the pinned commit (44beb33): lora_app_payload.h
//    (encoder), adaptive_lora_sender.h (retry/cursor policy) and
//    adaptive_lora_profile.h (credential profile gate).
//  * Gateway headers from this repository: station_sink.h, outbox.h,
//    gateway_provisioning.h.
// Each node runs the production MulticlientLink + SecureLink with profile-bound
// AL08 credentials over a deterministic simulated channel. The channel is a
// model, not RF evidence (category HOST STATE MACHINE).
#include <Arduino.h>     // upstream host stub: Serial capture
#include <esp_timer.h>   // upstream host stub: host_clock
#include <unity.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <vector>
#include "adaptive_lora_profile.h"   // Client checkout
#include "adaptive_lora_sender.h"    // Client checkout
#include "lora_app_payload.h"        // Client checkout
#include "adaptive/gateway_provisioning.h"
#include "adaptive/outbox.h"
#include "adaptive/station_sink.h"
#include "app/multiclient_link.h"
#include "fake_radio_transport.h"
#include "soak_network.h"

using namespace adaptive_lora;
using namespace adaptive_lora::multiclient;
using adaptive_lora::test::CapturedPacket;
using adaptive_lora::test::FakeRadioTransport;
namespace app = fort::lora_app;
namespace station = fort::adaptive;
namespace gwa = gw::adaptive;

static int failures = 0, checks = 0;
#define CHECK(x) do { ++checks; if (!(x)) { ++failures; std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); } } while (0)

#ifndef CROSS_RULE
#error "CROSS_RULE must name the scheduler under test"
#endif
static constexpr SchedulerRule kRule = static_cast<SchedulerRule>(CROSS_RULE);

// ---------------------------------------------------------------- storage
struct MemoryFile final : gwa::OutboxFile {
  std::vector<uint8_t> data;
  bool exists = false;
  uint32_t cursor = 0;
  gwa::FileStatus open(size_t &size) override { size = data.size(); return exists ? gwa::FileStatus::Present : gwa::FileStatus::Missing; }
  bool create(size_t bytes) override { data.assign(bytes, 0); exists = true; return true; }
  bool read(size_t off, uint8_t *b, size_t n) override {
    if (off + n > data.size()) return false;
    std::memcpy(b, data.data() + off, n); return true;
  }
  bool write(size_t off, const uint8_t *b, size_t n) override {
    if (off + n > data.size()) return false;
    std::memcpy(data.data() + off, b, n); return true;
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
  gwa::FileStatus readLast(uint32_t &value) override { value = last; return last ? gwa::FileStatus::Present : gwa::FileStatus::Missing; }
  bool writeLast(uint32_t value) override { last = value; return true; }
  gwa::FileStatus readCursor(uint32_t &v) override { v = cursor; return cursor ? gwa::FileStatus::Present : gwa::FileStatus::Missing; }
  bool writeCursor(uint32_t v) override { cursor = v; return true; }
};

// ------------------------------------------------------------- fixtures
static DeviceConfig profileConfig(DeviceRole role, uint16_t node, uint32_t frequencyKhz = 915000) {
  DeviceConfig c;
  c.role = role; c.networkId = 7; c.gatewayId = 1; c.nodeId = node;
  c.payloadCeiling = 32; c.workload = Workload::APPLICATION;
  c.rf.frequencyKhz = frequencyKhz;
  c.site = adaptive_lora::test::attenuatedSite();
  return c;
}
static std::vector<uint8_t> encode(const app::Record &r) {
  uint8_t out[app::MAX_BYTES];
  const size_t n = app::encode(r, out);
  if (!n) { std::printf("Client encoder refused a fixture\n"); std::exit(2); }
  return std::vector<uint8_t>(out, out + n);
}
static constexpr uint32_t DAY = 20430;
static app::Record checkpoint(uint8_t index, double energy, uint8_t profile) {
  app::Record r; r.kind = app::POWER_CHECKPOINT; r.profile = profile; r.index = index; r.key = DAY;
  const uint32_t t = fort::captureTarget(DAY, index);
  r.started = t; r.captured = t + 1; r.energy = energy; return r;
}
static app::Record gasHour(uint8_t hour, double total, float standard) {
  app::Record r; r.kind = app::GAS_HOURLY; r.profile = app::GAS_PROFILE; r.index = hour; r.key = DAY;
  const uint32_t t = fort::flow_meter::hourAt(DAY, hour);
  r.started = t + 1; r.captured = t + 2;
  r.gas.total = total; r.gas.temperature = 31.25f; r.gas.pressure = NAN;  // missing stays missing
  r.gas.actual = 14.5f; r.gas.standard = standard; return r;
}
static app::Record live(uint32_t key, uint32_t seq, double energy, bool current) {
  app::Record r; r.kind = app::POWER_TELEMETRY; r.key = key; r.sequence = seq;
  r.captured = 1796145327u + seq * 60; r.energy = energy; r.currentPresent = current; r.currentA = 7.25;
  return r;
}

struct Offer { uint8_t kind; std::vector<uint8_t> bytes; };

struct Node {
  uint16_t id = 0;
  bool gateway = false, powered = true;
  FakeRadioTransport radio;
  SerialLogger log;
  std::unique_ptr<adaptive_lora::test::soak::Credentials> credentials;
  std::unique_ptr<SecureLink> security;
  std::unique_ptr<PayloadPort> port;
  std::unique_ptr<MulticlientLink> link;
  RadioEvent pending;
  bool hasPending = false;
  // Client application (station core 1 + adapter outcome mapping).
  station::Sender sender;
  std::vector<Offer> records;  // In archive order; `cursor` is the persisted LoRa cursor.
  size_t cursor = 0;
  uint32_t inFlight = 0;
  unsigned outcomes[8] = {};
  unsigned cursorAdvances = 0, telemetrySent = 0, earlyAdvance = 0;
  uint64_t doneAt = 0;
};

// Mirrors outcomeOf() in the Client's firmware/src/adaptive_lora_link.cpp.
static uint8_t outcomeOf(PayloadResult r) {
  switch (r) {
    case PayloadResult::ACCEPTED: return station::RESULT_ACCEPTED;
    case PayloadResult::MISSING: return station::RESULT_MISSING;
    case PayloadResult::NOT_ADMITTED: return station::RESULT_NOT_ADMITTED;
    default: return station::RESULT_UNKNOWN;
  }
}

class Net {
 public:
  std::function<bool(MessageType, size_t from, size_t to)> drop;
  uint64_t now = 0;
  uint32_t tickUs = 2000;
  uint64_t storageLatencyUs = 60000;
  MemoryFile file;
  gwa::Outbox *outbox = nullptr;
  gwa::StationSink *sink = nullptr;
  std::vector<std::pair<uint64_t, gwa::PendingWrite>> queue;
  unsigned gatewayBoots = 0;

  Net(uint16_t clients, uint16_t registered) : registered_(registered) {
    for (uint16_t i = 0; i <= clients; ++i) {
      nodes_.emplace_back(new Node);
      Node &n = *nodes_.back();
      n.id = uint16_t(i ? registeredId(uint16_t(i - 1), 1) : 1);
      n.gateway = i == 0;
      start(i);
    }
  }
  Node &gateway() { return *nodes_[0]; }
  Node &client(size_t i) { return *nodes_[i + 1]; }
  size_t clients() const { return nodes_.size() - 1; }

  void restart(size_t i) { start(i); }

  void tick() {
    host_clock::set(now);
    if (air_ && now >= airEnd_) finishAir();
    // Storage owner completes writes after a realistic flash latency.
    for (auto it = queue.begin(); it != queue.end();) {
      if (now >= it->first) {
        sink->completed(it->second.key, outbox->admit(it->second.record));
        it = queue.erase(it);
      } else ++it;
    }
    for (size_t i = 0; i < nodes_.size(); ++i) {
      Node &n = *nodes_[i];
      if (!n.powered) continue;
      RadioEvent event;
      if (n.hasPending && now >= n.pending.completionUs) { event = n.pending; n.hasPending = false; }
      host_clock::set(now);
      if (n.gateway) sink->setNow(now);
      else clientApplication(n, false);
      n.link->update(now, event);
      if (n.gateway) observe(n);
      else clientApplication(n, true);
      while (!n.log.empty()) n.log.drain();
    }
    startAir();
    Serial.output.clear();
    now += tickUs;
  }
  void runFrames(unsigned frames) {
    const uint64_t end = (now / kAdaptivePeriodUs + frames) * kAdaptivePeriodUs;
    while (now < end) tick();
  }
  bool allDone() const {
    for (size_t i = 1; i < nodes_.size(); ++i)
      if (nodes_[i]->cursor < nodes_[i]->records.size()) return false;
    return true;
  }
  void runUntilDone(unsigned maxFrames) {
    const uint64_t end = (now / kAdaptivePeriodUs + maxFrames) * kAdaptivePeriodUs;
    while (now < end && !allDone()) tick();
  }

  static bool lookup(void *self, uint64_t key, uint32_t crc, gwa::Lookup &out) {
    auto &net = *static_cast<Net *>(self);
    if (!net.outbox->online()) return false;
    out = net.outbox->lookup(key, crc); return true;
  }
  static bool enqueue(void *self, const gwa::PendingWrite &w) {
    auto &net = *static_cast<Net *>(self);
    if (net.queue.size() >= 4) return false;
    net.queue.push_back({net.now + net.storageLatencyUs, w}); return true;
  }

 private:
  void start(size_t i) {
    Node &n = *nodes_[i];
    const DeviceConfig c = profileConfig(n.gateway ? DeviceRole::GATEWAY : DeviceRole::CLIENT, n.id);
    n.link.reset();
    if (!n.credentials) {
      uint8_t digest[kNetworkProfileDigestBytes];
      if (!networkProfileDigest(c, digest)) std::exit(2);
      n.credentials.reset(new adaptive_lora::test::soak::Credentials(c, registered_, digest));
    }
    n.log.begin(c);
    n.security.reset(new SecureLink);
    TEST_ASSERT_NULL(n.security->load(*n.credentials, c, adaptive_lora::test::soak::soakEntropy));
    if (!n.security->profileBound()) TEST_FAIL_MESSAGE("AL08 profile binding expected");
    if (n.gateway) {
      ++gatewayBoots;
      // A Gateway reset loses RAM (queue, sink) but keeps the outbox file.
      queue.clear();
      static gwa::Outbox box;
      static gwa::StationSink stationSink;
      outbox = &box; sink = &stationSink;
      if (box.begin(file, 256)) TEST_FAIL_MESSAGE("outbox begin");
      static std::vector<gwa::ClientState> table;
      table.assign(n.security->population(), gwa::ClientState{});
      stationSink.configure(1, n.security->population(), n.security->generationTag(), {lookup, enqueue, this}, table.data());
      n.port.reset(new PayloadPort(gwa::StationSink::deliver, &stationSink));
    } else {
      // A Client reset loses the sender and its in-flight offer, never the cursor.
      n.port.reset(new PayloadPort());
      n.sender = station::Sender{};
      n.inFlight = 0;
    }
    n.link.reset(new MulticlientLink(c, n.radio, n.log, *n.port, n.security->population(), c.payloadCeiling,
                                     *n.security, true, kFirmwareAdrRule, kRule));
    n.radio = FakeRadioTransport{};
    n.hasPending = false;
    if (air_ && airSender_ == i) air_ = false;
  }
  void observe(Node &g) {
    const auto t = g.link->telemetry();
    sink->setSession(t.session);
    if (t.peer.seen) sink->contact(t.peer.peer, t.peer.atUs, t.peer.metrics, t.peer.rssi, t.peer.snr, t.lastDataSf);
  }
  // Station core-1 selection + core-0 adapter, collapsed into one loop.
  void clientApplication(Node &n, bool afterLink) {
    const uint32_t ms = uint32_t(now / 1000);
    if (afterLink) {
      if (n.inFlight && !n.port->pending()) {
        const uint8_t outcome = outcomeOf(n.port->result());
        ++n.outcomes[outcome];
        const uint32_t id = n.inFlight;
        n.inFlight = 0;
        const auto event = n.sender.onResult(id, outcome, ms);
        if (event == station::EVENT_SAVE_CURSOR) {
          if (outcome != station::RESULT_ACCEPTED) ++n.earlyAdvance;
          ++n.cursor; ++n.cursorAdvances; n.sender.cursorSaved();
          if (n.cursor == n.records.size()) n.doneAt = now;
        } else if (event == station::EVENT_TELEMETRY_SENT) {
          ++n.cursor; ++n.telemetrySent;
          if (n.cursor == n.records.size()) n.doneAt = now;
        } else if (n.sender.idle() && n.cursor < n.records.size() &&
                   n.records[n.cursor].kind == station::KIND_TELEMETRY) {
          // A dropped snapshot: the station would offer a newer one later.
        }
      }
      return;
    }
    if (n.sender.idle() && n.cursor < n.records.size()) {
      const Offer &o = n.records[n.cursor];
      n.sender.begin(o.kind, 0, DAY, uint8_t(n.cursor), o.bytes.data(), o.bytes.size());
    }
    if (n.sender.readyToOffer(ms) && !n.port->pending()) {
      const auto &p = n.sender.pending;
      if (n.port->submit(p.bytes, p.length) == SubmitResult::QUEUED) {
        n.sender.offeredNow();
        n.inFlight = p.id;
      }
    }
  }
  void startAir() {
    for (size_t i = 0; i < nodes_.size(); ++i) {
      Node &n = *nodes_[i];
      if (!n.powered || !n.radio.transmitting() || (air_ && airSender_ == i)) continue;
      if (air_) TEST_FAIL_MESSAGE("two transmissions overlap");
      air_ = true; airSender_ = i; airSf_ = n.radio.sf;
      airEnd_ = now + airAtSf(n.radio.lastTx.length, airSf_);
    }
  }
  void finishAir() {
    air_ = false;
    Node &tx = *nodes_[airSender_];
    const CapturedPacket packet = tx.radio.lastTx;
    const auto type = MessageType(packet.bytes[3]);
    if (tx.powered && tx.radio.transmitting()) {
      tx.pending = tx.radio.completeTx();
      tx.pending.hasCompletionTime = true;
      tx.pending.completionUs = airEnd_;
      tx.hasPending = true;
    }
    for (size_t i = 0; i < nodes_.size(); ++i) {
      Node &rx = *nodes_[i];
      if (i == airSender_ || !rx.powered || rx.hasPending || !rx.radio.receiving() || rx.radio.sf != airSf_) continue;
      if ((i == 0) == (airSender_ == 0)) continue;
      if (drop && drop(type, airSender_, i)) continue;
      rx.pending = rx.radio.deliver(packet);
      rx.pending.metrics = true; rx.pending.snr = 7.5f; rx.pending.rssi = -61.0f;
      rx.pending.hasCompletionTime = true;
      rx.pending.completionUs = airEnd_;
      rx.hasPending = true;
    }
  }

  uint16_t registered_;
  std::vector<std::unique_ptr<Node>> nodes_;
  bool air_ = false;
  size_t airSender_ = 0;
  uint8_t airSf_ = kBaseSf;
  uint64_t airEnd_ = 0;
};

static Offer durable(const app::Record &r) { return {station::KIND_DURABLE, encode(r)}; }
static Offer snapshot(const app::Record &r) { return {station::KIND_TELEMETRY, encode(r)}; }

// Every stored record must be byte-identical to exactly one Client offer, from that Client.
static void checkOutbox(Net &net, size_t expected) {
  CHECK(net.outbox->stored() == expected);
  size_t matched = 0;
  for (uint32_t s = 1; s <= net.outbox->lastSequence(); ++s) {
    gwa::StoredRecord r;
    if (!net.outbox->read(s, r)) continue;
    bool found = false;
    for (size_t c = 0; c < net.clients(); ++c) {
      const Node &n = net.client(c);
      for (const auto &o : n.records)
        if (o.kind == station::KIND_DURABLE && o.bytes.size() == r.length &&
            !std::memcmp(o.bytes.data(), r.bytes, r.length)) {
          found = true;
          CHECK(r.client == n.id);  // Attribution follows the authenticated source.
        }
    }
    CHECK(found);
    matched += found;
  }
  CHECK(matched == expected);
}

// ------------------------------------------------------------- scenarios
static void profileGates() {
  // Client's own gate (adaptive_lora_profile.h) accepts the shared AL08 profile.
  station::Credential c;
  c.clients = 1;
  DeviceConfig cfg = profileConfig(DeviceRole::CLIENT, 2);
  TEST_ASSERT_TRUE(encodeConfig(cfg, c.device, sizeof(c.device)));
  uint8_t digest[kNetworkProfileDigestBytes];
  networkProfileDigest(cfg, digest);
  std::memcpy(c.record + station::CLIENT_RECORD_SIZE, digest, sizeof(digest));
  CHECK(station::validateProfile(c) == nullptr);
  // A Gateway record presented to the station is refused by the Client gate.
  DeviceConfig gwc = profileConfig(DeviceRole::GATEWAY, 1);
  TEST_ASSERT_TRUE(encodeConfig(gwc, c.device, sizeof(c.device)));
  CHECK(station::validateProfile(c) != nullptr);
  // One-sided frequency change: the profile digest no longer matches.
  DeviceConfig moved = profileConfig(DeviceRole::CLIENT, 2, 916000);
  uint8_t other[kNetworkProfileDigestBytes];
  networkProfileDigest(moved, other);
  CHECK(std::memcmp(digest, other, sizeof(digest)) != 0);
  adaptive_lora::test::soak::Credentials wrong(cfg, 1, other);
  SecureLink link;
  const char *error = link.load(wrong, cfg, adaptive_lora::test::soak::soakEntropy);
  CHECK(error && !std::strcmp(error, "security_profile_mismatch"));
  // A Client ID outside the registry cannot load.
  DeviceConfig stranger = profileConfig(DeviceRole::CLIENT, 9);
  networkProfileDigest(stranger, other);
  adaptive_lora::test::soak::Credentials outside(stranger, 4, other);
  CHECK(link.load(outside, stranger, adaptive_lora::test::soak::soakEntropy) != nullptr);
  // The Client's ceiling and the Gateway's must both be exactly 32 bytes.
  CHECK(app::PAYLOAD_CEILING == kDefaultPayloadCeiling && app::PAYLOAD_CEILING == 32);
  CHECK(kWireVersion == 7 && kScheduleVersion == 4 && kHeaderSize == 28 && kMaxFrameSize == 96);
}

static void pointToPoint() {
  Net net(1, 1);
  Node &c = net.client(0);
  c.records = {durable(checkpoint(0, 412691.0, 7)), durable(gasHour(23, 98765.4321, 11.75f)),
               snapshot(live(0x80000001u, 1, 412692.5, false)), snapshot(live(0x80000001u, 2, 412693.5, true))};
  CHECK(c.records[0].bytes.size() == 17 && c.records[1].bytes.size() == 32 &&
        c.records[2].bytes.size() == 25 && c.records[3].bytes.size() == 29);
  net.runUntilDone(80);
  CHECK(net.allDone());
  CHECK(c.cursorAdvances == 2 && c.telemetrySent == 2 && c.earlyAdvance == 0);
  CHECK(c.outcomes[station::RESULT_MISSING] >= 2);   // each durable record: deferred once
  CHECK(c.outcomes[station::RESULT_NOT_ADMITTED] == 0 && c.sender.stop == station::STOP_NONE);
  checkOutbox(net, 2);
  const auto &state = net.sink->client(0);
  CHECK(state.hasGas && state.gas.standard == 11.75f && std::isnan(state.gas.pressure) && state.gas.hour == 23);
  CHECK(state.hasCheckpoint && state.checkpoint.energy == 412691.0 && state.checkpoint.profile == 7);
  CHECK(state.hasTelemetry && state.live.sequence == 2 && state.live.currentPresent && state.live.current == 7.25f);
  CHECK(state.contact && state.metrics && state.rssi == -61.0f);
  CHECK(net.gateway().link->telemetry().persisted == 0);  // durability is reported by the sink, not the link
  std::printf("  PTP: done at %.1f s, outcomes accepted=%u missing=%u unknown=%u\n", c.doneAt / 1e6,
              c.outcomes[1], c.outcomes[2], c.outcomes[3]);
}

static void lostAcknowledgement() {
  Net net(1, 1);
  Node &c = net.client(0);
  c.records = {durable(checkpoint(1, 1000.25, 0))};
  // Drop every signed bitmap until the record is durably stored and twice after.
  unsigned dropped = 0;
  net.drop = [&](MessageType type, size_t, size_t) {
    if (type != MessageType::ACK_BITMAP || net.outbox->stored() == 0) return false;
    return dropped++ < 6;
  };
  net.runUntilDone(120);
  CHECK(net.allDone() && dropped >= 6);
  CHECK(c.cursorAdvances == 1 && c.earlyAdvance == 0);
  checkOutbox(net, 1);  // retransmissions never created a second record
  CHECK(net.sink->counters().durableDuplicates >= 1);
}

static void gatewayRestart() {
  Net net(1, 1);
  Node &c = net.client(0);
  c.records = {durable(checkpoint(2, 2000.5, 0)), durable(checkpoint(3, 2001.5, 0))};
  // Restart the Gateway right after the first record became durable but before its ACK.
  bool restarted = false;
  net.drop = [&](MessageType type, size_t, size_t) {
    return type == MessageType::ACK_BITMAP && net.outbox->stored() == 1 && !restarted;
  };
  const uint64_t end = 200ull * kAdaptivePeriodUs;
  while (net.now < end && !net.allDone()) {
    net.tick();
    if (!restarted && net.outbox->stored() == 1) {
      net.runFrames(2);
      net.restart(0);
      restarted = true;
    }
  }
  CHECK(restarted && net.gatewayBoots == 2 && net.allDone());
  checkOutbox(net, 2);
  CHECK(c.earlyAdvance == 0 && c.cursorAdvances == 2);
}

static void clientRestart() {
  Net net(1, 1);
  Node &c = net.client(0);
  c.records = {durable(gasHour(5, 50.5, 3.5f)), durable(gasHour(6, 52.0, 3.75f))};
  bool restarted = false;
  const uint64_t end = 200ull * kAdaptivePeriodUs;
  while (net.now < end && !net.allDone()) {
    net.tick();
    // Reset the Client after the Gateway stored the record but before the cursor moved.
    if (!restarted && net.outbox->stored() == 1 && c.cursor == 0) { net.restart(1); restarted = true; }
  }
  CHECK(restarted && net.allDone());
  checkOutbox(net, 2);
  CHECK(c.cursorAdvances == 2 && c.earlyAdvance == 0);
}

struct Spread { unsigned clients = 0; double worstDoneS = 0, meanDoneS = 0; unsigned missing = 0, unknown = 0; };

static Spread multipoint(uint16_t clients, unsigned maxFrames) {
  Net net(clients, clients);
  for (size_t i = 0; i < net.clients(); ++i) {
    Node &c = net.client(i);
    const bool gas = i % 2;
    c.records = {gas ? durable(gasHour(uint8_t(i % 24), 100.0 + i, float(i))) : durable(checkpoint(uint8_t(i % 10), 1000.0 + i, 0)),
                 snapshot(live(0x80000100u + uint32_t(i), 1, 1000.5 + i, i % 3 == 0)),
                 gas ? durable(gasHour(uint8_t((i + 1) % 24), 101.0 + i, float(i) + 0.5f))
                     : durable(checkpoint(uint8_t((i + 1) % 10), 1001.0 + i, 0))};
  }
  net.runUntilDone(maxFrames);
  Spread s; s.clients = clients;
  CHECK(net.allDone());
  double total = 0;
  for (size_t i = 0; i < net.clients(); ++i) {
    const Node &c = net.client(i);
    CHECK(c.earlyAdvance == 0 && c.outcomes[station::RESULT_NOT_ADMITTED] == 0 && c.sender.stop == station::STOP_NONE);
    CHECK(c.cursorAdvances == 2);
    const double t = c.doneAt / 1e6;
    s.worstDoneS = std::max(s.worstDoneS, t); total += t;
    s.missing += c.outcomes[station::RESULT_MISSING]; s.unknown += c.outcomes[station::RESULT_UNKNOWN];
    const auto &state = net.sink->client(uint16_t(i));
    CHECK(state.id == c.id && state.acknowledged >= 3);
  }
  checkOutbox(net, 2u * clients);
  s.meanDoneS = total / clients;
  return s;
}

int main() {
  std::printf("Client-Gateway cross test, scheduler=%s\n", schedulerRuleName(kRule));
  profileGates();
  pointToPoint();
  lostAcknowledgement();
  gatewayRestart();
  clientRestart();
  for (uint16_t n : {2, 4, 8, 16, 32}) {
    const Spread s = multipoint(n, 40 + 12 * n);
    std::printf("  PTMP %2u Clients: all records accepted, mean %.0f s, worst %.0f s, MISSING %u, UNKNOWN %u\n",
                s.clients, s.meanDoneS, s.worstDoneS, s.missing, s.unknown);
  }
  std::printf("%s: %d/%d cross-repository checks (%s)\n", failures ? "FAIL" : "PASS", checks - failures, checks,
              schedulerRuleName(kRule));
  return failures ? 1 : 0;
}
