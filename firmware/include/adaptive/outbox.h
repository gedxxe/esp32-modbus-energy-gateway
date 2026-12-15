// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Durable Gateway outbox for Energy Station application records received over
// Adaptive-LoRa. Pure C++17: no Arduino, FreeRTOS or filesystem includes, so the
// same code runs in the native tests and on the Heltec V3.4 storage task.
//
// Failure model. A slot is written in one call and read back byte-for-byte
// before the record counts as stored. Only a stored record can later turn into
// a positive ACK (DUPLICATE answer of the sink), so an interrupted or failed
// write is never acknowledged. A slot is reused only after the local consumer
// marked it exported (consumed cursor); otherwise admit() reports FULL and the
// Client keeps the record (its cursor does not advance). Slots whose magic,
// CRC, sequence position or application bytes are invalid are counted as
// corrupt and treated as free.
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "lora_app_payload.h"

namespace gw { namespace adaptive {

constexpr size_t kSlotBytes = 64;
constexpr size_t kOutboxSlots = 2048;
constexpr size_t kRecordBytes = fort::lora_app::MAX_BYTES;
constexpr uint8_t kSlotVersion = 1;
static_assert(kRecordBytes == 32, "The Client application ceiling is 32 bytes");

inline uint32_t crc32(const uint8_t *bytes, size_t length, uint32_t crc = 0) {
  crc = ~crc;
  for (size_t i = 0; i < length; ++i) {
    crc ^= bytes[i];
    for (int bit = 0; bit < 8; ++bit) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
  }
  return ~crc;
}

inline void put16(uint8_t *p, uint16_t v) { p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); }
inline void put32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; ++i) p[i] = uint8_t(v >> (8 * i)); }
inline uint16_t get16(const uint8_t *p) { return uint16_t(p[0] | (p[1] << 8)); }
inline uint32_t get32(const uint8_t *p) {
  return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

// Durable application identity. It never uses the radio frame, transport
// sequence or Gateway reception time. A power checkpoint is identified by the
// authenticated Client ID, meter profile, WIB day number and checkpoint index;
// a gas hourly record by Client ID, the gas profile, day and hour. The low byte
// of the credential generation tag keeps a reprovisioned network apart. The
// content CRC decides between an identical repeat and a conflicting record.
inline bool durableKind(uint8_t kind) {
  return kind == fort::lora_app::POWER_CHECKPOINT || kind == fort::lora_app::GAS_HOURLY;
}
inline uint64_t recordKey(uint16_t client, uint32_t generation, const fort::lora_app::Record &r) {
  return (uint64_t(client) << 48) | (uint64_t(r.kind) << 40) | (uint64_t(r.profile) << 32) |
         (uint64_t(uint16_t(r.key)) << 16) | (uint64_t(r.index) << 8) | uint64_t(generation & 0xFF);
}

struct StoredRecord {
  uint32_t sequence = 0;    // Append number, starts at 1, never reused.
  uint16_t client = 0;      // Authenticated source ID.
  uint32_t generation = 0;  // Credential generation tag of the Gateway.
  uint32_t session = 0;     // Gateway session number at reception (persisted, monotonic).
  uint32_t uptimeS = 0;     // Gateway uptime at reception, seconds. Not a wall clock.
  uint8_t length = 0;
  uint8_t bytes[kRecordBytes] = {};
};

// Slot layout, little endian:
//  0 'G' 'W' version length | 4 sequence | 8 client | 10 generation | 14 session
// 18 uptimeS | 22 payload[32] | 54 crc32(0..53) | 58 six zero bytes
inline void encodeSlot(const StoredRecord &r, uint8_t (&s)[kSlotBytes]) {
  memset(s, 0, sizeof(s));
  s[0] = 'G'; s[1] = 'W'; s[2] = kSlotVersion; s[3] = r.length;
  put32(s + 4, r.sequence); put16(s + 8, r.client); put32(s + 10, r.generation);
  put32(s + 14, r.session); put32(s + 18, r.uptimeS);
  memcpy(s + 22, r.bytes, r.length <= kRecordBytes ? r.length : 0);
  put32(s + 54, crc32(s, 54));
}

// Validates framing and CRC; the caller still decodes the application bytes.
inline bool decodeSlot(const uint8_t (&s)[kSlotBytes], StoredRecord &out) {
  if (s[0] != 'G' || s[1] != 'W' || s[2] != kSlotVersion || !s[3] || s[3] > kRecordBytes) return false;
  if (get32(s + 54) != crc32(s, 54)) return false;
  for (size_t i = 58; i < kSlotBytes; ++i) if (s[i]) return false;
  for (size_t i = 22 + s[3]; i < 54; ++i) if (s[i]) return false;
  StoredRecord r;
  r.length = s[3]; r.sequence = get32(s + 4); r.client = get16(s + 8); r.generation = get32(s + 10);
  r.session = get32(s + 14); r.uptimeS = get32(s + 18);
  memcpy(r.bytes, s + 22, r.length);
  if (!r.sequence || !r.client) return false;
  out = r;
  return true;
}

// Storage backend. Implementations must make write() durable before it
// returns (flush) and keep the cursor update atomic (write temp + rename).
class OutboxFile {
 public:
  virtual ~OutboxFile() = default;
  // Opens an existing file and returns its size, or 0 when absent.
  virtual size_t open() = 0;
  // Creates a zero-filled file of exactly `bytes`.
  virtual bool create(size_t bytes) = 0;
  virtual bool read(size_t offset, uint8_t *bytes, size_t length) = 0;
  virtual bool write(size_t offset, const uint8_t *bytes, size_t length) = 0;
  // false only for an unreadable cursor; an absent cursor is value 0.
  virtual bool readCursor(uint32_t &value) = 0;
  virtual bool writeCursor(uint32_t value) = 0;
};

enum class Lookup : uint8_t { NONE, SAME, CONFLICT, OFFLINE };
enum class Admit : uint8_t { STORED, ALREADY, CONFLICT, FULL, INVALID, IO_ERROR, OFFLINE };
inline const char *admitName(Admit a) {
  switch (a) {
    case Admit::STORED: return "stored";
    case Admit::ALREADY: return "already_stored";
    case Admit::CONFLICT: return "conflict";
    case Admit::FULL: return "outbox_full";
    case Admit::INVALID: return "invalid";
    case Admit::IO_ERROR: return "io_error";
    case Admit::OFFLINE: return "storage_offline";
  }
  return "unknown";
}

class Outbox {
 public:
  // Scans every slot and rebuilds the RAM index. A missing file is created.
  // A file of a different size is left untouched and the outbox stays offline.
  const char *begin(OutboxFile &file, size_t slots = kOutboxSlots) {
    file_ = nullptr; online_ = false; stored_ = corrupt_ = 0; last_ = 0; consumed_ = 0;
    slots_ = slots > kOutboxSlots ? kOutboxSlots : slots;
    if (!slots_) return "outbox_capacity";
    memset(entries_, 0, sizeof(entries_));
    const size_t bytes = slots_ * kSlotBytes;
    size_t size = file.open();
    if (!size) {
      if (!file.create(bytes)) return "outbox_create_failed";
      size = file.open();
    }
    if (size != bytes) return "outbox_size_mismatch";
    if (!file.readCursor(consumed_)) return "outbox_cursor_unreadable";
    uint8_t slot[kSlotBytes];
    for (size_t i = 0; i < slots_; ++i) {
      if (!file.read(i * kSlotBytes, slot, sizeof(slot))) return "outbox_read_failed";
      if (empty(slot)) continue;
      StoredRecord r;
      fort::lora_app::Record app;
      if (!decodeSlot(slot, r) || (r.sequence - 1) % slots_ != i ||
          !fort::lora_app::decode(r.bytes, r.length, app) || !durableKind(app.kind)) {
        ++corrupt_;
        continue;
      }
      entries_[i] = {recordKey(r.client, r.generation, app), crc32(r.bytes, r.length), r.sequence};
      ++stored_;
      if (r.sequence > last_) last_ = r.sequence;
    }
    if (consumed_ > last_) last_ = consumed_;  // Sequence numbers never move backwards.
    file_ = &file;
    online_ = true;
    return nullptr;
  }

  bool online() const { return online_; }
  // Optional mutual exclusion around index mutation, for a reader on another
  // task (the radio worker's lookup). The flash write and readback run
  // outside it, so the lock is held only for the in-RAM update.
  using LockFn = void (*)(void *);
  void setGuard(LockFn lock, LockFn unlock, void *context) { lock_ = lock; unlock_ = unlock; guard_ = context; }
  Lookup lookup(uint64_t key, uint32_t crc) const {
    for (size_t i = 0; i < slots_; ++i)
      if (entries_[i].sequence && entries_[i].key == key)
        return entries_[i].crc == crc ? Lookup::SAME : Lookup::CONFLICT;
    return Lookup::NONE;
  }

  // Stores one durable record and verifies it by reading it back.
  Admit admit(StoredRecord r) {
    if (!online_) return Admit::OFFLINE;
    fort::lora_app::Record app;
    if (!r.client || !r.length || r.length > kRecordBytes ||
        !fort::lora_app::decode(r.bytes, r.length, app) || !durableKind(app.kind)) return Admit::INVALID;
    const uint64_t key = recordKey(r.client, r.generation, app);
    const uint32_t crc = crc32(r.bytes, r.length);
    const Lookup found = lookup(key, crc);
    if (found == Lookup::SAME) return Admit::ALREADY;
    if (found == Lookup::CONFLICT) return Admit::CONFLICT;
    if (last_ == UINT32_MAX) return Admit::FULL;
    r.sequence = last_ + 1;
    const size_t index = (r.sequence - 1) % slots_;
    if (entries_[index].sequence && entries_[index].sequence > consumed_) return Admit::FULL;
    uint8_t slot[kSlotBytes], check[kSlotBytes];
    encodeSlot(r, slot);
    // The old index entry stays valid until the new slot is verified; an
    // interrupted write leaves a corrupt slot that the next scan frees.
    if (!file_->write(index * kSlotBytes, slot, sizeof(slot)) ||
        !file_->read(index * kSlotBytes, check, sizeof(check)) || memcmp(slot, check, sizeof(slot))) {
      ++ioErrors_;
      return Admit::IO_ERROR;
    }
    if (lock_) lock_(guard_);
    if (!entries_[index].sequence) ++stored_;
    entries_[index] = {key, crc, r.sequence};
    last_ = r.sequence;
    if (unlock_) unlock_(guard_);
    return Admit::STORED;
  }

  // Reads the record with this append number, if it is still retained.
  bool read(uint32_t sequence, StoredRecord &out) {
    if (!online_ || !sequence || sequence > last_) return false;
    const size_t index = (sequence - 1) % slots_;
    if (entries_[index].sequence != sequence) return false;
    uint8_t slot[kSlotBytes];
    StoredRecord r;
    if (!file_->read(index * kSlotBytes, slot, sizeof(slot)) || !decodeSlot(slot, r) || r.sequence != sequence)
      return false;
    out = r;
    return true;
  }

  // The local consumer exported every record up to `sequence`. Those slots may
  // be reused. The cursor never moves backwards.
  bool consume(uint32_t sequence) {
    if (!online_ || sequence > last_) return false;
    if (sequence <= consumed_) return true;
    if (!file_->writeCursor(sequence)) { ++ioErrors_; return false; }
    uint32_t check = 0;
    if (!file_->readCursor(check) || check != sequence) { ++ioErrors_; return false; }
    consumed_ = sequence;
    return true;
  }

  size_t capacity() const { return slots_; }
  size_t stored() const { return stored_; }
  size_t corrupt() const { return corrupt_; }
  uint32_t ioErrors() const { return ioErrors_; }
  uint32_t lastSequence() const { return last_; }
  uint32_t consumed() const { return consumed_; }
  // Records not yet exported by the local consumer.
  size_t unconsumed() const {
    size_t n = 0;
    for (size_t i = 0; i < slots_; ++i) n += entries_[i].sequence > consumed_;
    return n;
  }
  uint32_t oldestRetained() const {
    uint32_t oldest = 0;
    for (size_t i = 0; i < slots_; ++i)
      if (entries_[i].sequence && (!oldest || entries_[i].sequence < oldest)) oldest = entries_[i].sequence;
    return oldest;
  }

 private:
  static bool empty(const uint8_t (&s)[kSlotBytes]) {
    for (uint8_t b : s) if (b) return false;
    return true;
  }
  struct Entry { uint64_t key; uint32_t crc; uint32_t sequence; };
  OutboxFile *file_ = nullptr;
  LockFn lock_ = nullptr, unlock_ = nullptr;
  void *guard_ = nullptr;
  bool online_ = false;
  size_t slots_ = 0, stored_ = 0, corrupt_ = 0;
  uint32_t last_ = 0, consumed_ = 0, ioErrors_ = 0;
  Entry entries_[kOutboxSlots] = {};
};

}} // namespace gw::adaptive
