// SPDX-License-Identifier: GPL-3.0-only
// End-to-end commissioning test with REAL provisioning artifacts.
//
// tools/test_client_gateway_compatibility.py runs upstream tools/secure_provision.py
// (c95ee94) into a private temporary directory and passes the files here:
//   test_provisioned_link <profile-name> <gateway-1.csv> <client-2.csv> <client-3.csv>
// Each file goes through the parser and gate of the side that will receive it
// in the field: gateway-1.csv through this Gateway's parseGatewayCsv +
// SecureLink pre-check, client-*.csv through the Client's own
// parseCredentialCsv + validateProfile (pinned Client commit). The accepted bytes are then
// loaded by the production SecureLink/NvsConfigStore on each node and the
// production MulticlientLink and airtime-lease transport run over a simulated
// channel and flash. HOST STATE MACHINE evidence.
#include <Arduino.h>
#include <esp_timer.h>
#include <unity.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <vector>
#include "adaptive_lora_profile.h"   // Client checkout: profile gate
#include "adaptive_lora_sender.h"    // Client checkout: retry and cursor policy
#include "adaptive_lora_store.h"     // Client checkout: credential CSV parser
#include "lora_app_payload.h"        // Client checkout: encoder
#include "adaptive/gateway_provisioning.h"
#include "adaptive/pairing_assignments.h"
#include "adaptive/outbox.h"
#include "adaptive/station_sink.h"
#include "airtime_ledger.h"
#include "app/multiclient_link.h"
#include "app/nvs_config_store.h"
#include "common/radio/airtime_accountant.h"
#include "fake_radio_transport.h"

using namespace adaptive_lora;
using namespace adaptive_lora::multiclient;
using adaptive_lora::test::CapturedPacket;
using adaptive_lora::test::FakeRadioTransport;
namespace app = fort::lora_app;
namespace station = fort::adaptive;
namespace gwa = gw::adaptive;

static int failures = 0, checks = 0;
#define CHECK(x) do { ++checks; if (!(x)) { ++failures; std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); } } while (0)

static std::string slurp(const char *path) {
  std::ifstream f(path, std::ios::binary);
  std::stringstream s;
  s << f.rdbuf();
  return s.str();
}

// NVS stand-in with the namespaces and keys the firmware uses. Credentials are
// read-only; alora_ses survives restarts like flash.
struct Store final : ConfigStorage {
  std::vector<uint8_t> device, record;
  std::map<std::string, std::vector<uint8_t>> session;
  int open = 0;
  bool begin(const char *name, bool readOnly) override {
    if (open) return false;
    if (!strcmp(name, "alora_v7cfg") && readOnly) open = 1;
    else if (!strcmp(name, "alora_sec") && readOnly) open = 2;
    else if (!strcmp(name, "alora_ses")) open = 3;
    else return false;
    return true;
  }
  const std::vector<uint8_t> *find(const char *key) const {
    if (open == 1 && !strcmp(key, "device")) return &device;
    if (open == 2 && !strcmp(key, "v7")) return &record;
    if (open == 3) { auto it = session.find(key); return it == session.end() ? nullptr : &it->second; }
    return nullptr;
  }
  size_t getBytesLength(const char *key) override { auto *v = find(key); return v ? v->size() : 0; }
  size_t getBytes(const char *key, void *out, size_t cap) override {
    auto *v = find(key);
    if (!v || cap < v->size()) return 0;
    memcpy(out, v->data(), v->size());
    return v->size();
  }
  size_t putBytes(const char *key, const void *b, size_t n) override {
    if (open != 3) return 0;
    auto *p = static_cast<const uint8_t *>(b);
    session[key].assign(p, p + n);
    return n;
  }
  void end() override { open = 0; }
};

static uint64_t nowUs() { return uint64_t(esp_timer_get_time()); }

// Model the unconfigured driver's observables. The same wrapper used by both
// firmware images owns admission and the flash-backed ledger.
class HostDriver {
 public:
  FakeRadioTransport radio;
  AirtimeAccountant charges;
  RadioEvent completion{};
  uint32_t txAir = 0;
  uint64_t started = 0;
  const AirtimeAccountant &airtime() const { return charges; }
  uint8_t spreadingFactor() const { return radio.sf; }
  int16_t receive() { return radio.receive(); }
  int16_t transmit(const uint8_t *b, size_t n, uint64_t now, uint64_t launch) {
    if (!b || n < kHeaderSize || n > kRadioPacketLimit || transmitting()) return radio_status::packetTooLong;
    const uint32_t air = airAtSf(n, radio.sf);
    charges.admit(now, air + kTxTimeoutUs);
    const int16_t r = radio.transmit(b, n, now, launch);
    if (r) charges.refund();
    else {
      charges.deferCompletion(now + kTxTimeoutUs);
      txAir = air;
      started = now;
    }
    return r;
  }
  bool transmitting() const { return radio.transmitting(); }
  bool receiving() const { return radio.receiving(); }
  bool healthy() const { return radio.healthy(); }
  uint32_t timeOnAir(size_t n) { return airAtSf(n, radio.sf); }
  int16_t setSpreadingFactor(uint8_t sf) { return radio.setSpreadingFactor(sf); }
  RadioEvent poll(uint64_t now) {
    if (completion.type != RadioEventType::TX_DONE) return {};
    charges.settle(now, uint32_t(std::clamp<uint64_t>(now - started, txAir, txAir + kTxTimeoutUs)));
    const auto event = completion;
    completion = {};
    radio.completeTx();
    return event;
  }
};

struct MemoryFile final : gwa::OutboxFile {
  std::vector<uint8_t> data;
  bool exists = false;
  uint32_t cursor = 0;
  gwa::FileStatus open(size_t &size) override { size = data.size(); return exists ? gwa::FileStatus::Present : gwa::FileStatus::Missing; }
  bool create(size_t n) override { data.assign(n, 0); exists = true; return true; }
  bool read(size_t o, uint8_t *b, size_t n) override { if (o + n > data.size()) return false; memcpy(b, data.data() + o, n); return true; }
  bool write(size_t o, const uint8_t *b, size_t n) override { if (o + n > data.size()) return false; memcpy(data.data() + o, b, n); return true; }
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

static int entropy(void *, unsigned char *out, size_t n) {
  static uint32_t calls = 0;
  ++calls;
  for (size_t i = 0; i < n; ++i) out[i] = uint8_t((calls >> (8 * (i % 4))) ^ (i * 29 + 11));
  return 0;
}

struct Node {
  bool gateway = false;
  Store store;
  DeviceConfig config{};
  HostDriver driver;
  airtime_ledger::Transport<HostDriver> radio{driver, nowUs};
  airtime_ledger::Record flash;
  bool haveFlash = false;
  SerialLogger log;
  std::unique_ptr<SecureLink> security;
  std::unique_ptr<PayloadPort> port;
  std::unique_ptr<MulticlientLink> link;
  RadioEvent pending;
  bool hasPending = false;
  uint64_t bootUs = 0, firstTxUs = 0;
  unsigned boots = 0, transmissions = 0;
  std::vector<std::pair<uint64_t, uint32_t>> airLog;  // (end, airtime) of every completed TX
  station::Sender sender;
  std::vector<std::vector<uint8_t>> records;
  std::vector<uint8_t> kinds;
  size_t cursor = 0;
  uint32_t inFlight = 0;
  unsigned accepted = 0, notAdmitted = 0, earlyAdvance = 0;
  uint64_t firstDelivery = 0, doneAt = 0;
};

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
  uint64_t now = 0;
  const uint32_t tick = 2000;
  MemoryFile file;
  gwa::Outbox outbox;
  gwa::StationSink sink;
  std::vector<gwa::ClientState> table;
  std::vector<std::pair<uint64_t, gwa::PendingWrite>> queue;
  std::vector<std::unique_ptr<Node>> nodes;

  static bool lookup(void *self, uint64_t key, uint32_t crc, gwa::Lookup &out) {
    auto &n = *static_cast<Net *>(self);
    if (!n.outbox.online()) return false;
    out = n.outbox.lookup(key, crc); return true;
  }
  static bool enqueue(void *self, const gwa::PendingWrite &w) {
    auto &n = *static_cast<Net *>(self);
    if (n.queue.size() >= 4) return false;
    n.queue.push_back({n.now + 50000, w}); return true;
  }

  const char *boot(Node &n) {
    n.link.reset();
    const char *error = NvsConfigStore(n.store).load(n.config);
    if (error) return error;
    if (n.gateway != (n.config.role == DeviceRole::GATEWAY)) return "role_mismatch";
    n.security.reset(new SecureLink);
    if ((error = n.security->load(n.store, n.config, entropy))) return error;
    if (!n.security->profileBound()) return "not_profile_bound";
    const auto &profile = *regulatory::find(n.config.site.profile);
    if (air_ && nodes[airSender_].get() == &n) {
      const auto start = airEnd_ - n.driver.txAir;
      if (now > start) n.airLog.push_back({now, uint32_t(now - start)});
      air_ = false;
    }
    n.driver = HostDriver{};
    airtime_ledger::Binding binding;
    std::copy_n(n.store.record.data(), binding.credential.size(), binding.credential.data());
    binding.profile = uint8_t(n.config.site.profile);
    binding.revision = n.config.site.revision;
    n.radio.ledger.configure(regulatory::accessRules(profile, n.gateway), binding, now, n.haveFlash ? &n.flash : nullptr);
    n.radio.ledger.expectFrame(n.gateway ? gatewayFrameTxUs(std::min<uint16_t>(n.security->population(), kMaxClients)) :
        clientFrameTxUs(n.config.payloadCeiling));
    n.log.begin(n.config);
    if (n.gateway) {
      queue.clear();
      if (outbox.begin(file, 256)) return "outbox";
      table.assign(n.security->population(), gwa::ClientState{});
      sink.configure(n.config.gatewayId, n.security->population(), n.security->generationTag(), {lookup, enqueue, this}, table.data());
      n.port.reset(new PayloadPort(gwa::StationSink::deliver, &sink));
    } else {
      n.port.reset(new PayloadPort());
      n.sender = station::Sender{};
      n.inFlight = 0;
    }
    n.link.reset(new MulticlientLink(n.config, n.radio, n.log, *n.port, n.security->population(),
                                     n.config.payloadCeiling, *n.security, true, kFirmwareAdrRule, kFirmwareSchedulerRule));
    n.hasPending = false;
    n.bootUs = now;
    n.firstTxUs = 0;
    ++n.boots;
    return nullptr;
  }

  void step() {
    host_clock::set(now);
    if (air_ && now >= airEnd_) finishAir();
    for (auto it = queue.begin(); it != queue.end();) {
      if (now >= it->first) { sink.completed(it->second.key, outbox.admit(it->second.record)); it = queue.erase(it); }
      else ++it;
    }
    for (auto &p : nodes) {
      Node &n = *p;
      host_clock::set(now);
      RadioEvent event = n.radio.poll(now);
      if (n.hasPending && now >= n.pending.completionUs) { event = n.pending; n.hasPending = false; }
      if (n.gateway) sink.setNow(now);
      else application(n, false);
      n.link->update(now, event);
      const bool quiet = n.link->safeToRefreshDisplay(now, airtime_ledger::kFlashGapUs) ||
          (!n.gateway && n.link->idleForDelivery() && n.radio.ledger.deferredForLease(now));
      if (quiet && n.radio.ledger.prepare(now, n.flash)) {
        n.haveFlash = true;
        n.radio.ledger.confirm(true);
      }
      if (n.gateway) {
        const auto t = n.link->telemetry();
        sink.setSession(t.session);
        if (t.peer.seen) sink.contact(t.peer.peer, t.peer.atUs, t.peer.metrics, t.peer.rssi, t.peer.snr, t.lastDataSf);
      } else application(n, true);
      while (!n.log.empty()) n.log.drain();
    }
    startAir();
    Serial.output.clear();
    now += tick;
  }
  void runUntil(uint64_t end) { while (now < end) step(); }
  bool done() const {
    for (const auto &p : nodes) if (!p->gateway && p->cursor < p->records.size()) return false;
    return true;
  }

 private:
  void application(Node &n, bool after) {
    const uint32_t ms = uint32_t(now / 1000);
    if (after) {
      if (n.inFlight && !n.port->pending()) {
        const uint8_t outcome = outcomeOf(n.port->result());
        if (outcome == station::RESULT_NOT_ADMITTED) ++n.notAdmitted;
        const uint32_t id = n.inFlight;
        n.inFlight = 0;
        const auto ev = n.sender.onResult(id, outcome, ms);
        if (ev == station::EVENT_SAVE_CURSOR || ev == station::EVENT_TELEMETRY_SENT) {
          if (outcome != station::RESULT_ACCEPTED) ++n.earlyAdvance;
          ++n.accepted; ++n.cursor;
          if (!n.firstDelivery) n.firstDelivery = now;
          if (ev == station::EVENT_SAVE_CURSOR) n.sender.cursorSaved();
          if (n.cursor == n.records.size()) n.doneAt = now;
        }
      }
      return;
    }
    if (n.sender.idle() && n.cursor < n.records.size())
      n.sender.begin(n.kinds[n.cursor], 0, 0, uint8_t(n.cursor), n.records[n.cursor].data(), n.records[n.cursor].size());
    if (n.sender.readyToOffer(ms) && !n.port->pending() &&
        n.port->submit(n.sender.pending.bytes, n.sender.pending.length) == SubmitResult::QUEUED) {
      n.sender.offeredNow();
      n.inFlight = n.sender.pending.id;
    }
  }
  void startAir() {
    for (size_t i = 0; i < nodes.size(); ++i) {
      Node &n = *nodes[i];
      if (!n.radio.transmitting() || (air_ && airSender_ == i)) continue;
      if (air_) TEST_FAIL_MESSAGE("two transmissions overlap");
      air_ = true; airSender_ = i; airSf_ = n.driver.radio.sf;
      airEnd_ = now + n.driver.txAir;
      ++n.transmissions;
      if (!n.firstTxUs) n.firstTxUs = now;
    }
  }
  void finishAir() {
    air_ = false;
    Node &tx = *nodes[airSender_];
    const CapturedPacket packet = tx.driver.radio.lastTx;
    if (tx.radio.transmitting()) {
      tx.airLog.push_back({airEnd_, tx.driver.txAir});
      tx.driver.completion.type = RadioEventType::TX_DONE;
      tx.driver.completion.hasCompletionTime = true;
      tx.driver.completion.completionUs = airEnd_;
    }
    for (size_t i = 0; i < nodes.size(); ++i) {
      Node &rx = *nodes[i];
      if (i == airSender_ || rx.hasPending || !rx.radio.receiving() || rx.driver.radio.sf != airSf_) continue;
      if (rx.gateway == tx.gateway) continue;
      rx.pending = rx.driver.radio.deliver(packet);
      rx.pending.metrics = true; rx.pending.rssi = -80; rx.pending.snr = 6;
      rx.pending.hasCompletionTime = true;
      rx.pending.completionUs = airEnd_;
      rx.hasPending = true;
    }
  }
  bool air_ = false;
  size_t airSender_ = 0;
  uint8_t airSf_ = kBaseSf;
  uint64_t airEnd_ = 0;
};

// Largest transmit time inside any window of the profile, from the actual log.
static uint64_t worstWindowAir(const std::vector<std::pair<uint64_t, uint32_t>> &log, uint64_t windowUs) {
  uint64_t worst = 0;
  for (const auto &[end, air] : log) {
    for (const uint64_t bound : {end, end - air + windowUs}) {
      const uint64_t first = bound > windowUs ? bound - windowUs : 0;
      uint64_t sum = 0;
      for (const auto &[finish, span] : log) {
        const uint64_t low = std::max(first, finish - span), high = std::min(bound, finish);
        if (high > low) sum += high - low;
      }
      worst = std::max(worst, sum);
    }
  }
  return worst;
}

int main(int argc, char **argv) {
  const bool incremental = argc == 6 && !strcmp(argv[5], "incremental");
  if (argc != 5 && !incremental) {
    std::puts("usage: test_provisioned_link <profile> <gateway.csv> <client-2.csv> <client-3.csv> [incremental]");
    return 2;
  }
  std::printf("Provisioned link, profile=%s, scheduler=%s\n", argv[1], schedulerRuleName(kFirmwareSchedulerRule));
  Net net;
  // Gateway file -> this Gateway's gate, exactly as the dashboard command does.
  const std::string gcsv = slurp(argv[2]);
  static gwa::GatewayBundle bundle;
  const char *gerr = gwa::parseGatewayCsv(gcsv.data(), gcsv.size(), bundle);
  if (gerr) std::printf("gateway gate: %s\n", gerr);
  CHECK(gerr == nullptr);
  {
    gwa::BundleStorage copy(bundle);
    SecureLink check;
    CHECK(check.load(copy, bundle.config, entropy) == nullptr);
  }
  auto gw = std::make_unique<Node>();
  gw->gateway = true;
  gw->store.device.assign(bundle.device, bundle.device + sizeof(bundle.device));
  gw->store.record.assign(bundle.record, bundle.record + bundle.recordSize);
  net.nodes.push_back(std::move(gw));
  // Client files -> the Client's own parser and profile gate.
  for (int i = 3; i < 5; ++i) {
    const std::string ccsv = slurp(argv[i]);
    station::Credential c;
    const char *cerr = station::parseCredentialCsv(ccsv.data(), ccsv.size(), c);
    if (cerr) std::printf("client gate (%s): %s\n", argv[i], cerr);
    CHECK(cerr == nullptr);
    const char *perr = cerr ? "skipped" : station::validateProfile(c);
    if (perr) std::printf("client profile gate: %s\n", perr);
    CHECK(perr == nullptr);
    // A Gateway credential is refused by the Client and vice versa.
    station::Credential wrong;
    CHECK(station::parseCredentialCsv(gcsv.data(), gcsv.size(), wrong) != nullptr);
    static gwa::GatewayBundle nope;
    CHECK(gwa::parseGatewayCsv(ccsv.data(), ccsv.size(), nope) != nullptr);
    auto n = std::make_unique<Node>();
    n->store.device.assign(c.device, c.device + station::PROFILE_SIZE);
    n->store.record.assign(c.record, c.record + station::BOUND_SIZE);
    net.nodes.push_back(std::move(n));
  }
  for (auto &n : net.nodes) {
    if (incremental && n.get() == net.nodes.back().get()) break;
    const char *e = net.boot(*n);
    if (e) std::printf("boot: %s\n", e);
    CHECK(e == nullptr);
  }
  if (failures) { std::printf("FAIL: provisioning artifacts were refused\n"); return 1; }
  Node &gateway = *net.nodes[0], &c2 = *net.nodes[1], &c3 = *net.nodes[2];
  // Client 2: power checkpoint + gas hour (durable). Client 3: live power.
  auto encode = [](const app::Record &r) {
    uint8_t out[app::MAX_BYTES]; const size_t n = app::encode(r, out);
    if (!n) std::exit(3);
    return std::vector<uint8_t>(out, out + n);
  };
  app::Record cp; cp.kind = app::POWER_CHECKPOINT; cp.profile = 7; cp.index = 4; cp.key = 20430;
  cp.started = fort::captureTarget(20430, 4); cp.captured = cp.started + 1; cp.energy = 412691.0;
  app::Record gs; gs.kind = app::GAS_HOURLY; gs.profile = app::GAS_PROFILE; gs.index = 10; gs.key = 20430;
  gs.started = fort::flow_meter::hourAt(20430, 10) + 1; gs.captured = gs.started + 1;
  gs.gas.total = 1234.5; gs.gas.temperature = 30; gs.gas.pressure = 101.25f; gs.gas.actual = 9; gs.gas.standard = 8.5f;
  app::Record lv; lv.kind = app::POWER_TELEMETRY; lv.key = 0x80000077u; lv.sequence = 1; lv.captured = 1796145327u; lv.energy = 777.5;
  c2.records = {encode(cp), encode(gs)}; c2.kinds = {station::KIND_DURABLE, station::KIND_DURABLE};
  c3.records = {encode(lv)}; c3.kinds = {station::KIND_TELEMETRY};

  const auto &profile = *regulatory::find(gateway.config.site.profile);
  const auto rules = regulatory::accessRules(profile, true);
  const bool limited = rules.duty.active();
  const uint64_t window = limited ? rules.duty.windowUs : 0;
  const uint64_t charge = limited ? regulatory::airtimeRetentionUs(window) : 0;
  if (incremental) {
    CHECK(bundle.clients == 8);
    auto later = std::move(net.nodes.back());
    net.nodes.pop_back();
    const auto original = gateway.store.record;
    auto inventory = std::make_unique<gwa::PairingAssignments>();
    inventory->start(bundle);
    CHECK(inventory->add("Panel A") == 0);
    while (net.now < charge + 50ull * kAdaptivePeriodUs && !net.done()) net.step();
    CHECK(c2.accepted == 2 && net.outbox.stored() == 2);
    const uint64_t first = c2.firstDelivery;
    const uint32_t session = gateway.link->telemetry().session;
    CHECK(inventory->add("Panel B") == 1);
    char downloaded[gwa::kClientCsvBytes];
    size_t size = 0;
    CHECK(gwa::clientCsv(bundle, 1, entropy, nullptr, downloaded, size) == nullptr);
    CHECK(std::string(downloaded, size) == slurp(argv[4]));
    CHECK(gateway.store.record == original);
    const uint64_t joined = net.now;
    CHECK(net.boot(*later) == nullptr);
    net.nodes.push_back(std::move(later));
    cp.index++;
    cp.started = fort::captureTarget(cp.key, cp.index);
    cp.captured = cp.started + 1;
    c2.records.push_back(encode(cp));
    c2.kinds.push_back(station::KIND_DURABLE);
    while (net.now < joined + charge + 80ull * kAdaptivePeriodUs && !net.done()) net.step();
    CHECK(c2.accepted == 3 && c3.accepted == 1 && net.outbox.stored() == 3);
    CHECK(c2.earlyAdvance == 0 && c3.earlyAdvance == 0 && net.sink.client(1).hasTelemetry);
    CHECK(gateway.link->telemetry().session == session && gateway.boots == 1);
    inventory->unassign(0);
    CHECK(!inventory->assigned(0) && gateway.store.record == original);
    if (limited) {
      for (const auto &n : net.nodes) {
        const auto rule = regulatory::accessRules(profile, n->gateway).duty;
        const auto worst = worstWindowAir(n->airLog, rule.windowUs);
        CHECK(worst <= rule.limitUs);
        std::printf("  ID node %u worst airtime %.3f s / %.0f s per rolling hour\n",
                    n->config.nodeId, worst / 1e6, rule.limitUs / 1e6);
      }
    }
    std::printf("%s: %d/%d incremental link checks (%s, %s); Client 2 first delivery %.3f s from cold boot; "
                "Client 3 first delivery +%.3f s from later cold boot\n",
                failures ? "FAIL" : "PASS", checks - failures, checks, argv[1], schedulerRuleName(kFirmwareSchedulerRule),
                first / 1e6, (c3.firstDelivery > joined ? c3.firstDelivery - joined : 0) / 1e6);
    return failures ? 1 : 0;
  }
  std::printf("  regional profile %s: duty %s, window %.0f s, boot charge clears <= %.0f s\n",
              regionalProfileName(gateway.config.site.profile), limited ? "limited" : "none", window / 1e6, charge / 1e6);
  // Phase 1: from a cold boot of all three until everything is delivered.
  const uint64_t limit1 = charge + 40ull * kAdaptivePeriodUs;
  while (net.now < limit1 && !net.done()) net.step();
  CHECK(net.done());
  std::printf("  first Gateway TX at %.1f s, first Client TX at %.1f s, all records accepted at %.1f s\n",
              gateway.firstTxUs / 1e6, std::min(c2.firstTxUs ? c2.firstTxUs : UINT64_MAX, c3.firstTxUs ? c3.firstTxUs : UINT64_MAX) / 1e6,
              std::max(c2.doneAt, c3.doneAt) / 1e6);
  if (limited) {
    CHECK(gateway.radio.ledger.result() == airtime_ledger::Restore::MISSING);
    // Nobody may transmit before its boot charge has aged out of the window.
    CHECK(gateway.firstTxUs >= window);
    CHECK(c2.firstTxUs == 0 || c2.firstTxUs >= window);
    CHECK(c3.firstTxUs == 0 || c3.firstTxUs >= window);
  } else {
    CHECK(gateway.firstTxUs < 3ull * kAdaptivePeriodUs);
  }
  CHECK(net.outbox.stored() == 2);
  CHECK(c2.accepted == 2 && c3.accepted == 1);
  CHECK(c2.earlyAdvance == 0 && c3.earlyAdvance == 0 && c2.notAdmitted == 0 && c3.notAdmitted == 0);
  CHECK(net.sink.client(0).hasGas && net.sink.client(0).gas.standard == 8.5f && net.sink.client(1).hasTelemetry);
  // Phase 2: Gateway reboot (power cycle). Same credentials, persisted session
  // number, persisted outbox; both Clients keep their session floor.
  const uint32_t sessionBefore = gateway.link->telemetry().session;
  c2.records.push_back(encode([&] { app::Record r = cp; r.index = 5; r.started = fort::captureTarget(20430, 5); r.captured = r.started + 2; r.energy = 412700.0; return r; }()));
  c2.kinds.push_back(station::KIND_DURABLE);
  const uint64_t rebootAt = net.now;
  CHECK(net.boot(gateway) == nullptr);
  const uint64_t limit2 = rebootAt + charge + 40ull * kAdaptivePeriodUs;
  while (net.now < limit2 && !net.done()) net.step();
  CHECK(net.done());
  CHECK(gateway.link->telemetry().session > sessionBefore);
  CHECK(net.outbox.stored() == 3 && c2.earlyAdvance == 0);
  std::printf("  Gateway reboot: session %u -> %u, resumed and delivered at +%.1f s\n", sessionBefore,
              gateway.link->telemetry().session, (c2.doneAt - rebootAt) / 1e6);
  if (limited) {
    const auto restored = airtime_ledger::Restore::RESTORED;
    constexpr uint64_t resumeLimit = 2ull * kAdaptivePeriodUs;
    auto resumed = [&](const Node &n) {
      CHECK(n.radio.ledger.result() == restored);
      CHECK(n.firstTxUs >= n.bootUs && n.firstTxUs - n.bootUs <= resumeLimit);
    };
    resumed(gateway);
    auto addLive = [&](Node &n) {
      ++lv.sequence;
      ++lv.key;
      n.records.push_back(encode(lv));
      n.kinds.push_back(station::KIND_TELEMETRY);
    };
    addLive(c3);
    CHECK(net.boot(c3) == nullptr);
    net.runUntil(c3.bootUs + resumeLimit);
    resumed(c3);
    std::printf("  Client reboot: first TX +%.3f s\n", (c3.firstTxUs - c3.bootUs) / 1e6);

    // Exercise a simultaneous cut in a separate, lightly used network.
    // A chain of restored leases can legitimately fill a rolling window.
    Net cut;
    for (const auto &original : net.nodes) {
      auto node = std::make_unique<Node>();
      node->gateway = original->gateway;
      node->store.device = original->store.device;
      node->store.record = original->store.record;
      cut.nodes.push_back(std::move(node));
    }
    Node &cutGw = *cut.nodes[0], &cutClient = *cut.nodes[1];
    cutClient.records.push_back(encode(cp));
    cutClient.kinds.push_back(station::KIND_DURABLE);
    for (auto &n : cut.nodes) CHECK(cut.boot(*n) == nullptr);
    while (cut.now < charge + 2 * resumeLimit && !cutClient.radio.transmitting()) cut.step();
    CHECK(cutGw.firstTxUs >= window && cutClient.radio.transmitting());
    // Power is lost during the first Client Request, with zero downtime.
    // Keep the transmitted portion on the log while radio/link RAM is replaced.
    for (auto &n : cut.nodes) CHECK(cut.boot(*n) == nullptr);
    cut.runUntil(cutGw.bootUs + resumeLimit);
    resumed(cutGw);
    resumed(cutClient);
    std::printf("  Simultaneous power cut: Gateway first TX +%.3f s, Client +%.3f s\n",
                (cutGw.firstTxUs - cutGw.bootUs) / 1e6, (cutClient.firstTxUs - cutClient.bootUs) / 1e6);

    gateway.flash.bytes[17] ^= 1;
    CHECK(net.boot(gateway) == nullptr);
    CHECK(gateway.radio.ledger.result() == airtime_ledger::Restore::CORRUPT);
    net.runUntil(gateway.bootUs + window);
    CHECK(gateway.firstTxUs == 0);
    net.runUntil(gateway.bootUs + charge + 3 * kAdaptivePeriodUs);
    CHECK(gateway.firstTxUs >= gateway.bootUs + window);
    std::printf("  Corrupt ledger fallback: Gateway first TX +%.3f s\n", (gateway.firstTxUs - gateway.bootUs) / 1e6);
    for (const auto *scenario : {&net, &cut}) {
      for (const auto &n : scenario->nodes) {
        const auto nodeRules = regulatory::accessRules(profile, n->gateway);
        const uint64_t worst = worstWindowAir(n->airLog, nodeRules.duty.windowUs);
        std::printf("  %s node %u worst airtime in any %.0f s window: %.2f s of %.2f s allowed\n",
                    scenario == &net ? "reboot and corruption" : "simultaneous cut",
                    unsigned(n->config.nodeId), nodeRules.duty.windowUs / 1e6, worst / 1e6, nodeRules.duty.limitUs / 1e6);
        CHECK(worst <= nodeRules.duty.limitUs);
      }
    }
  }
  std::printf("%s: %d/%d provisioned-link checks (%s, %s)\n", failures ? "FAIL" : "PASS", checks - failures, checks, argv[1],
              schedulerRuleName(kFirmwareSchedulerRule));
  return failures ? 1 : 0;
}
