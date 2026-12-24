// SPDX-License-Identifier: GPL-3.0-only
#include "core/gateway.h"
#include "core/radio_lifecycle.h"
#include "core/meter_profiles.h"
#include "core/access_settings.h"
#include "code_limiter.h"
#include "../firmware/include/adaptive/enterprise_profile.h"
#include "adaptive/website_endpoint.h"
#include "storage/sequences.h"
#include "storage/archive.h"
#include <map>
#include <vector>
#include <string>
#include <iostream>
#include <cstdlib>
#include <algorithm>
using namespace gw;
unsigned checks = 0;
#define CHECK(x)                                                                                   \
  do {                                                                                             \
    checks++;                                                                                      \
    if (!(x)) {                                                                                    \
      std::cerr << "FAIL line " << __LINE__ << ": " << #x << "\n";                                 \
      std::exit(1);                                                                                \
    }                                                                                              \
  } while (0)
struct Memory : Backend {
  std::map<std::string, std::vector<uint8_t>> data;
  bool partial = false, fail = false, readFail = false;
  size_t size(const char *k) override {
    return data[k].size();
  }
  size_t read(const char *k, uint8_t *p, size_t n) override {
    if (readFail)
      return 0;
    auto &v = data[k];
    size_t z = std::min(n, v.size());
    std::copy_n(v.begin(), z, p);
    return z;
  }
  size_t write(const char *k, const uint8_t *p, size_t n) override {
    if (fail)
      return 0;
    size_t z = partial ? n / 2 : n;
    data[k] = std::vector<uint8_t>(p, p + z);
    return z;
  }
};
struct IO : GatewayIO {
  struct R {
    uint8_t index;
    uint16_t network, node;
    uint64_t session;
    uint32_t token;
  };
  std::vector<R> reservations;
  bool full = false;
  unsigned saved = 0;
  uint8_t record[446]{};
  bool reserve(uint8_t i, uint16_t net, uint16_t node, uint64_t sess, uint32_t token) override {
    if (full)
      return false;
    reservations.push_back({i, net, node, sess, token});
    return true;
  }
  bool archive(uint8_t, uint16_t, uint16_t, uint64_t, uint32_t, const uint8_t *p,
               uint64_t) override {
    if (full)
      return false;
    memcpy(record, p, 446);
    saved++;
    return true;
  }
};
Config config() {
  Config c;
  c.enabled = true;
  c.revision = 1;
  for (unsigned i = 0; i < 3; i++) {
    Node &n = c.nodes[i];
    n.occupied = n.enabled = true;
    n.network = 1;
    n.id = uint16_t(i + 2);
    n.revision = 1;
    strcpy(n.name, "Test node");
    for (unsigned j = 0; j < 32; j++)
      n.key[j] = uint8_t(61 + i * 37 + j);
  }
  return c;
}
Frame frame(const Config &c, unsigned i, uint8_t type, uint32_t seq, uint64_t sess) {
  Frame f;
  f.type = type;
  f.network = c.nodes[i].network;
  f.source = c.nodes[i].id;
  f.destination = c.gateway;
  f.sequence = seq;
  f.session = sess;
  if (type == Hello) {
    f.length = 24;
    f.payload[0] = 3;
    f.payload[1] = 7;
    memcpy(f.payload + 2, "3.4.3", 5);
  } else if (type == Telemetry) {
    f.length = 32;
    f.payload[12] = 9;
    f.payload[13] = 5;
    p32(f.payload + 8, 300);
    double kwh = 123.456;
    uint64_t b;
    memcpy(&b, &kwh, 8);
    p64(f.payload + 24, b);
  }
  return f;
}
std::vector<uint8_t> wire(const Frame &f, const uint8_t *key) {
  uint8_t b[152];
  size_t n = encode(f, key, b);
  CHECK(n > 0);
  return {b, b + n};
}
Reject receive(Gateway &g, const Frame &f, unsigned i, uint64_t now) {
  auto p = wire(f, g.config.nodes[i].key);
  return g.receive(p.data(), p.size(), now, -75, 9);
}
uint64_t establish(Gateway &g, IO &io, unsigned i, uint64_t sess, uint64_t now,
                   uint32_t pollSeq = 1) {
  auto h = frame(g.config, i, Hello, 1, sess);
  CHECK(receive(g, h, i, now) == Reject::None);
  CHECK(!g.nodes[i].current.nonce);
  CHECK(g.nodes[i].candidate.nonce == sess);
  TxJob j;
  now = std::max(now, g.scheduler.nextTx);
  CHECK(g.nextTx(now, j));
  CHECK(j.frame.type == Ack && j.frame.payload[0] == Hello && j.frame.sequence == 1 &&
        j.frame.session == sess && j.frame.destination == g.config.nodes[i].id);
  g.transmitted(j, true, now, 88);
  CHECK(!io.reservations.empty());
  auto r = io.reservations.back();
  g.sequenceReady(i, r.token, true, pollSeq, now);
  now = g.scheduler.nextTx + 500;
  CHECK(g.nextTx(now, j));
  CHECK(j.frame.type == Poll && j.frame.session == sess && j.frame.sequence == pollSeq);
  g.transmitted(j, true, now, 93);
  auto live = frame(g.config, i, Telemetry, 2, sess);
  p32(live.payload, pollSeq);
  CHECK(receive(g, live, i, now + 300) == Reject::None);
  CHECK(g.nodes[i].current.nonce == sess && g.nodes[i].hasLive);
  now = g.scheduler.nextTx + 500;
  CHECK(g.nextTx(now, j));
  g.transmitted(j, true, now, 88);
  return now + 1000;
}
void makeRecord(uint8_t *b, uint32_t day = 20000) {
  memset(b, 0, 446);
  p32(b, 0x31545043);
  p16(b + 4, 3);
  p16(b + 6, 10);
  p32(b + 8, day);
  p32(b + 12, 1);
  p32(b + 16, 1);
  p32(b + 20, 0x06001900);
  for (unsigned i = 0; i < 10; i++)
    b[24 + i * 42] = 2;
  uint8_t *p = b + 24;
  p[0] = 1;
  p[1] = 1;
  p[2] = 'N';
  p32(p + 4, day * 86400 + 360 * 60 - 25200);
  p32(p + 8, u32(p + 4) + 1);
  p32(p + 12, 12345);
  p32(p + 16, 9600);
  p16(p + 20, 2);
  p16(p + 22, 1);
  p16(p + 24, 3);
  double value = double(12345) * .001 * 2 * 3;
  uint64_t bits;
  memcpy(&bits, &value, 8);
  p64(p + 26, bits);
  p32(p + 34, 1);
  p16(p + 40, 17);
  p16(b + 444, crc16(b, 444));
}
Frame fragment(const Config &c, unsigned i, uint32_t seq, uint64_t sess, uint32_t corr,
               const uint8_t *record, unsigned off) {
  Frame f = frame(c, i, Checkpoint, seq, sess);
  size_t z = std::min(size_t(100), size_t(446 - off));
  f.length = uint8_t(12 + z);
  p32(f.payload, corr);
  p32(f.payload + 4, 20000);
  p16(f.payload + 8, uint16_t(off));
  p16(f.payload + 10, 446);
  memcpy(f.payload + 12, record + off, z);
  return f;
}
void codec() {
  Config blank;
  CHECK(!blank.enabled);
  for (const Node &node : blank.nodes)
    CHECK(!node.occupied && !hasKey(node));
  uint8_t hash[32];
  sha256(reinterpret_cast<const uint8_t *>("abc"), 3, hash);
  const uint8_t expected[32] = {0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea, 0x41, 0x41, 0x40,
                                0xde, 0x5d, 0xae, 0x22, 0x23, 0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17,
                                0x7a, 0x9c, 0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad};
  CHECK(equal(hash, expected, 32));
  Config c = config();
  CHECK(validConfig(c));
  Frame f = frame(c, 0, Hello, 7, 0x0807060504030201ULL);
  auto p = wire(f, c.nodes[0].key);
  Frame decoded;
  CHECK(decode(p.data(), p.size(), c.nodes[0].key, decoded) == Reject::None);
  CHECK(decoded.sequence == 7 && decoded.session == f.session);
  for (size_t n = 0; n < p.size(); n++)
    CHECK(inspect(p.data(), n) != Reject::None);
  auto wrong = p;
  wrong.back() ^= 1;
  CHECK(decode(wrong.data(), wrong.size(), c.nodes[0].key, decoded) == Reject::Auth);
  for (size_t i = 0; i < p.size(); i++) {
    auto q = p;
    q[i] ^= 0x80;
    CHECK(decode(q.data(), q.size(), c.nodes[0].key, decoded) != Reject::None);
  }
  p[11] = 1;
  CHECK(inspect(p.data(), p.size()) == Reject::Header);
  f = frame(c, 0, Telemetry, 2, 123);
  f.payload[12] = 8;
  memset(f.payload + 24, 0, 8);
  Live l;
  CHECK(decodeLive(f, l) && std::isnan(l.kwh));
  f.payload[12] = 9;
  for (uint8_t profile : {meter_profile::SchneiderDelivered,
                          meter_profile::SchneiderDeliveredReceived}) {
    f.payload[13] = profile;
    CHECK(validPayload(f));
    CHECK(decodeLive(f, l) && l.profile == profile);
  }
  f.payload[13] = meter_profile::Count;
  CHECK(!validPayload(f));
  f.payload[13] = meter_profile::Adl400Verified;
  p32(f.payload + 8, 15001);
  CHECK(!validPayload(f));
  c.nodes[1].id = 2;
  CHECK(!validConfig(c));
  c = config();
  c.nodes[1].network = 2;
  CHECK(validConfig(c));
  c.nodes[0].id = 1;
  CHECK(!validConfig(c));
}
void storage() {
  Memory mem;
  Banks b(mem, "a", "b", 1);
  uint8_t p[4] = {1, 2, 3, 4}, o[4];
  CHECK(b.load(o, 4) == Load::Empty);
  CHECK(b.save(p, 4));
  p[0] = 2;
  mem.partial = true;
  CHECK(!b.save(p, 4));
  Banks recovery(mem, "a", "b", 1);
  CHECK(recovery.load(o, 4) == Load::Ok && o[0] == 1);
  Banks strict(mem, "a", "b", 1);
  CHECK(strict.load(o, 4, true) == Load::Corrupt);
  mem.partial = false;
  CHECK(recovery.save(p, 4));
  Banks again(mem, "a", "b", 1);
  CHECK(again.load(o, 4) == Load::Ok && o[0] == 2);
  Memory m;
  Banks sb(m, "sa", "sb", 2);
  Sequences seq(sb);
  CHECK(seq.load(true));
  uint32_t s;
  CHECK(seq.take(1, 2, 44, s) && s == 1);
  CHECK(seq.take(1, 2, 44, s) && s == 2);
  Banks rb(m, "sa", "sb", 2);
  Sequences reboot(rb);
  CHECK(reboot.load(false));
  CHECK(reboot.take(1, 2, 44, s) && s == 65);
  m.partial = true;
  for (unsigned i = 0; i < 63; i++)
    CHECK(reboot.take(1, 2, 44, s));
  CHECK(!reboot.take(1, 2, 44, s));
  Banks cb(m, "sa", "sb", 2);
  Sequences corrupt(cb);
  CHECK(!corrupt.load(false));
  Memory lost;
  Banks lb(lost, "sa", "sb", 2);
  Sequences ls(lb);
  CHECK(!ls.load(false));
  Memory full;
  Banks fb(full, "sa", "sb", 2);
  Sequences fs(fb);
  CHECK(fs.load(true));
  for (unsigned i = 0; i < 64; i++)
    CHECK(fs.take(1, 2, 100 + i, s));
  CHECK(!fs.take(1, 2, 999, s));
  Config c = config(), d;
  uint8_t cfg[ConfigBytes];
  encodeConfig(c, cfg);
  CHECK(decodeConfig(cfg, sizeof(cfg), d));
  CHECK(d.nodes[2].id == 4 && equal(d.nodes[2].key, c.nodes[2].key, 32));
  cfg[32 + 44] = 0xff; // UTF-8 not interpreted by codec; termination stays bounded.
  CHECK(decodeConfig(cfg, sizeof(cfg), d));
  Memory inventoryFlash;
  Banks inventoryBanks(inventoryFlash, "cfg_a", "cfg_b", 1);
  encodeConfig(c, cfg);
  CHECK(inventoryBanks.save(cfg, sizeof(cfg)));
  c.nodes[3] = c.nodes[0];
  c.nodes[3].id = 5;
  strcpy(c.nodes[3].name, "Panel D");
  strcpy(c.nodes[3].location, "Workshop");
  strcpy(c.nodes[3].notes, "Commissioned through local AP");
  c.nodes[3].key[0] ^= 0x55;
  c.revision++;
  encodeConfig(c, cfg);
  CHECK(inventoryBanks.save(cfg, sizeof(cfg)));
  Banks inventoryReboot(inventoryFlash, "cfg_a", "cfg_b", 1);
  CHECK(inventoryReboot.load(cfg, sizeof(cfg)) == Load::Ok);
  CHECK(decodeConfig(cfg, sizeof(cfg), d));
  CHECK(d.nodes[3].id == 5 && d.nodes[3].enabled && !strcmp(d.nodes[3].name, "Panel D"));
  CHECK(!strcmp(d.nodes[3].location, "Workshop") && equal(d.nodes[3].key, c.nodes[3].key, 32));
  inventoryFlash.partial = true;
  c.nodes[3].id = 6;
  encodeConfig(c, cfg);
  CHECK(!inventoryReboot.save(cfg, sizeof(cfg)));
  Banks inventoryRecovery(inventoryFlash, "cfg_a", "cfg_b", 1);
  CHECK(inventoryRecovery.load(cfg, sizeof(cfg)) == Load::Ok);
  CHECK(decodeConfig(cfg, sizeof(cfg), d) && d.nodes[3].id == 5);
}
void reassembly() {
  uint8_t b[446];
  makeRecord(b);
  Record r;
  CHECK(decodeRecord(b, 446, r));
  CHECK(r.points[0].meterId == 17 && r.points[0].profile == 0 && r.points[1].status == 2);
  auto c = config();
  Assembly a;
  a.start(1, 2, 100, 9, 20000);
  for (unsigned off : {200u, 0u, 400u, 100u}) {
    Frame f = fragment(c, 0, off + 1, 100, 9, b, off);
    CHECK(a.add(1, 2, 100, f.payload, f.length) == FragmentResult::Partial);
  }
  Frame f = fragment(c, 0, 4, 100, 9, b, 300);
  CHECK(a.add(1, 2, 100, f.payload, f.length) == FragmentResult::Complete);
  CHECK(a.add(1, 2, 100, f.payload, f.length) == FragmentResult::Duplicate);
  f.payload[12] ^= 1;
  CHECK(a.add(1, 2, 100, f.payload, f.length) == FragmentResult::Rejected);
  CHECK(a.add(1, 3, 100, f.payload, f.length) == FragmentResult::Rejected);
  CHECK(a.add(1, 2, 101, f.payload, f.length) == FragmentResult::Rejected);
  Assembly missing;
  missing.start(1, 2, 100, 9, 0);
  f = fragment(c, 0, 1, 100, 9, b, 0);
  CHECK(missing.add(1, 2, 100, f.payload, f.length) == FragmentResult::Partial);
  f = fragment(c, 0, 2, 100, 9, b, 50);
  CHECK(missing.add(1, 2, 100, f.payload, f.length) == FragmentResult::Rejected);
  CHECK(!missing.complete);
  b[100] ^= 1;
  CHECK(!decodeRecord(b, 446, r));
  p16(b + 444, crc16(b, 444));
  CHECK(!decodeRecord(b, 446, r)); // corruption hits non-recorded reserved data.
  Memory m;
  Archives archives(m);
  CHECK(archives.load());
  makeRecord(b);
  CHECK(archives.save(1, 2, 100, 9, b, 123, 999));
  CHECK(archives.save(1, 2, 100, 9, b, 124, 1000));
  CHECK(archives.count == 1);
  CHECK(archives.save(1, 3, 200, 10, b, 124, 1000));
  CHECK(archives.count == 2);
  uint8_t raw[ArchiveBytes];
  CHECK(archives.read(0, raw) && u16(raw + 2) == 2);
  Archives reboot(m);
  CHECK(reboot.load() && reboot.count == 2);
  m.partial = true;
  p32(b + 12, 2);
  p16(b + 444, crc16(b, 444));
  CHECK(!archives.save(1, 2, 100, 11, b, 123, 999));
  Archives interrupted(m);
  CHECK(!interrupted.load());
  CHECK(interrupted.count == 2);
}
void schneiderArchive() {
  uint8_t record[446];
  Record decoded;
  for (uint8_t id : {meter_profile::SchneiderDelivered,
                     meter_profile::SchneiderDeliveredReceived}) {
    makeRecord(record);
    uint8_t *p = record + 24;
    p[38] = id;
    p16(p + 20, 1);
    p16(p + 22, 1);
    p16(p + 24, 1);
    float counter = id == meter_profile::SchneiderDelivered ? 210.5f : 412.125f;
    uint32_t raw;
    memcpy(&raw, &counter, sizeof(raw));
    p32(p + 12, raw);
    const double kwh = double(counter);
    uint64_t bits;
    memcpy(&bits, &kwh, sizeof(bits));
    p64(p + 26, bits);
    p16(record + 444, crc16(record, 444));
    CHECK(decodeRecord(record, sizeof(record), decoded));
    CHECK(decoded.points[0].profile == id && decoded.points[0].energy == kwh);
    // Schneider data is already primary kWh; PT/CT must remain unity.
    p16(p + 24, 2);
    p16(record + 444, crc16(record, 444));
    CHECK(!decodeRecord(record, sizeof(record), decoded));
    p16(p + 24, 1);
    p32(p + 12, 0xbf800000u);  // negative IEEE754 float32
    p16(record + 444, crc16(record, 444));
    CHECK(!decodeRecord(record, sizeof(record), decoded));
    p32(p + 12, 0x7fc00000u);  // NaN IEEE754
    p16(record + 444, crc16(record, 444));
    CHECK(!decodeRecord(record, sizeof(record), decoded));
    p[38] = meter_profile::Count;
    p16(record + 444, crc16(record, 444));
    CHECK(!decodeRecord(record, sizeof(record), decoded));
  }
}
void sessions() {
  IO io;
  Gateway g(io);
  g.configure(config());
  uint64_t now = 1000;
  for (unsigned i = 0; i < 3; i++)
    now = establish(g, io, i, 100 + i, now);
  CHECK(g.nodes[0].live.kwh == 123.456 && g.nodes[2].current.nonce == 102);
  auto f = frame(g.config, 0, Telemetry, 3, 100);
  CHECK(receive(g, f, 0, now) == Reject::None);
  CHECK(receive(g, f, 0, now + 1) == Reject::None);
  CHECK(g.counters.duplicates == 1);
  CHECK(g.scheduler.coalesced >= 1);
  CHECK(g.nodes[0].lastPacketReceived == now + 1);
  CHECK(g.nodes[0].received == now); // Duplicate RX proves observation, not fresh measurement.
  CHECK(g.nodes[0].lastType == Telemetry && g.nodes[0].lastSequence == 3);
  CHECK(g.nodes[0].duplicates == 1 && g.nodes[1].duplicates == 0);
  double saved = g.nodes[0].live.kwh;
  f.payload[24] ^= 1;
  CHECK(receive(g, f, 0, now + 2) == Reject::Replay);
  CHECK(g.nodes[0].live.kwh == saved);
  auto wrong = frame(g.config, 1, Telemetry, 3, 100);
  CHECK(receive(g, wrong, 1, now) == Reject::Session);
  wrong.source = 88;
  CHECK(receive(g, wrong, 1, now) == Reject::Unknown);
  auto p = wire(frame(g.config, 1, Telemetry, 3, 101), g.config.nodes[0].key);
  uint64_t heard = g.nodes[1].lastPacketReceived;
  CHECK(g.receive(p.data(), p.size(), now) == Reject::Auth);
  CHECK(g.nodes[1].lastPacketReceived == heard);
  g.config.nodes[2].enabled = false;
  CHECK(receive(g, frame(g.config, 2, Telemetry, 3, 102), 2, now) == Reject::Disabled);
  g.config.nodes[2].enabled = true;
  auto ackf = frame(g.config, 0, Ack, 3, 100);
  ackf.length = 1;
  ackf.payload[0] = Hello;
  CHECK(receive(g, ackf, 0, now) == Reject::Correlation);
  CHECK(receive(g, ackf, 0, now + 100000) == Reject::Correlation);
  auto replayHello = frame(g.config, 0, Hello, 1, 100);
  size_t count = io.reservations.size();
  CHECK(receive(g, replayHello, 0, now) == Reject::None);
  CHECK(g.nodes[0].current.nonce == 100 && io.reservations.size() == count);
  auto old = frame(g.config, 0, Hello, 1, 555);
  CHECK(receive(g, old, 0, now) == Reject::Session);
  now += 120001;
  CHECK(receive(g, old, 0, now) == Reject::None);
  CHECK(g.nodes[0].current.nonce == 100 && g.nodes[0].candidate.nonce == 555);
  auto uncorrelated = frame(g.config, 0, Telemetry, 2, 555);
  CHECK(receive(g, uncorrelated, 0, now) == Reject::Correlation);
  CHECK(g.nodes[0].current.nonce == 100 && g.nodes[0].live.kwh == saved);
  auto poll = frame(g.config, 1, Poll, 9, 101);
  poll.length = 5;
  CHECK(receive(g, poll, 1, now) ==
        Reject::Payload); // replay/foreign-direction POLL never changes state.
  IO archiveIO;
  Gateway a(archiveIO);
  a.configure(config());
  now = establish(a, archiveIO, 0, 200, 1000);
  now = establish(a, archiveIO, 1, 201, now);
  CHECK(a.poll(0, 1, 20000, now));
  CHECK(!a.poll(1, 1, 20000, now));
  auto r = archiveIO.reservations.back();
  a.sequenceReady(0, r.token, true, 2, now);
  TxJob j;
  now = std::max(now, a.scheduler.nextTx) + 500;
  CHECK(a.nextTx(now, j) && j.frame.type == Poll);
  a.transmitted(j, true, now, 93);
  uint8_t b[446];
  makeRecord(b);
  for (unsigned off : {200u, 0u, 400u, 100u, 300u}) {
    auto frag = fragment(a.config, 0, 3 + off / 100, 200, 2, b, off);
    if (off == 300) {
      TxJob fill;
      fill.node = 0;
      fill.frame = acknowledge(frame(a.config, 0, Hello, 800, 200));
      fill.expires = now + 60000;
      while (a.scheduler.depth < TxCapacity) {
        fill.frame.sequence++;
        CHECK(a.scheduler.enqueue(fill));
      }
      CHECK(receive(a, frag, 0, now + 99) == Reject::Queue);
      CHECK(a.assembly.count == RecordSize - 100 && archiveIO.saved == 0);
      a.scheduler.clear();
    }
    CHECK(receive(a, frag, 0, now + 100) == Reject::None);
    auto tele = frame(a.config, 1, Telemetry, 3 + off / 100, 201);
    CHECK(receive(a, tele, 1, now + 101) == Reject::None);
    auto ownLive = frame(a.config, 0, Telemetry, 10 + off / 100, 200);
    CHECK(receive(a, ownLive, 0, now + 102) == Reject::None);
  }
  CHECK(archiveIO.saved == 1 && a.counters.validated == 1);
  CHECK(a.nodes[0].pending.state == RequestState::Validated);
  a.durable(1, 200, 2, true);
  CHECK(a.nodes[0].pending.state == RequestState::Validated);
  a.durable(0, 200, 2, true);
  CHECK(a.nodes[0].pending.state == RequestState::Durable);
  IO timeoutIO;
  Gateway timeout(timeoutIO);
  timeout.configure(config());
  now = establish(timeout, timeoutIO, 0, 300, 1000);
  CHECK(timeout.poll(0, 1, 0, now));
  r = timeoutIO.reservations.back();
  timeout.sequenceReady(0, r.token, true, 2, now);
  now = std::max(now, timeout.scheduler.nextTx) + 500;
  CHECK(timeout.nextTx(now, j));
  timeout.transmitted(j, true, now, 93);
  timeout.tick(timeout.nodes[0].pending.deadline + 1);
  CHECK(timeout.nodes[0].pending.state == RequestState::Unavailable && timeoutIO.saved == 0);
}
void retainedLastValidReading() {
  IO io;
  Gateway g(io);
  g.configure(config());
  g.nodes[0].current.nonce = 2026;
  Frame first = frame(g.config, 0, Telemetry, 1, 2026);
  CHECK(receive(g, first, 0, 1000) == Reject::None);
  CHECK(g.nodes[0].hasLastValid);
  CHECK(g.nodes[0].lastValid.kwh == 123.456);
  CHECK(g.nodes[0].lastValidReceived == 1000);
  Frame invalid = frame(g.config, 0, Telemetry, 2, 2026);
  invalid.payload[12] = 8;
  memset(invalid.payload + 24, 0, 8);
  CHECK(receive(g, invalid, 0, 1500) == Reject::None);
  CHECK(g.nodes[0].hasLive && !(g.nodes[0].live.flags & 1));
  CHECK(g.nodes[0].hasLastValid && g.nodes[0].lastValid.kwh == 123.456);
  CHECK(g.nodes[0].lastValidReceived == 1000);
}
void fourNodePtmp() {
  Config c = config();
  Node &fourth = c.nodes[3];
  fourth.occupied = fourth.enabled = true;
  fourth.network = 1;
  fourth.id = 5; // gateway ID 1; installed node IDs 2,3,4,5
  fourth.revision = 1;
  strcpy(fourth.name, "Fourth meter node");
  for (unsigned k = 0; k < 32; k++)
    fourth.key[k] = uint8_t(k + 173);
  CHECK(validConfig(c));

  IO io;
  Gateway g(io);
  g.configure(c);
  uint64_t now = 3000;
  for (unsigned i = 0; i < 4; ++i) {
    now = establish(g, io, i, 9000 + i, now, 100 + i);
    CHECK(g.nodes[i].current.nonce == 9000 + i);
    CHECK(g.nodes[i].hasLastValid);
    CHECK(g.nodes[i].lastValid.kwh == 123.456);
  }
  // Four autonomous uplinks must remain separately attributed and all ACKs
  // must go through the same priority queue / shared airtime gate.
  for (unsigned i = 0; i < 4; ++i) {
    Frame live = frame(c, i, Telemetry, 3, 9000 + i);
    CHECK(receive(g, live, i, now) == Reject::None);
    CHECK(g.nodes[i].lastSequence == 3);
    CHECK(g.nodes[i].lastType == Telemetry);
  }
  CHECK(g.scheduler.depth == 4);
  now = std::max(now, g.scheduler.nextTx);
  for (unsigned i = 0; i < 4; ++i) {
    TxJob j;
    CHECK(g.nextTx(now, j));
    CHECK(j.frame.type == Ack);
    CHECK(j.frame.destination >= 2 && j.frame.destination <= 5);
    g.transmitted(j, true, now, 88);
    now = g.scheduler.nextTx;
  }
  CHECK(g.scheduler.depth == 0);
  // Application POLLs to two nodes can be queued independently. The single
  // radio owner still sends at most one on-air frame at any instant.
  CHECK(g.poll(0, 0, 0, now));
  CHECK(g.poll(3, 0, 0, now));
  CHECK(io.reservations.size() >= 2);
  auto first = io.reservations[io.reservations.size() - 2];
  auto last = io.reservations.back();
  CHECK(first.index == 0 && last.index == 3);
  g.sequenceReady(0, first.token, true, 201, now);
  g.sequenceReady(3, last.token, true, 202, now);
  CHECK(g.scheduler.depth == 2);
}
void channelAccess() {
  CHECK(!requiresChannelCheck(Ack));
  CHECK(requiresChannelCheck(Poll));
  CHECK(!requiresChannelCheck(Telemetry));
  CHECK(channelBackoffMs(0, 0) == 300);
  CHECK(channelBackoffMs(0, 4) == 300);
  CHECK(channelBackoffMs(12000, 9) == 300);
  CHECK(channelBackoffMs(11999, 9) == 12299);
  CHECK(channelBackoffMs(0xffffffff, 100) <= CadBaseDelayMs + CadMaxWindowMs);

  IO io;
  Gateway g(io);
  g.configure(config());
  g.nodes[0].current.nonce = 2026;
  CHECK(g.poll(0, 0, 0, 1000));
  CHECK(io.reservations.size() == 1);
  auto r = io.reservations.back();
  g.sequenceReady(0, r.token, true, 19, 1100);
  TxJob j;
  CHECK(!g.nextTx(1599, j));
  CHECK(g.nextTx(1600, j) && j.frame.type == Poll);
  CHECK(j.frame.sequence == 19 && j.frame.session == 2026);
  uint32_t delay = channelBackoffMs(42, 1);
  CHECK(g.deferChannelBusy(j, 1600, 42));
  CHECK(g.cadBusy == 0 && g.cadDeferred == 1);
  CHECK(!g.nextTx(1600 + delay - 1, j));
  CHECK(g.nextTx(1600 + delay, j));
  CHECK(j.frame.sequence == 19 && j.cadDeferrals == 1);
  CHECK(g.deferChannelBusy(j, 1600 + delay, 31));
  CHECK(g.cadBusy == 0 && g.cadDeferred == 2);
  uint64_t again = 1600 + delay + channelBackoffMs(31, 2);
  CHECK(g.nextTx(again, j));
  CHECK(j.frame.sequence == 19 && j.cadDeferrals == 2);
  // A completed queued POLL is not allowed to transmit after its request
  // has been retired. This remains true even if the radio is available.
  CHECK(g.deferChannelBusy(j, again, 78));
  g.nodes[0].pending.state = RequestState::Unavailable;
  CHECK(!g.nextTx(again + channelBackoffMs(78, 3), j));
}
void pairingAckDelayedBeyondCandidateTTL() {
  IO io;
  Gateway g(io);
  Config c = config();
  c.phy.sf = 12;
  g.configure(c);
  const uint64_t session = 0x123456789abcdef0ULL;
  const uint32_t ackAir = (airtimeUs(c.phy, 41) + 999) / 1000;
  g.scheduler.charge(1000, ackAir);
  CHECK(g.scheduler.nextTx > 120000);
  CHECK(receive(g, frame(c, 0, Hello, 1, session), 0, 2000) == Reject::None);
  CHECK(g.nodes[0].candidate.nonce == session);
  // An ACK still queued must preserve the candidate, even past the old TTL.
  g.tick(2000 + 120001);
  CHECK(g.nodes[0].candidate.nonce == session);
  TxJob ack;
  const uint64_t sendAt = g.scheduler.nextTx;
  CHECK(g.nextTx(sendAt, ack) && ack.frame.type == Ack &&
        ack.frame.payload[0] == Hello);
  CHECK(g.nodes[0].lastChallenge == sendAt);
  g.tick(sendAt + 1); // ACK is now in flight, not in scheduler queue.
  CHECK(g.nodes[0].candidate.nonce == session);
  g.transmitted(ack, true, sendAt + ackAir, ackAir);
  CHECK(io.reservations.size() == 1 && io.reservations[0].session == session);
  auto reserved = io.reservations.back();
  g.sequenceReady(0, reserved.token, true, 91, sendAt + ackAir + 1);
  CHECK(g.nodes[0].pending.state == RequestState::Queued);
  const uint64_t pollAt = g.scheduler.nextTx;
  TxJob poll;
  CHECK(g.nextTx(pollAt, poll) && poll.frame.type == Poll &&
        poll.frame.session == session && poll.frame.sequence == 91);
  g.transmitted(poll, true, pollAt + 1, ackAir);
  Frame telemetry = frame(c, 0, Telemetry, 2, session);
  p32(telemetry.payload, 91);
  CHECK(receive(g, telemetry, 0, pollAt + ackAir + 10) == Reject::None);
  CHECK(g.nodes[0].current.nonce == session);
}
void archiveCadFailureReleasesOwner() {
  for (bool expiredRetry : {true, false}) {
    IO io;
    Gateway g(io);
    g.configure(config());
    g.nodes[0].current.nonce = 1111;
    g.nodes[1].current.nonce = 2222;
    CHECK(g.poll(0, 1, 20000, 1000));
    auto reservation = io.reservations.back();
    g.sequenceReady(0, reservation.token, true, 67, 1000);
    TxJob poll;
    CHECK(g.nextTx(1500, poll) && poll.frame.type == Poll);
    if (!expiredRetry) {
      // Reserve ACK slots so POLL requeue hits the reserved capacity limit.
      for (unsigned i = 0; i < TxCapacity - TxAckReserve; ++i) {
        TxJob ack;
        ack.node = 1;
        ack.frame = acknowledge(frame(g.config, 1, Telemetry, 100 + i, 2222));
        ack.ready = 1000;
        ack.expires = 200000;
        CHECK(g.scheduler.enqueue(ack));
      }
    }
    const uint64_t at = expiredRetry ? poll.expires - 1 : 2000;
    CHECK(!g.deferChannelBusy(poll, at, 0));
    CHECK(g.nodes[0].pending.state ==
          (expiredRetry ? RequestState::Unavailable : RequestState::Error));
    // Old implementation retained archiveOwner=0 and blocked all other nodes.
    CHECK(g.poll(1, 1, 20000, at + 1));
  }
}
void validatedArchiveCompletionTimeout() {
  IO io;
  Gateway g(io);
  g.configure(config());
  uint64_t now = establish(g, io, 0, 700, 1000);
  CHECK(g.poll(0, 1, 20000, now));
  const auto reservation = io.reservations.back();
  g.sequenceReady(0, reservation.token, true, 78, now);
  TxJob poll;
  now = std::max(now, g.scheduler.nextTx) + 500;
  CHECK(g.nextTx(now, poll) && poll.frame.type == Poll);
  g.transmitted(poll, true, now, 90);
  uint8_t record[446];
  makeRecord(record);
  for (unsigned off : {0u, 100u, 200u, 300u, 400u})
    CHECK(receive(g, fragment(g.config, 0, 3 + off / 100, 700, 78, record, off),
                  0, now + 100 + off / 100) == Reject::None);
  CHECK(g.nodes[0].pending.state == RequestState::Validated);
  const uint64_t deadline = g.nodes[0].pending.deadline;
  CHECK(deadline > now);
  g.tick(deadline);
  CHECK(g.nodes[0].pending.state == RequestState::Validated);
  g.tick(deadline + 1);
  CHECK(g.nodes[0].pending.state == RequestState::Unavailable);
  // A lost storage-completion notification must not soft-lock later requests.
  CHECK(g.poll(0, 1, 20000, deadline + 2));
  // A stale completion for the previous request must not finish the newer one.
  g.durable(0, 700, 78, true);
  CHECK(g.nodes[0].pending.state == RequestState::Reserving);
}
void challengeReservationBackoff() {
  IO io;
  io.full = true;
  Gateway g(io);
  g.configure(config());
  const uint64_t session = 2026001;
  CHECK(receive(g, frame(g.config, 0, Hello, 1, session), 0, 1000) ==
        Reject::None);
  TxJob ack;
  CHECK(g.nextTx(1000, ack));
  g.transmitted(ack, true, 1000, 88);
  CHECK(io.reservations.empty());
  CHECK(g.nodes[0].pending.state == RequestState::Error);
  const uint32_t failed = g.counters.queueDrops;
  for (uint64_t t = 1001; t < 10000; t += 5)
    g.tick(t);
  CHECK(g.counters.queueDrops == failed);
  io.full = false;
  g.tick(11000);
  CHECK(io.reservations.size() == 1);
  CHECK(g.nodes[0].pending.state == RequestState::Reserving);
}
void slowPhyAckRetention() {
  IO io;
  Gateway g(io);
  Config slow = config();
  slow.phy.sf = 12;
  g.configure(slow);
  const uint64_t session = 0x8877665544332211ULL;
  g.nodes[0].current.nonce = session;
  const uint32_t ackAirMs = (airtimeUs(slow.phy, 41) + 999) / 1000;
  g.scheduler.charge(1000, ackAirMs);
  CHECK(g.scheduler.nextTx > 1000 + 60000);
  CHECK(receive(g, frame(slow, 0, Telemetry, 1, session), 0, 2000) == Reject::None);
  CHECK(g.scheduler.depth == 1);
  TxJob lateAck;
  CHECK(!g.nextTx(2000 + 60001, lateAck));
  CHECK(g.scheduler.depth == 1);
  CHECK(g.nextTx(g.scheduler.nextTx, lateAck) &&
        lateAck.frame.type == Ack && lateAck.frame.sequence == 1);
}
void expiredQueuedPollNotRevived() {
  IO io;
  Gateway g(io);
  g.configure(config());
  const uint64_t session = 333;
  g.nodes[0].current.nonce = session;
  CHECK(g.poll(0, 0, 0, 1000));
  auto reservation = io.reservations.back();
  g.sequenceReady(0, reservation.token, true, 77, 1000);
  const uint64_t expiredAt = g.nodes[0].pending.deadline;
  CHECK(expiredAt > 1000);
  // This new valid telemetry creates an ACK, but must not resurrect a
  // previously expired POLL queue entry or its matching request state.
  CHECK(receive(g, frame(g.config, 0, Telemetry, 2, session), 0,
                expiredAt + 1) == Reject::None);
  CHECK(g.nodes[0].pending.deadline == expiredAt);
  g.tick(expiredAt + 1);
  CHECK(g.nodes[0].pending.state == RequestState::Unavailable);
  TxJob next;
  CHECK(g.nextTx(expiredAt + 1, next) && next.frame.type == Ack);
}
void expiredAckNeverRevives() {
  Scheduler scheduler;
  auto c = config();
  TxJob old;
  old.node = 0;
  old.frame = acknowledge(frame(c, 0, Telemetry, 7, 333));
  old.ready = 1000;
  old.expires = 2000;
  CHECK(scheduler.enqueue(old));
  // Bursty traffic must not extend an already-expired authenticated ACK.
  scheduler.protectDutyQueue(2001, c.phy);
  TxJob out;
  CHECK(!scheduler.pop(2001, out));
  CHECK(scheduler.expired == 1);
  // Same frame received as a retry after the old queued copy expired:
  // insert a fresh ACK instead of coalescing with the dead copy.
  Scheduler replacement;
  CHECK(replacement.enqueue(old));
  TxJob fresh = old;
  fresh.ready = 2001;
  fresh.expires = 60000;
  CHECK(replacement.enqueue(fresh));
  CHECK(replacement.pop(2001, out) && out.frame.type == Ack &&
        out.frame.sequence == 7);
}
void slowPhyFourNodeBacklog() {
  Config c = config();
  c.phy.sf = 12;
  Node fourth = c.nodes[0];
  fourth.id = 5;
  fourth.key[0] ^= 0xa5;
  c.nodes[3] = fourth;
  CHECK(validConfig(c));
  IO io;
  Gateway g(io);
  g.configure(c);
  const uint64_t session = 0x9988776655443322ULL;
  for (unsigned i = 0; i < 4; ++i)
    g.nodes[i].current.nonce = session + i;
  const uint32_t air = (airtimeUs(c.phy, 41) + 999) / 1000;
  g.scheduler.charge(1000, air);
  CHECK(g.poll(0, 0, 0, 2000));
  auto reservation = io.reservations.back();
  g.sequenceReady(0, reservation.token, true, 64, 2000);
  for (unsigned i = 0; i < 4; ++i)
    CHECK(receive(g, frame(c, i, Telemetry, 5, session + i), i, 2100 + i) ==
          Reject::None);
  CHECK(g.scheduler.depth == 5);
  uint64_t now = g.scheduler.nextTx;
  for (unsigned i = 0; i < 4; ++i) {
    g.tick(now);
    CHECK(g.nodes[0].pending.state == RequestState::Queued);
    TxJob a;
    CHECK(g.nextTx(now, a) && a.frame.type == Ack);
    g.transmitted(a, true, now, air);
    now = g.scheduler.nextTx;
  }
  CHECK(g.scheduler.depth == 1);
  TxJob poll;
  CHECK(g.nextTx(now, poll) && poll.frame.type == Poll &&
        poll.frame.sequence == 64);
  CHECK(g.nodes[0].pending.state == RequestState::Queued);
}
void slowPhySessionChallenge() {
  IO io;
  Gateway g(io);
  Config slow = config();
  slow.phy.sf = 12;
  CHECK(validConfig(slow));
  g.configure(slow);
  const uint64_t session = 0x1122334455667788ULL;
  CHECK(receive(g, frame(slow, 0, Hello, 1, session), 0, 1000) == Reject::None);
  TxJob ack;
  CHECK(g.nextTx(1000, ack) && ack.frame.type == Ack);
  const uint32_t ackAirMs = (airtimeUs(slow.phy, 41) + 999) / 1000;
  CHECK(ackAirMs > 1200);
  g.transmitted(ack, true, 1000, ackAirMs);
  CHECK(io.reservations.size() == 1);
  auto reservation = io.reservations.back();
  g.sequenceReady(0, reservation.token, true, 37, 1001);
  CHECK(g.nodes[0].pending.state == RequestState::Queued);
  CHECK(g.scheduler.nextTx > 1000 + 120000);
  CHECK(g.nodes[0].pending.deadline > g.scheduler.nextTx);
  g.tick(1000 + 120001);
  CHECK(g.nodes[0].pending.state == RequestState::Queued);
  TxJob poll;
  CHECK(!g.nextTx(g.scheduler.nextTx - 1, poll));
  const uint64_t sendAt = g.scheduler.nextTx;
  CHECK(g.nextTx(sendAt, poll) && poll.frame.type == Poll &&
        poll.frame.sequence == 37 && poll.frame.session == session);
  const uint32_t pollAirMs = (airtimeUs(slow.phy, 45) + 999) / 1000;
  g.transmitted(poll, true, sendAt, pollAirMs);
  CHECK(g.nodes[0].pending.state == RequestState::Waiting);
  Frame response = frame(slow, 0, Telemetry, 2, session);
  p32(response.payload, poll.frame.sequence);
  CHECK(receive(g, response, 0, sendAt + 1000) == Reject::None);
  CHECK(g.nodes[0].current.nonce == session);
}
void automaticRefresh() {
  RefreshPolicy policy;
  CHECK(!policy.due(0, 1000 + RefreshIntervalMs, 1000, true));
  CHECK(!policy.due(0, 1000 + RefreshIntervalMs + RefreshGraceMs - 1, 1000, true));
  CHECK(policy.due(0, 1000 + RefreshIntervalMs + RefreshGraceMs, 1000, true));
  CHECK(policy.due(1, 1000 + RefreshRetryMs, 1000, false));
  policy.attempted(0, 1000 + RefreshIntervalMs + RefreshGraceMs);
  CHECK(!policy.available(1000 + RefreshIntervalMs + RefreshGraceMs + RefreshSpacingMs - 1));
  CHECK(policy.available(1000 + RefreshIntervalMs + RefreshGraceMs + RefreshSpacingMs));
  CHECK(policy.at(0) == 1);
  policy.reset();
  CHECK(policy.at(0) == 0);

  IO io;
  Gateway g(io);
  g.configure(config());
  for (unsigned i = 0; i < 3; ++i) {
    g.nodes[i].current.nonce = uint64_t(1200 + i);
    g.nodes[i].hasLive = true;
    g.nodes[i].live.flags = 1;
    g.nodes[i].received = 1000;
  }
  uint64_t due = 1000 + RefreshIntervalMs + RefreshGraceMs;
  g.tick(due - 1);
  CHECK(io.reservations.empty());
  g.tick(due);
  CHECK(io.reservations.size() == 1);
  CHECK(io.reservations[0].index == 0);
  CHECK(g.automaticPolls == 1 && g.automaticPollErrors == 0);
  CHECK(g.nodes[0].pending.state == RequestState::Reserving);
  // The flash-reservation deadline is 30 s; test inside that active window.
  g.tick(due + 29999);
  CHECK(io.reservations.size() == 1);
  g.nodes[0].pending.state = RequestState::Idle;
  // Fresh unsolicited telemetry postpones an automatic request to that node.
  g.nodes[1].received = due;
  g.tick(due + RefreshSpacingMs);
  CHECK(io.reservations.size() == 2);
  CHECK(io.reservations[1].index == 2);
  CHECK(g.automaticPolls == 2);
  // Configuration changes reset only the volatile refresh policy.
  g.configure(config());
  CHECK(g.automaticPolls == 0 && g.automaticPollErrors == 0);
}
void ackQueueReserve() {
  Scheduler s;
  auto c = config();
  TxJob j;
  j.node = 0;
  j.frame = frame(c, 0, Poll, 1, 1200);
  j.frame.length = 5;
  j.ready = 0;
  j.expires = 200000;
  // Even if user traffic surges, background/manual POLLs may not consume
  // the slots reserved for acknowledgements.
  for (size_t i = 0; i < TxCapacity - TxAckReserve; ++i) {
    j.frame.sequence = uint32_t(i + 1);
    CHECK(s.enqueue(j));
  }
  CHECK(s.depth == TxCapacity - TxAckReserve);
  CHECK(!s.enqueue(j));
  CHECK(s.drops == 1);
  for (size_t i = 0; i < TxAckReserve; ++i) {
    j.frame = acknowledge(frame(c, 0, Telemetry, uint32_t(i + 100), 1200));
    CHECK(s.enqueue(j));
  }
  CHECK(s.depth == TxCapacity);
  j.frame = acknowledge(frame(c, 0, Telemetry, 250, 1200));
  CHECK(!s.enqueue(j));
  CHECK(s.drops == 2);
  TxJob first;
  CHECK(s.pop(0, first) && first.frame.type == Ack);
  CHECK(s.depth == TxCapacity - 1);
}
void scheduler() {
  Scheduler s;
  auto c = config();
  TxJob p;
  p.node = 0;
  p.frame = frame(c, 0, Poll, 1, 1);
  p.frame.length = 5;
  p.ready = 0;
  p.expires = 1000;
  CHECK(s.enqueue(p));
  p.node = 1;
  p.frame = acknowledge(frame(c, 1, Hello, 1, 2));
  CHECK(s.enqueue(p));
  TxJob out;
  CHECK(s.pop(0, out) && out.frame.type == Ack);
  s.charge(0, 88);
  CHECK(!s.pop(1, out));
  CHECK(!s.pop(10000, out) && s.expired == 1);
  s.clear();
  for (unsigned i = 0; i < TxCapacity; i++) {
    p.node = i % 16;
    p.frame.sequence = i + 1;
    p.expires = 100000;
    CHECK(s.enqueue(p));
  }
  p.frame.sequence = 999;
  CHECK(!s.enqueue(p));
  CHECK(s.depth == 32);
  s.clear();
  CHECK(s.depth == 0);
  Phy phy;
  CHECK(airtimeUs(phy, 41) == 87296);
  CHECK(airtimeUs(phy, 72) == 133376);
  Scheduler fair;
  p.node = 0;
  p.frame.sequence = 70;
  CHECK(fair.enqueue(p));
  p.frame.sequence = 71;
  CHECK(fair.enqueue(p));
  p.node = 1;
  p.frame.sequence = 72;
  CHECK(fair.enqueue(p));
  CHECK(fair.pop(0, out) && out.node == 0);
  CHECK(fair.pop(0, out) && out.node == 1);
  RadioLifecycle absent;
  absent.start(false, 0);
  CHECK(absent.step(100000, true) == RadioAction::None);
  absent.start(true, 0);
  CHECK(absent.step(1, true) == RadioAction::None);
  CHECK(absent.step(2, true) == RadioAction::ReleaseReset);
  CHECK(absent.step(12, true) == RadioAction::None);
  CHECK(absent.step(111, true) == RadioAction::None);
  CHECK(absent.step(112, true) == RadioAction::BusyTimedOut);
  absent.fail(112);
  CHECK(absent.step(30111, true) == RadioAction::None);
  CHECK(absent.step(30112, true) == RadioAction::Restart);
  absent.start(true, 30112);
  CHECK(absent.step(30114, false) == RadioAction::ReleaseReset);
  CHECK(absent.step(30124, false) == RadioAction::Initialize);
  CHECK(!RadioLifecycle::txExpired(2088, 0, 88));
  CHECK(RadioLifecycle::txExpired(2089, 0, 88));
}
std::vector<uint8_t> unhex(const std::string &s) {
  std::vector<uint8_t> v;
  for (size_t i = 0; i < s.size(); i += 2)
    v.push_back(uint8_t(std::stoul(s.substr(i, 2), nullptr, 16)));
  return v;
}
void enterpriseProfileAndRetry() {
  using namespace gw::adaptive::enterprise;
  Profile profile;
  CHECK(!profile.valid());
  strcpy(profile.login.identity, "identity@example.test");
  strcpy(profile.login.username, "public-fixture");
  strcpy(profile.login.password, "fixture-only");
  CHECK(!profile.valid());  // the SSID is part of the profile, never assumed
  strcpy(profile.ssid, "Example Corp WiFi");
  CHECK(profile.valid());
  CHECK(!ready(profile.ca[0], true));
  strcpy(profile.ca, "-----BEGIN CERTIFICATE-----\nfixture\n-----END CERTIFICATE-----\n");
  CHECK(profile.valid());
  CHECK(!ready(profile.ca[0], false) && ready(profile.ca[0], true));
  strcpy(profile.login.domain, "radius.example.test");
  CHECK(profile.valid());
  Login update = profile.login;
  strcpy(update.domain, "other.example.test");
  strcpy(update.anonymous, "anonymous@example.test");
  CHECK(profile.login.sameAccount(update));
  strcpy(update.password, "new-fixture");
  CHECK(!profile.login.sameAccount(update));
  strcpy(profile.login.domain, "radius.-example.test");
  CHECK(!profile.valid());
  memset(profile.login.identity, 'x', sizeof(profile.login.identity));
  CHECK(!profile.valid());
  CHECK(!hostname("radius.example.test.", 20));

  // SSID rules: 1 to 32 printable bytes, NUL-terminated.
  CHECK(ssidText("x", 2) && ssidText("Example Corp WiFi", kSsidCapacity));
  CHECK(!ssidText("", kSsidCapacity));
  char longSsid[kSsidCapacity + 1];
  memset(longSsid, 'a', 33); longSsid[33] = 0;
  CHECK(!ssidText(longSsid, sizeof(longSsid)));
  CHECK(!ssidText("bad\tname", kSsidCapacity));

  // A v1 record (no SSID field) upgrades to version 2 with the only SSID v1
  // firmware joined; other fields stay byte-identical.
  Profile v1;
  v1.version = 1;
  strcpy(v1.login.identity, "identity@example.test");
  strcpy(v1.login.username, "public-fixture");
  strcpy(v1.login.password, "fixture-only");
  Profile stored;
  memcpy(static_cast<void *>(&stored), &v1, kV1Bytes);  // a v1 record is read as raw bytes
  CHECK(stored.version == 1 && !stored.valid());
  CHECK(stored.upgradeV1() && stored.version == 2 && !strcmp(stored.ssid, kV1Ssid));
  CHECK(!strcmp(stored.login.username, "public-fixture"));
  CHECK(!stored.upgradeV1());  // already version 2
  CHECK(sizeof(Profile) == kV1Bytes + kSsidCapacity);

  Retry retry;
  CHECK(retry.due(0));
  CHECK(retry.fail(0, false, 7) == 37);
  CHECK(!retry.due(36) && retry.due(37));
  CHECK(retry.authFailures() == 0);
  CHECK(retry.fail(37, true, 0) == 60);
  CHECK(retry.fail(97, false, 0) == 120);
  CHECK(retry.authFailures() == 1);
  CHECK(retry.fail(217, true, 0) == 240);
  CHECK(retry.fail(457, true, 0) == 480);
  CHECK(retry.locked() && !retry.due(3600));
  retry.reset();
  for (unsigned i = 0; i < 8; ++i) CHECK(retry.fail(0, false, UINT32_MAX) <= Retry::kMaxDelay);
  CHECK(!retry.locked() && retry.authFailures() == 0);
  const auto cappedMinimum = retry.fail(0, false, 0);
  CHECK(cappedMinimum < retry.fail(0, false, 15));
}

void websiteEndpoint() {
  using gw::adaptive::website::endpointAuthority;
  using gw::adaptive::website::validEndpoint;
  CHECK(validEndpoint("https://server.example/api/iot-gateway"));
  CHECK(validEndpoint("https://server.example:443/api/iot-gateway"));
  CHECK(validEndpoint("https://server.example:8443/api/iot-gateway"));
  CHECK(validEndpoint("https://server.example:1/api/iot-gateway"));
  CHECK(validEndpoint("https://server.example:65535/api/iot-gateway"));
  CHECK(validEndpoint("https://192.0.2.10:8443/api/iot-gateway"));
  CHECK(validEndpoint("https://server.example:80/api/iot-gateway"));
  size_t authorityLength;
  const char *authority = endpointAuthority("https://server.example:80/api/iot-gateway", authorityLength);
  CHECK(authority && std::string(authority, authorityLength) == "server.example:80");
  CHECK(!validEndpoint("https://server.example:0/api/iot-gateway"));
  CHECK(!validEndpoint("https://server.example:65536/api/iot-gateway"));
  CHECK(!validEndpoint("https://server.example:123456/api/iot-gateway"));
  CHECK(!validEndpoint("https://server.example:08443/api/iot-gateway"));
  CHECK(!validEndpoint("https://server.example:/api/iot-gateway"));
  CHECK(!validEndpoint("https://server.example:abc/api/iot-gateway"));
  CHECK(!validEndpoint("https://server.example:8443:443/api/iot-gateway"));
  CHECK(!validEndpoint("https://server.example:8443"));
  CHECK(!validEndpoint("https://server.example.:8443/api/iot-gateway"));
  CHECK(!validEndpoint("https://server.example-:8443/api/iot-gateway"));
  CHECK(!validEndpoint("https://server.example@server.example:8443/api/iot-gateway"));
  CHECK(!validEndpoint("https://[::1]:8443/api/iot-gateway"));
  CHECK(!validEndpoint("https://server.example:8443/api/iot-gateway?test=1"));
  CHECK(!validEndpoint("https://server.example:8443/api/iot-gateway#test"));
}

// Only a unit without a record may open its access point.
void accessStart() {
  using namespace gw::access;
  Settings owner, out;
  strcpy(owner.ap, "test-password");
  strcpy(owner.code, "test-code");
  uint8_t record[kRecordMax]{};
  const size_t size = encode(owner, record);
  CHECK(size);
  CHECK(startMode(Read::Missing, record, 0, out) == Start::FirstSetup);
  CHECK(startMode(Read::Found, record, size, out) == Start::Saved);
  CHECK(!strcmp(out.ap, owner.ap) && !strcmp(out.code, owner.code));
  out = Settings{};
  CHECK(startMode(Read::Error, record, size, out) == Start::Unreadable);
  CHECK(startMode(Read::Found, record, 0, out) == Start::Unreadable);
  for (size_t cut = 1; cut < size; cut++)
    CHECK(startMode(Read::Found, record, cut, out) == Start::Unreadable);
  for (size_t i = 0; i < size; i++) {
    record[i] ^= 1;
    CHECK(startMode(Read::Found, record, size, out) == Start::Unreadable);
    record[i] ^= 1;
  }
  CHECK(!out.ap[0] && !out.code[0]);
  // The random password of a first setup: valid for WPA2 and easy to read.
  char password[kMaxLength + 1];
  uint8_t random[kSetupLength];
  for (unsigned seed = 0; seed < 256; ++seed) {
    for (size_t i = 0; i < kSetupLength; ++i) random[i] = uint8_t(seed + 37 * i);
    setupPassword(random, password);
    CHECK(strlen(password) == kSetupLength && valid(password) && !strpbrk(password, "01ilo"));
  }
  CHECK(ownHost("192.168.4.1") && ownHost("192.168.4.1:80"));
  for (const char *host : {"", "192.168.4.1.example.invalid", "example.invalid", "192.168.4.1.", "192.168.4.1:8080"})
    CHECK(!ownHost(host));
}

// Wrong access codes cost time, the owner is never locked out.
void accessCodeLimit() {
  constexpr uint64_t T = CodeLimiter::kAttemptMs;
  constexpr uint32_t owner = 1;
  {
    CodeLimiter limit;
    CHECK(limit.waitMs(owner, 5000) == T);  // Also after a restart.
    CHECK(limit.waitMs(owner, 5000 + T - 1) == 1);
    CHECK(limit.waitMs(owner, 5000 + T) == 0);
    CHECK(limit.waitMs(owner, 5000 + T) == 0);  // A correct code costs nothing.
    limit.wrong(owner, 5000 + T);
    CHECK(limit.waitMs(owner, 5000 + T) == T);
    CHECK(limit.waitMs(owner, 5000 + 2 * T) == 0);
    // Old attempts do not add up without a limit.
    const uint64_t later = 1000 * T;
    for (unsigned i = 0; i < CodeLimiter::kBurst; ++i) {
      CHECK(limit.waitMs(owner, later) == 0);
      limit.wrong(owner, later);
    }
    CHECK(limit.waitMs(owner, later) == T);
  }
  // Attackers that try every 100 ms, with changing addresses, for 6 hours.
  for (uint32_t addresses : {1u, 3u, 4u, 5u, 200u}) {
    CodeLimiter limit;
    uint64_t compared = 0, ownerWait = 0;
    const uint64_t end = 6 * 3600000ull;
    for (uint64_t now = 0, n = 0; now < end; now += 100, ++n) {
      const uint32_t peer = 100 + uint32_t(n % addresses);
      if (!limit.waitMs(peer, now)) {
        ++compared;
        limit.wrong(peer, now);
      }
      if (addresses < CodeLimiter::kPeers && now >= T) ownerWait = std::max(ownerWait, limit.waitMs(owner, now));
      else if (addresses < CodeLimiter::kPeers) limit.waitMs(owner, now);
    }
    CHECK(compared <= CodeLimiter::kPeers * (end / T));
    CHECK(ownerWait == 0);
    // A restart every 21 s gives no more attempts than waiting.
    uint64_t restarted = 0;
    for (unsigned boot = 0; boot < 100; ++boot) {
      CodeLimiter fresh;
      for (uint64_t now = 0; now < T + 1000; now += 100)
        if (!fresh.waitMs(100, now)) { ++restarted; fresh.wrong(100, now); }
    }
    CHECK(restarted == 100);
  }
}

// Somebody records every packet of a node and sends old ones again at any time, also
// after a restart of the Gateway. A shown value is always newer than all before it.
void recordedPackets() {
  uint64_t state = 88172645463325252ull;
  auto random = [&](uint32_t n) {
    state ^= state << 13, state ^= state >> 7, state ^= state << 17;
    return uint32_t((state >> 32) % n);
  };
  Memory flash;
  uint8_t key[32]{7};
  Config c;
  c.enabled = true;
  c.nodes[0].occupied = c.nodes[0].enabled = true;
  memcpy(c.nodes[0].key, key, 32);
  std::vector<std::vector<uint8_t>> tape;
  uint32_t sequence = 0, reading = 0, newest = 0, lastPoll = 0;
  unsigned shown = 0;
  for (unsigned start = 0; start < 60; ++start) {
    Banks banks(flash, "a", "b", 2);
    Sequences numbers(banks);
    CHECK(numbers.load(start == 0));
    IO io;
    Gateway g(io);
    g.configure(c);
    uint64_t now = 1000;
    uint32_t question = 0;
    for (unsigned step = 0; step < 600; ++step) {
      now += random(4000);
      const uint32_t what = random(6);
      if (what < 3 && !tape.empty()) {
        const auto &old = tape[random(uint32_t(tape.size()))];
        g.receive(old.data(), old.size(), now);
      } else if (what == 3 || what == 4) {
        Frame f;
        f.type = what == 3 ? Hello : Telemetry;
        f.length = what == 3 ? 24 : 32;
        f.network = 1, f.source = 2, f.destination = 1, f.session = 9, f.sequence = ++sequence;
        if (what == 3) {
          f.payload[0] = 3, f.payload[1] = 7, f.payload[2] = 'x';
        } else {
          p32(f.payload, question);  // 0: a reading that nobody asked for
          p32(f.payload + 20, ++reading);
          question = 0;
        }
        std::vector<uint8_t> packet(MaxPacket);
        packet.resize(encode(f, key, packet.data()));
        tape.push_back(packet);
        if (random(4)) g.receive(packet.data(), packet.size(), now);  // the attacker can hold it back
      } else {
        g.poll(0, 0, 0, now);
      }
      g.tick(now);
      for (const auto &r : io.reservations) {
        uint32_t number = 0;
        const bool ok = numbers.take(r.network, r.node, r.session, number);
        g.sequenceReady(r.index, r.token, ok, number, now);
      }
      io.reservations.clear();
      TxJob job;
      while (g.nextTx(now, job)) {
        if (job.frame.type == Poll) {
          CHECK(job.frame.sequence > lastPoll);
          lastPoll = question = job.frame.sequence;
        }
        g.transmitted(job, true, now, 1);
        now += 100;
      }
      if (g.nodes[0].hasLive && g.nodes[0].live.revision != newest) {
        CHECK(g.nodes[0].live.revision > newest);
        newest = g.nodes[0].live.revision;
        ++shown;
      }
    }
  }
  CHECK(shown > 100);
}
int main(int argc, char **argv) {
  if (argc == 4 && std::string(argv[1]) == "--hmac") {
    auto key = unhex(argv[2]), data = unhex(argv[3]);
    if (key.size() != 32)
      return 2;
    uint8_t digest[32];
    hmac(key.data(), data.data(), data.size(), digest);
    constexpr char digits[] = "0123456789abcdef";
    for (uint8_t b : digest)
      std::cout << digits[b >> 4] << digits[b & 15];
    return 0;
  }
  if (argc == 4 && std::string(argv[1]) == "--vector") {
    auto key = unhex(argv[2]), packet = unhex(argv[3]);
    Frame f;
    CHECK(key.size() == 32);
    CHECK(decode(packet.data(), packet.size(), key.data(), f) == Reject::None);
    uint8_t out[152];
    CHECK(encode(f, key.data(), out) == packet.size());
    CHECK(equal(out, packet.data(), packet.size()));
    std::cout << "PASS production codec/HMAC public vector\n";
    return 0;
  }
  codec();
  storage();
  reassembly();
  schneiderArchive();
  sessions();
  scheduler();
  ackQueueReserve();
  automaticRefresh();
  channelAccess();
  slowPhySessionChallenge();
  pairingAckDelayedBeyondCandidateTTL();
  archiveCadFailureReleasesOwner();
  validatedArchiveCompletionTimeout();
  challengeReservationBackoff();
  slowPhyAckRetention();
  slowPhyFourNodeBacklog();
  expiredAckNeverRevives();
  expiredQueuedPollNotRevived();
  fourNodePtmp();
  retainedLastValidReading();
  enterpriseProfileAndRetry();
  websiteEndpoint();
  accessStart();
  accessCodeLimit();
  recordedPackets();
  std::cout << "PASS " << checks << " production-core regression assertions\n";
}
