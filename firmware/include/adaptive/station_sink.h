// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Gateway application sink for Energy Station records carried by Adaptive-LoRa
// wire v7 (PayloadPort::Sink). Pure C++17 so the native and cross-repository
// tests run the exact production decision code.
//
// ACK semantics (upstream payload_types.h: the ACK bit is set for ACCEPTED,
// PERSISTED and DUPLICATE, cleared for REFUSED):
//  * POWER_CHECKPOINT and GAS_HOURLY are durable. A new record is copied to a
//    bounded storage queue and REFUSED until the storage owner has written and
//    read it back. A later identical offer is then answered DUPLICATE, which is
//    the first positive ACK. This is the deferred-commit pattern documented in
//    upstream docs/en/SCHEDULED_LINK.md#delivery-semantics. A cleared bit reaches
//    the Client as MISSING (never NOT_ADMITTED), so the Client's three-refusal
//    stop rule is not triggered; it re-offers the same bytes after 15 s.
//  * POWER_TELEMETRY is ephemeral. It is ACCEPTED into a per-Client latest value
//    without touching the durable outbox. An older snapshot never replaces a
//    newer one and an exact repeat is a DUPLICATE.
//  * STATION_STATUS is a link heartbeat. It is ACCEPTED into per-Client
//    status flags only; it never carries or replaces a measurement.
//  * Undecodable bytes, a profile/kind mismatch or a conflicting immutable
//    record are REFUSED and counted. They are never stored.
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "common/protocol/multiclient_protocol.h"
#include "common/protocol/payload_types.h"
#include "outbox.h"

namespace gw { namespace adaptive {
using adaptive_lora::PayloadDelivery;
using adaptive_lora::SinkResult;

constexpr uint16_t kRegistryLimit = adaptive_lora::multiclient::kPopulationLimit;
constexpr size_t kPendingWrites = 4;
// A queued write whose completion never arrived (lost completion, storage task
// stall) is forgotten after this time, so the next identical offer is queued
// again instead of being refused forever. Storage answers ALREADY if it had
// in fact stored it.
constexpr uint64_t kPendingTimeoutUs = 30000000ULL;

struct PendingWrite {
  uint64_t key = 0;
  uint32_t crc = 0;
  StoredRecord record{};
  bool reportsIdentity = false;
};

// Why the sink answered the way it did; the newest per Client is shown.
enum class SinkReason : uint8_t {
  NONE, TELEMETRY_NEW, TELEMETRY_STALE, TELEMETRY_REPEAT, DURABLE_QUEUED, DURABLE_PENDING,
  DURABLE_DUPLICATE, DURABLE_CONFLICT, QUEUE_FULL, INDEX_BUSY, STORAGE_OFFLINE, STORE_FAILED,
  INVALID_BYTES, UNREGISTERED, STATUS_NEW, STATUS_REPEAT, QUOTA_NOT_ADMITTED
};
inline const char *sinkReasonName(SinkReason r) {
  switch (r) {
    case SinkReason::QUOTA_NOT_ADMITTED: return "quota_not_admitted";
    case SinkReason::NONE: return "none";
    case SinkReason::TELEMETRY_NEW: return "telemetry_accepted";
    case SinkReason::TELEMETRY_STALE: return "telemetry_older_kept_newer";
    case SinkReason::TELEMETRY_REPEAT: return "telemetry_repeat";
    case SinkReason::DURABLE_QUEUED: return "durable_queued_refused_until_verified";
    case SinkReason::DURABLE_PENDING: return "durable_write_pending";
    case SinkReason::DURABLE_DUPLICATE: return "durable_verified_ack";
    case SinkReason::DURABLE_CONFLICT: return "durable_conflict_refused";
    case SinkReason::QUEUE_FULL: return "storage_queue_full";
    case SinkReason::INDEX_BUSY: return "index_busy";
    case SinkReason::STORAGE_OFFLINE: return "storage_offline";
    case SinkReason::STORE_FAILED: return "store_failed";
    case SinkReason::INVALID_BYTES: return "invalid_application_bytes";
    case SinkReason::UNREGISTERED: return "unregistered_source";
    case SinkReason::STATUS_NEW: return "status_accepted";
    case SinkReason::STATUS_REPEAT: return "status_repeat";
  }
  return "unknown";
}

struct TelemetryValue {
  uint32_t key = 0, sequence = 0, captured = 0;
  uint8_t profile = 0;
  bool currentPresent = false;
  double energy = 0;
  float current = 0;
  uint64_t receivedUs = 0;
};
struct CheckpointValue {
  uint32_t day = 0, started = 0, captured = 0;
  uint8_t index = 0, profile = 0;
  double energy = 0;
  uint64_t receivedUs = 0;
};
struct GasValue {
  uint32_t day = 0, started = 0, captured = 0;
  uint8_t hour = 0;
  double total = 0;
  float temperature = 0, pressure = 0, actual = 0, standard = 0;
  uint64_t receivedUs = 0;
};

struct ClientState {
  uint16_t id = 0;
  // Last authenticated reception from this Client (Request or DATA), from the
  // link telemetry. Gateway monotonic microseconds.
  bool contact = false, metrics = false;
  uint64_t contactUs = 0;
  float rssi = 0, snr = 0;
  uint8_t dataSf = 0;
  uint64_t dataUs = 0;  // Last application DATA handed to the sink.
  uint8_t lastKind = 0, lastResult = 0;
  SinkReason lastReason = SinkReason::NONE;
  uint32_t offers = 0, acknowledged = 0, refused = 0, durableStored = 0, duplicates = 0,
           conflicts = 0, invalid = 0, telemetry = 0, stale = 0;
  bool hasTelemetry = false, hasCheckpoint = false, hasGas = false, hasStatus = false;
  // Last STATION_STATUS heartbeat: lora_app::StatusFlag bits and station profile.
  uint8_t statusFlags = 0, statusProfile = 0;
  uint32_t statusKey = 0, statusSequence = 0, statuses = 0, deviceFingerprint = 0;
  bool reportsFingerprint = false;
  uint64_t statusUs = 0;
  TelemetryValue live{};
  CheckpointValue checkpoint{};
  GasValue gas{};
};

struct SinkCounters {
  uint32_t offers = 0, acknowledged = 0, refused = 0, queued = 0, durableStored = 0,
           durableDuplicates = 0, conflicts = 0, invalid = 0, queueFull = 0, indexBusy = 0,
           storeFailed = 0, telemetry = 0, unregistered = 0, pendingExpired = 0, storageOffline = 0;
};

class StationSink {
 public:
  using LookupFn = bool (*)(void *, uint64_t key, uint32_t crc, Lookup &result);  // false: index busy/offline
  using EnqueueFn = bool (*)(void *, const PendingWrite &);
  using FingerprintFn = void (*)(uint16_t, uint32_t, uint32_t);
  using IdentityLookupFn = bool (*)(uint64_t, uint32_t, uint32_t, uint32_t, bool, Lookup &);
  struct Hooks {
    LookupFn lookup = nullptr;
    EnqueueFn enqueue = nullptr;
    void *context = nullptr;
    FingerprintFn fingerprint = nullptr;
    IdentityLookupFn identityLookup = nullptr;
  };

  // `table` must hold `population` entries and outlive the sink. The firmware
  // allocates it once, sized to the provisioned registry, so a small network
  // does not reserve RAM for 128 positions.
  void configure(uint16_t gatewayId, uint16_t population, uint32_t generation, Hooks hooks, ClientState *table) {
    gateway_ = gatewayId;
    population_ = !table ? 0 : population > kRegistryLimit ? kRegistryLimit : population;
    generation_ = generation;
    hooks_ = hooks;
    counters_ = SinkCounters{};
    memset(pending_, 0, sizeof(pending_));
    clients_ = table;
    for (uint16_t i = 0; i < population_; ++i) {
      clients_[i] = ClientState{};
      clients_[i].id = adaptive_lora::multiclient::registeredId(i, gatewayId);
    }
  }

  static SinkResult deliver(void *self, const PayloadDelivery &packet) {
    return static_cast<StationSink *>(self)->handle(packet);
  }

  SinkResult handle(const PayloadDelivery &p) {
    ++counters_.offers;
    ClientState *c = find(p.source);
    if (!c) { ++counters_.unregistered; return refuse(nullptr, SinkReason::UNREGISTERED); }
    ++c->offers;
    c->dataUs = nowUs_;
    fort::lora_app::Record r;
    if (!p.bytes || !p.size || p.size > kRecordBytes || !fort::lora_app::decode(p.bytes, p.size, r)) {
      ++counters_.invalid; ++c->invalid;
      return refuse(c, SinkReason::INVALID_BYTES);
    }
    c->lastKind = r.kind;
    if (r.kind == fort::lora_app::POWER_TELEMETRY) return telemetry(*c, r);
    if (r.kind == fort::lora_app::STATION_STATUS)
      return status(*c, r, p.size == fort::lora_app::detail::STATUS_BYTES);
    return durable(*c, r, p);
  }

  // Storage owner finished a queued write (radio worker context).
  void completed(uint64_t key, Admit result) {
    for (auto &slot : pending_) {
      if (!slot.used || slot.key != key) continue;
      slot.used = false;
      ClientState *c = find(slot.client);
      if (result == Admit::STORED || result == Admit::ALREADY) {
        ++counters_.durableStored;
        if (c) ++c->durableStored;
      } else {
        ++counters_.storeFailed;
        if (c) c->lastReason = result == Admit::CONFLICT ? SinkReason::DURABLE_CONFLICT :
            result == Admit::NOT_ADMITTED ? SinkReason::QUOTA_NOT_ADMITTED : SinkReason::STORE_FAILED;
      }
      return;
    }
  }

  // Link telemetry observed an authenticated packet from `id`.
  void contact(uint16_t id, uint64_t atUs, bool metrics, float rssi, float snr, uint8_t dataSf) {
    ClientState *c = find(id);
    if (!c || (c->contact && c->contactUs == atUs)) return;
    c->contact = true; c->contactUs = atUs; c->metrics = metrics; c->rssi = rssi; c->snr = snr;
    if (dataSf) c->dataSf = dataSf;
  }

  void setNow(uint64_t nowUs) { nowUs_ = nowUs; }
  void setSession(uint32_t session) { session_ = session; }
  uint16_t population() const { return population_; }
  uint16_t gateway() const { return gateway_; }
  const ClientState &client(uint16_t position) const {
    static const ClientState none{};
    return position < population_ ? clients_[position] : none;
  }
  const SinkCounters &counters() const { return counters_; }
  size_t pendingWrites() const {
    size_t n = 0;
    for (const auto &slot : pending_) n += slot.used;
    return n;
  }

 private:
  struct Pending { bool used; uint16_t client; uint64_t key; uint64_t atUs; };

  ClientState *find(uint16_t id) {
    if (!adaptive_lora::multiclient::registeredClient(id, gateway_, population_)) return nullptr;
    return &clients_[adaptive_lora::multiclient::registryPosition(id, gateway_)];
  }
  SinkResult refuse(ClientState *c, SinkReason reason) {
    ++counters_.refused;
    if (c) { ++c->refused; c->lastReason = reason; c->lastResult = uint8_t(SinkResult::REFUSED); }
    return SinkResult::REFUSED;
  }
  SinkResult ack(ClientState &c, SinkReason reason, SinkResult result) {
    ++counters_.acknowledged; ++c.acknowledged;
    c.lastReason = reason; c.lastResult = uint8_t(result);
    return result;
  }

  SinkResult status(ClientState &c, const fort::lora_app::Record &r, bool hasFingerprint) {
    ++c.statuses;
    const bool repeat = c.hasStatus && c.statusKey == r.key && c.statusSequence == r.sequence;
    if (repeat) { ++c.duplicates; return ack(c, SinkReason::STATUS_REPEAT, SinkResult::DUPLICATE); }
    if (c.hasStatus && c.statusKey == r.key && int32_t(r.sequence - c.statusSequence) < 0)
      return ack(c, SinkReason::STATUS_NEW, SinkResult::ACCEPTED);
    c.hasStatus = true; c.statusFlags = r.index; c.statusProfile = r.profile;
    c.reportsFingerprint = hasFingerprint;
    c.deviceFingerprint = r.deviceFingerprint;
    c.statusKey = r.key; c.statusSequence = r.sequence; c.statusUs = nowUs_;
    if (hasFingerprint && hooks_.fingerprint) hooks_.fingerprint(c.id, generation_, r.deviceFingerprint);
    return ack(c, SinkReason::STATUS_NEW, SinkResult::ACCEPTED);
  }

  SinkResult telemetry(ClientState &c, const fort::lora_app::Record &r) {
    ++counters_.telemetry; ++c.telemetry;
    if (c.hasTelemetry && c.live.key == r.key) {
      if (r.sequence == c.live.sequence) { ++c.duplicates; return ack(c, SinkReason::TELEMETRY_REPEAT, SinkResult::DUPLICATE); }
      if (int32_t(r.sequence - c.live.sequence) < 0) { ++c.stale; return ack(c, SinkReason::TELEMETRY_STALE, SinkResult::ACCEPTED); }
    } else if (c.hasTelemetry && r.captured < c.live.captured) {
      // A new boot key with an older capture time never hides a newer value.
      ++c.stale;
      return ack(c, SinkReason::TELEMETRY_STALE, SinkResult::ACCEPTED);
    }
    c.hasTelemetry = true;
    c.live.key = r.key; c.live.sequence = r.sequence; c.live.captured = r.captured;
    c.live.profile = r.profile; c.live.energy = r.energy;
    c.live.currentPresent = r.currentPresent;
    c.live.current = r.currentPresent ? float(r.currentA) : NAN;  // Missing current is never zero.
    c.live.receivedUs = nowUs_;
    return ack(c, SinkReason::TELEMETRY_NEW, SinkResult::ACCEPTED);
  }

  void remember(ClientState &c, const fort::lora_app::Record &r) {
    if (r.kind == fort::lora_app::POWER_CHECKPOINT) {
      if (c.hasCheckpoint && (c.checkpoint.day > r.key || (c.checkpoint.day == r.key && c.checkpoint.index > r.index)))
        return;  // Keep the newest capture visible.
      c.hasCheckpoint = true;
      c.checkpoint = {r.key, r.started, r.captured, r.index, r.profile, r.energy, nowUs_};
    } else {
      if (c.hasGas && (c.gas.day > r.key || (c.gas.day == r.key && c.gas.hour > r.index))) return;
      c.hasGas = true;
      c.gas.day = r.key; c.gas.started = r.started; c.gas.captured = r.captured; c.gas.hour = r.index;
      c.gas.total = r.gas.total; c.gas.temperature = r.gas.temperature; c.gas.pressure = r.gas.pressure;
      c.gas.actual = r.gas.actual; c.gas.standard = r.gas.standard; c.gas.receivedUs = nowUs_;
    }
  }

  SinkResult durable(ClientState &c, const fort::lora_app::Record &r, const PayloadDelivery &p) {
    const uint64_t key = recordKey(c.id, generation_, r);
    const uint32_t crc = crc32(p.bytes, p.size);
    Lookup found = Lookup::NONE;
    if (!hooks_.lookup && !hooks_.identityLookup) {
      ++counters_.storageOffline;
      return refuse(&c, SinkReason::STORAGE_OFFLINE);
    }
    const bool read = hooks_.identityLookup ?
        hooks_.identityLookup(key, crc, generation_, c.deviceFingerprint, c.reportsFingerprint, found) :
        hooks_.lookup(hooks_.context, key, crc, found);
    if (!read) {
      ++counters_.indexBusy;
      return refuse(&c, SinkReason::INDEX_BUSY);
    }
    if (found == Lookup::OFFLINE) {
      ++counters_.storageOffline;
      return refuse(&c, SinkReason::STORAGE_OFFLINE);
    }
    if (found == Lookup::SAME) {
      ++counters_.durableDuplicates; ++c.duplicates;
      remember(c, r);
      return ack(c, SinkReason::DURABLE_DUPLICATE, SinkResult::DUPLICATE);
    }
    if (found == Lookup::CONFLICT) {
      ++counters_.conflicts; ++c.conflicts;
      return refuse(&c, SinkReason::DURABLE_CONFLICT);
    }
    for (auto &slot : pending_) {
      if (slot.used && nowUs_ - slot.atUs > kPendingTimeoutUs) { slot.used = false; ++counters_.pendingExpired; }
      if (slot.used && slot.key == key) return refuse(&c, SinkReason::DURABLE_PENDING);
    }
    Pending *free = nullptr;
    for (auto &slot : pending_) if (!slot.used) { free = &slot; break; }
    PendingWrite write;
    write.key = key; write.crc = crc;
    write.record.client = c.id; write.record.generation = generation_; write.record.session = session_;
    write.record.uptimeS = uint32_t(nowUs_ / 1000000ULL);
    write.reportsIdentity = c.reportsFingerprint;
    write.record.identityTag = c.deviceFingerprint;
    write.record.length = p.size;
    memcpy(write.record.bytes, p.bytes, p.size);
    if (!free || !hooks_.enqueue || !hooks_.enqueue(hooks_.context, write)) {
      ++counters_.queueFull;
      return refuse(&c, SinkReason::QUEUE_FULL);
    }
    *free = {true, c.id, key, nowUs_};
    ++counters_.queued;
    remember(c, r);  // Received and valid; durability is reported separately.
    return refuse(&c, SinkReason::DURABLE_QUEUED);
  }

  uint16_t gateway_ = 1, population_ = 0;
  uint32_t generation_ = 0, session_ = 0;
  uint64_t nowUs_ = 0;
  Hooks hooks_{};
  SinkCounters counters_{};
  Pending pending_[kPendingWrites] = {};
  ClientState *clients_ = nullptr;
};

}} // namespace gw::adaptive
