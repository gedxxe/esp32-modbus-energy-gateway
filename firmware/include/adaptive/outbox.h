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
// CRC, sequence position or application bytes are invalid remain reserved
// inside the active range until explicitly retired.
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "lora_app_payload.h"

namespace gw { namespace adaptive {

constexpr size_t kSlotBytes = 64;
constexpr size_t kOutboxSlots = 2048;
constexpr size_t kRecordBytes = fort::lora_app::MAX_BYTES;
constexpr uint8_t kSlotVersion = 2;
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
  uint32_t identityTag = 0; // Last reported website device fingerprint at admission.
  uint8_t length = 0;
  uint8_t bytes[kRecordBytes] = {};
};

// Slot layout, little endian:
//  0 'G' 'W' version length | 4 sequence | 8 client | 10 generation | 14 session
// 18 uptimeS | 22 payload[32] | 54 identity tag | 58 crc32(0..57) | 62 two zero bytes
// Version 1 has CRC at 54 and zero padding starting at 58.
inline void encodeSlot(const StoredRecord &r, uint8_t (&s)[kSlotBytes]) {
  memset(s, 0, sizeof(s));
  s[0] = 'G'; s[1] = 'W'; s[2] = kSlotVersion; s[3] = r.length;
  put32(s + 4, r.sequence); put16(s + 8, r.client); put32(s + 10, r.generation);
  put32(s + 14, r.session); put32(s + 18, r.uptimeS);
  memcpy(s + 22, r.bytes, r.length <= kRecordBytes ? r.length : 0);
  put32(s + 54, r.identityTag);
  put32(s + 58, crc32(s, 58));
}

// Validates framing and CRC; the caller still decodes the application bytes.
inline bool decodeSlot(const uint8_t (&s)[kSlotBytes], StoredRecord &out) {
  if (s[0] != 'G' || s[1] != 'W' || (s[2] != 1 && s[2] != kSlotVersion) ||
      !s[3] || s[3] > kRecordBytes) return false;
  const size_t crcOffset = s[2] == 1 ? 54 : 58;
  if (get32(s + crcOffset) != crc32(s, crcOffset)) return false;
  for (size_t i = crcOffset + 4; i < kSlotBytes; ++i) if (s[i]) return false;
  for (size_t i = 22 + s[3]; i < 54; ++i) if (s[i]) return false;
  StoredRecord r;
  r.length = s[3]; r.sequence = get32(s + 4); r.client = get16(s + 8); r.generation = get32(s + 10);
  r.session = get32(s + 14); r.uptimeS = get32(s + 18);
  r.identityTag = s[2] == 1 ? 0 : get32(s + 54);
  memcpy(r.bytes, s + 22, r.length);
  if (!r.sequence || !r.client) return false;
  out = r;
  return true;
}

// Storage backend. Implementations must make write() durable before it
// returns (flush) and keep the cursor update atomic (write temp + rename).
enum class FileStatus : uint8_t { Missing, Present, Error };

class OutboxFile {
 public:
  virtual ~OutboxFile() = default;
  virtual FileStatus open(size_t &size) = 0;
  // Creates a zero-filled file of exactly `bytes`.
  virtual bool create(size_t bytes) = 0;
  // Deletes a ring whose creation was interrupted: Missing when it is gone,
  // Error after a failed access. Present: refused, because a metadata file
  // exists. Backends without this step keep the size error.
  virtual FileStatus removeUnused() { return FileStatus::Present; }
  virtual bool read(size_t offset, uint8_t *bytes, size_t length) = 0;
  virtual bool write(size_t offset, const uint8_t *bytes, size_t length) = 0;
  virtual FileStatus readCursor(uint32_t &value) = 0;
  virtual bool writeCursor(uint32_t value) = 0;
  // Independent metadata keeps retirement and explicit retagging from
  // rewriting the radio-acknowledged payload.
  virtual bool readState(size_t index, uint8_t *bytes, size_t length) = 0;
  virtual bool writeState(size_t index, const uint8_t *bytes, size_t length) = 0;
  virtual FileStatus readLast(uint32_t &value) = 0;
  virtual bool writeLast(uint32_t value) = 0;
  // Replaces both files by verified copies of themselves, see copyUnits(). One
  // bit for each slot and each state row that has to be readable. On failure
  // the present files stay as they are.
  virtual bool renew(const uint8_t *, const uint8_t *) { return false; }
};

constexpr size_t kOutboxStateBytes = 16;
enum class SlotRead : uint8_t { Valid, Damaged, IoError };
enum class Retired : uint8_t { None, Accepted, Rejected, Discarded, Lost };
struct SlotState {
  uint32_t attachment = 0;
  Retired retired = Retired::None;
  uint8_t failedReads = 0;
  bool failedOnTwoBoots = false;
  bool profileMismatch = false;
};

enum class Lookup : uint8_t { NONE, SAME, CONFLICT, OFFLINE };
enum class Admit : uint8_t { STORED, ALREADY, CONFLICT, FULL, INVALID, IO_ERROR, OFFLINE, NOT_ADMITTED };
inline const char *admitName(Admit a) {
  switch (a) {
    case Admit::STORED: return "stored";
    case Admit::ALREADY: return "already_stored";
    case Admit::CONFLICT: return "conflict";
    case Admit::FULL: return "outbox_full";
    case Admit::NOT_ADMITTED: return "quota_not_admitted";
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
    file_ = nullptr; online_ = rowFailed_ = false; stored_ = corrupt_ = 0; last_ = 0; consumed_ = 0;
    unfinished_ = Unfinished::No;
    slots_ = slots > kOutboxSlots ? kOutboxSlots : slots;
    if (!slots_) return "outbox_capacity";
    memset(entries_, 0, sizeof(entries_));
    memset(present_, 0, sizeof(present_));
    memset(verified_, 0, sizeof(verified_));
    memset(failedThisBoot_, 0, sizeof(failedThisBoot_));
    memset(retired_, 0, sizeof(retired_));
    const size_t bytes = slots_ * kSlotBytes;
    size_t size = 0;
    const FileStatus opened = file.open(size);
    if (opened == FileStatus::Error) return "outbox_open_failed";
    const FileStatus cursor = file.readCursor(consumed_);
    const FileStatus last = file.readLast(last_);
    if (cursor == FileStatus::Error || last == FileStatus::Error) return "outbox_cursor_unreadable";
    if (opened == FileStatus::Missing) {
      if (cursor != FileStatus::Missing || last != FileStatus::Missing) return "outbox_missing_with_sequence";
      if (!file.create(bytes) || file.open(size) != FileStatus::Present) return "outbox_create_failed";
    }
    if (size != bytes) {
      // Creation writes zeros and nothing is acknowledged before it has ended.
      // A short, empty ring without metadata therefore never held a record.
      if (size > bytes || cursor != FileStatus::Missing || last != FileStatus::Missing) return "outbox_size_mismatch";
      bool readable = true;
      if (!zeros(file, size, readable)) return readable ? "outbox_size_mismatch" : "outbox_read_failed";
      const FileStatus unused = file.removeUnused();
      if (unused != FileStatus::Missing)
        return unused == FileStatus::Present ? "outbox_size_mismatch" : "outbox_create_failed";
      if (!file.create(bytes) || file.open(size) != FileStatus::Present || size != bytes) return "outbox_create_failed";
    }
    if (consumed_ > last_) last_ = consumed_;  // Sequence numbers never move backwards.
    uint8_t slot[kSlotBytes];
    for (size_t i = 0; i < slots_; ++i) {
      if (!file.read(i * kSlotBytes, slot, sizeof(slot))) {
        ++ioErrors_;
        // A legacy ring has no high-water file. An unread slot may be newer
        // than every readable slot, so refuse appends until a full scan succeeds.
        if (last == FileStatus::Missing) return "outbox_read_failed";
        continue;
      }
      if (empty(slot)) continue;
      StoredRecord r;
      fort::lora_app::Record app;
      if (!decodeSlot(slot, r) || (r.sequence - 1) % slots_ != i ||
          !fort::lora_app::decode(r.bytes, r.length, app) || !durableKind(app.kind)) {
        ++corrupt_;
        continue;
      }
      raiseLast(r.sequence);
      // A slot that still holds an earlier lap lost its newer record.
      if (sequenceAt(i) == r.sequence) remember(i, r, app);
    }
    if (last_ - consumed_ > slots_) return "outbox_active_range_invalid";
    file_ = &file;
    online_ = true;
    SlotState state;
    for (uint32_t i = 1; i <= last_ - consumed_; ++i) readState(consumed_ + i, state);  // fills retired_
    return nullptr;
  }

  // Errors of begin() that a later attempt can clear: failed file access or a
  // creation that did not finish. Wrong sizes and ranges stay for the operator.
  static bool retryable(const char *error) {
    for (const char *e : {"outbox_open_failed", "outbox_cursor_unreadable", "outbox_read_failed", "outbox_create_failed"})
      if (!strcmp(error, e)) return true;
    return false;
  }
  bool online() const { return online_; }
  // Optional mutual exclusion around index mutation, for a reader on another
  // task (the radio worker's lookup). The flash write and readback run
  // outside it, so the lock is held only for the in-RAM update.
  using LockFn = void (*)(void *);
  void setGuard(LockFn lock, LockFn unlock, void *context) { lock_ = lock; unlock_ = unlock; guard_ = context; }
  Lookup lookup(uint64_t key, uint32_t crc, uint32_t identityTag = 0) const {
    for (size_t i = 0; i < slots_; ++i)
      if (flag(verified_, i) && entries_[i].key == key && entries_[i].tag == identityTag)
        return entries_[i].crc == crc ? Lookup::SAME : Lookup::CONFLICT;
    return Lookup::NONE;
  }

  // Stores one durable record and verifies it by reading it back.
  Admit admit(StoredRecord r) {
    if (!online_) return Admit::OFFLINE;
    fort::lora_app::Record app;
    if (!r.client || !r.length || r.length > kRecordBytes ||
        !fort::lora_app::decode(r.bytes, r.length, app) || !durableKind(app.kind)) return Admit::INVALID;
    const uint32_t before = last_;
    if (!finishAppend()) return Admit::IO_ERROR;
    const uint64_t key = recordKey(r.client, r.generation, app);
    const uint32_t crc = crc32(r.bytes, r.length);
    const Lookup found = lookup(key, crc, r.identityTag);
    if (found == Lookup::SAME)  // perhaps this record, finished just now
      return last_ != before && entries_[(last_ - 1) % slots_].key == key ? Admit::STORED : Admit::ALREADY;
    if (found == Lookup::CONFLICT) return Admit::CONFLICT;
    if (last_ == UINT32_MAX) return Admit::FULL;
    // Only records that still have to be sent count: finished ones behind a
    // record that cannot leave are not the node's fault. When most of the ring
    // is unsent, the rest is kept for nodes with few unsent records, so nodes
    // that cannot deliver do not shut out the others.
    size_t unsentNode = 0, unsentAll = 0;
    for (size_t i = 0; i < slots_; ++i) {
      if (!unsentAt(i)) continue;
      ++unsentAll;
      unsentNode += uint16_t(entries_[i].key >> 48) == r.client;
    }
    if (unsentNode >= slots_ / 2 || (unsentAll >= slots_ - slots_ / 8 * 2 && unsentNode >= slots_ / 64 + 1))
      return Admit::NOT_ADMITTED;
    // The last free slots serve relocate(): a full ring could not move the
    // record that keeps it full.
    if (last_ - consumed_ >= slots_ - slots_ / 256) return Admit::FULL;
    return append(r, app, SlotState{});
  }

  // Moves an unsent record of the active range to the end, so the finished
  // records behind it can be released. The copy keeps every field and the
  // state; only the append number is new. Each step is verified before the
  // next one, and the original is retired last: after a power loss at any
  // point the record is still there, at worst twice, and the website accepts
  // a repeated event. A copy left by such an interruption is used again.
  // `moved` receives the append number of the copy.
  Admit relocate(uint32_t sequence, uint32_t *moved = nullptr) {
    if (!online_) return Admit::OFFLINE;
    if (sequence <= consumed_ || sequence > last_) return Admit::INVALID;
    if (!finishAppend()) return Admit::IO_ERROR;
    SlotState state;
    StoredRecord r;
    fort::lora_app::Record app;
    if (!readState(sequence, state)) return Admit::IO_ERROR;
    if (state.retired != Retired::None || inspect(sequence, r) != SlotRead::Valid ||
        !fort::lora_app::decode(r.bytes, r.length, app)) return Admit::INVALID;
    uint32_t copy = copied(sequence, state);
    if (!copy) {
      SlotState fresh;
      fresh.attachment = state.attachment;
      fresh.profileMismatch = state.profileMismatch;
      const Admit result = append(r, app, fresh);
      if (result != Admit::STORED) return result;
      copy = last_;
    }
    if (moved) *moved = copy;
    state.retired = Retired::Discarded;
    return updateState(sequence, state) ? Admit::STORED : Admit::IO_ERROR;
  }
  // Worth moving only if the ring is running out and finished records wait
  // behind a record that cannot leave. One round moves every such record. It
  // starts late, and admit() stops blocked nodes at three quarters of the ring,
  // so each round releases many finished records: about six moves for each
  // delivered record in the worst case. A round for every 64 would need 28.
  bool crowdedByFinished() const {
    const size_t range = last_ - consumed_;
    return range >= slots_ - slots_ / 8 && range - unsent() >= slots_ / 32;
  }

 private:
  // The append number of an earlier copy, or 0.
  uint32_t copied(uint32_t sequence, const SlotState &state) {
    const Entry &from = entries_[(sequence - 1) % slots_];
    for (size_t i = 0; i < slots_; ++i) {
      const Entry &e = entries_[i];
      const uint32_t other = sequenceAt(i);
      StoredRecord r;
      SlotState s;
      if (other > sequence && unsentAt(i) && flag(verified_, i) && e.key == from.key && e.crc == from.crc &&
          e.tag == from.tag && inspect(other, r) == SlotRead::Valid && readState(other, s) &&
          s.retired == Retired::None && s.attachment == state.attachment &&
          s.profileMismatch == state.profileMismatch) return other;
    }
    return 0;
  }
  Admit append(StoredRecord r, const fort::lora_app::Record &app, const SlotState &state) {
    if (last_ == UINT32_MAX || last_ - consumed_ >= slots_) return Admit::FULL;
    r.sequence = last_ + 1;
    const size_t index = (r.sequence - 1) % slots_;
    uint8_t slot[kSlotBytes], check[kSlotBytes];
    // The state goes first, so the record never exists without it. A row that
    // an interrupted move left for this number is replaced.
    uint8_t row[kOutboxStateBytes];
    const bool plain = !state.attachment && !state.profileMismatch;
    if (!file_->readState(index, row, sizeof(row))) { ++ioErrors_; return Admit::IO_ERROR; }
    if ((!plain || get32(row) == r.sequence) && !writeRow(r.sequence, state)) return Admit::IO_ERROR;
    encodeSlot(r, slot);
    unfinished_ = Unfinished::Slot;
    // The old index entry stays valid until the new slot is verified; an
    // interrupted write leaves a corrupt slot that the next scan frees.
    if (!file_->write(index * kSlotBytes, slot, sizeof(slot)) ||
        !file_->read(index * kSlotBytes, check, sizeof(check)) || memcmp(slot, check, sizeof(slot))) {
      ++ioErrors_;
      return Admit::IO_ERROR;
    }
    unfinished_ = Unfinished::Number;
    return number(r, app) ? Admit::STORED : Admit::IO_ERROR;
  }
  // Last step of an append: the record in the verified slot counts from here on.
  bool number(const StoredRecord &r, const fort::lora_app::Record &app) {
    const size_t index = (r.sequence - 1) % slots_;
    uint32_t last = 0;
    if (!file_->writeLast(r.sequence) || file_->readLast(last) != FileStatus::Present || last != r.sequence) {
      ++ioErrors_;
      return false;
    }
    setFlag(failedThisBoot_, index, false);
    setFlag(retired_, index, false);
    if (lock_) lock_(guard_);
    last_ = r.sequence;
    remember(index, r, app);
    if (unlock_) unlock_(guard_);
    unfinished_ = Unfinished::No;
    return true;
  }
  // An append that failed after its slot was started can have left a complete
  // slot, and perhaps the new append number, in the flash. It is finished before
  // its number is used again. Otherwise a power loss could combine this slot
  // with the state row of the next record, or leave the number without a record.
  bool finishAppend() {
    if (unfinished_ == Unfinished::No) return true;
    const size_t at = last_ % slots_ * kSlotBytes;
    uint8_t slot[kSlotBytes], check[kSlotBytes];
    StoredRecord r;
    fort::lora_app::Record app;
    if (!file_->read(at, slot, sizeof(slot))) { ++ioErrors_; return false; }
    if (!decodeSlot(slot, r) || r.sequence != last_ + 1 || !fort::lora_app::decode(r.bytes, r.length, app)) {
      unfinished_ = Unfinished::No;  // no complete slot: the number is still free
      return true;
    }
    if (unfinished_ == Unfinished::Slot) {  // perhaps only the open file shows it
      if (!file_->write(at, slot, sizeof(slot)) || !file_->read(at, check, sizeof(check)) || memcmp(slot, check, sizeof(slot))) {
        ++ioErrors_;
        return false;
      }
      unfinished_ = Unfinished::Number;
    }
    return number(r, app);
  }

 public:
  static uint32_t contiguousRelease(uint32_t current, uint32_t sequence, Retired retired) {
    return retired != Retired::None && uint64_t(sequence) == uint64_t(current) + 1 ? sequence : current;
  }

  // Reads the record with this append number, if it is still retained.
  SlotRead inspect(uint32_t sequence, StoredRecord &out) {
    if (!online_ || !sequence || sequence > last_) return SlotRead::IoError;
    const size_t index = (sequence - 1) % slots_;
    const bool current = sequenceAt(index) == sequence;
    uint8_t slot[kSlotBytes];
    StoredRecord r;
    if (!file_->read(index * kSlotBytes, slot, sizeof(slot))) { ++ioErrors_; return SlotRead::IoError; }
    fort::lora_app::Record app;
    if (!decodeSlot(slot, r) || r.sequence != sequence ||
        !fort::lora_app::decode(r.bytes, r.length, app) || !durableKind(app.kind)) {
      if (current && flag(verified_, index)) {
        if (lock_) lock_(guard_);
        setFlag(verified_, index, false);
        if (unlock_) unlock_(guard_);
      }
      return SlotRead::Damaged;
    }
    // A slot missed by a transient read error during boot can recover without
    // a restart. The radio sees it only after this byte/CRC validation.
    if (current && !flag(verified_, index)) {
      if (lock_) lock_(guard_);
      remember(index, r, app);
      if (unlock_) unlock_(guard_);
    }
    out = r;
    return SlotRead::Valid;
  }

  bool read(uint32_t sequence, StoredRecord &out) { return inspect(sequence, out) == SlotRead::Valid; }

  bool readState(uint32_t sequence, SlotState &out) { return inspectState(sequence, out) == SlotRead::Valid; }
  SlotRead inspectState(uint32_t sequence, SlotState &out) {
    out = {};
    if (!online_ || sequence <= consumed_ || sequence > last_) return SlotRead::IoError;
    uint8_t row[kOutboxStateBytes];
    if (!file_->readState((sequence - 1) % slots_, row, sizeof(row))) { ++ioErrors_; return SlotRead::IoError; }
    if (empty(row)) return SlotRead::Valid;
    if (get32(row + 12) != crc32(row, 12) || row[8] > uint8_t(Retired::Lost) ||
        row[9] > 3 || row[10] > 1 || row[11] > 1) return SlotRead::Damaged;
    if (get32(row) == sequence) out = {get32(row + 4), Retired(row[8]), row[9], bool(row[10]), bool(row[11])};
    setFlag(retired_, (sequence - 1) % slots_, out.retired != Retired::None);
    return SlotRead::Valid;
  }
  // Call once per scan with the first damaged state row. The third report in a
  // row for the same record writes an empty row. The record is then sent again,
  // which the website accepts. A failed file access must not come here.
  bool noteDamagedState(uint32_t sequence) {
    if (badState_ != sequence) { badState_ = sequence; badStateReads_ = 0; }
    if (++badStateReads_ < 3) return false;
    badStateReads_ = 0;
    return updateState(sequence, {});
  }
  // Gives the first known identity of a node to its records that were stored
  // before the node had reported one. Same credential generation only; records
  // that the operator already attached stay as they are. `attached` counts the
  // changed records, also when a storage error ends the step early. The caller
  // never repeats the step after `true`, so a row that only the open file shows
  // after a failed write is written again. That commits all rows.
  bool attachUntagged(uint16_t client, uint32_t generation, uint32_t tag, uint32_t &attached) {
    attached = 0;
    if (!online_ || !tag) return online_;
    if (!finishAppend()) return false;
    for (size_t i = 0; i < slots_; ++i) {
      if (!unsentAt(i) || entries_[i].tag || uint16_t(entries_[i].key >> 48) != client) continue;
      const uint32_t sequence = sequenceAt(i);
      StoredRecord r;
      SlotState state;
      const SlotRead slot = inspect(sequence, r);
      if (slot == SlotRead::IoError || inspectState(sequence, state) == SlotRead::IoError) return false;
      if (slot != SlotRead::Valid || r.generation != generation || r.identityTag ||
          (state.attachment && !(rowFailed_ && state.attachment == tag)) || state.retired != Retired::None) continue;
      state.attachment = tag;
      if (!updateState(sequence, state)) return false;
      ++attached;
    }
    return true;
  }

  bool updateState(uint32_t sequence, const SlotState &state) {
    if (!online_ || sequence <= consumed_ || sequence > last_ || !writeRow(sequence, state)) return false;
    setFlag(retired_, (sequence - 1) % slots_, state.retired != Retired::None);
    if (!state.failedReads) setFlag(failedThisBoot_, (sequence - 1) % slots_, false);  // readable again
    return true;
  }

 private:
  bool writeRow(uint32_t sequence, const SlotState &state) {
    const size_t index = (sequence - 1) % slots_;
    uint8_t row[kOutboxStateBytes]{}, back[kOutboxStateBytes];
    put32(row, sequence);
    put32(row + 4, state.attachment);
    row[8] = uint8_t(state.retired);
    row[9] = state.failedReads;
    row[10] = state.failedOnTwoBoots;
    row[11] = state.profileMismatch;
    put32(row + 12, crc32(row, 12));
    const bool ok = file_->writeState(index, row, sizeof(row)) &&
        file_->readState(index, back, sizeof(back)) && !memcmp(row, back, sizeof(row));
    if (!ok) ++ioErrors_;
    rowFailed_ = !ok;
    return ok;
  }

 public:

  // A slot is lost after three failed reads on two boots, or within one boot
  // when it is still unreadable a day after the latest slot started to fail.
  static constexpr uint64_t kDamagedSeconds = 24 * 3600;
  bool noteDamaged(uint32_t sequence, SlotState &state, uint64_t now = 0) {
    const size_t index = (sequence - 1) % slots_;
    SlotState next = state;
    if (next.failedReads && !flag(failedThisBoot_, index)) next.failedOnTwoBoots = true;
    if (next.failedReads < 3) ++next.failedReads;
    const bool longFailed = flag(failedThisBoot_, index) && now >= damagedSince_ + kDamagedSeconds;
    if (next.failedReads == 3 && (next.failedOnTwoBoots || longFailed)) next.retired = Retired::Lost;
    if (next.failedReads == state.failedReads && next.failedOnTwoBoots == state.failedOnTwoBoots &&
        next.retired == state.retired) return true;
    if (!updateState(sequence, next)) return false;
    if (!flag(failedThisBoot_, index)) damagedSince_ = now;
    setFlag(failedThisBoot_, index, true);
    state = next;
    return true;
  }

  // The local consumer exported every record up to `sequence`. Those slots may
  // be reused. The cursor never moves backwards.
  bool consume(uint32_t sequence) {
    if (!online_ || sequence > last_) return false;
    if (sequence <= consumed_) return true;
    if (!file_->writeCursor(sequence)) { ++ioErrors_; return false; }
    uint32_t check = 0;
    if (file_->readCursor(check) != FileStatus::Present || check != sequence) { ++ioErrors_; return false; }
    consumed_ = sequence;
    return true;
  }

  // LittleFS keeps no checksum of the pointers between the blocks of a file.
  // One damaged pointer makes some slots unreadable, or most slots impossible
  // to write, for ever. A copy of the file has new pointers. So when accesses
  // still fail an hour after the first failure, both files are copied. Finished
  // records may be missing in the copy. If an unsent record or a state row of
  // the active range cannot be read, that file stays as it is. Call it
  // regularly. Returns a text for the operator after an attempt.
  static constexpr uint32_t kRenewSeconds = 3600;
  const char *renew(uint64_t now) {
    if (!online_) return nullptr;
    const bool failed = ioErrors_ != seenErrors_;
    seenErrors_ = ioErrors_;
    if (!failed) {
      if (now >= lastFailure_ + kRenewSeconds) failing_ = false;
      return nullptr;
    }
    lastFailure_ = now;
    if (!failing_) {
      failing_ = true;
      renewAt_ = now + kRenewSeconds;
    }
    if (now < renewAt_) return nullptr;
    renewAt_ = now + kRenewSeconds;
    Bits slots{}, rows{};
    for (uint32_t i = 0; i < last_ - consumed_; ++i) {
      const size_t index = (size_t(consumed_ % slots_) + i) % slots_;
      setFlag(rows, index, true);
      setFlag(slots, index, !flag(retired_, index));
    }
    // An interrupted append will be finished with the state row it already wrote.
    if (unfinished_ != Unfinished::No) setFlag(rows, last_ % slots_, true);
    if (!file_->renew(slots, rows)) return "Outbox storage keeps failing and could not be copied";
    failing_ = false;
    return "Outbox storage copied after repeated access errors";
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
    for (size_t i = 0; i < slots_; ++i) n += active(i);
    return n;
  }
  // Records of the active range that still have to be sent.
  size_t unsent() const {
    size_t n = 0;
    for (size_t i = 0; i < slots_; ++i) n += unsentAt(i);
    return n;
  }
  uint32_t oldestRetained() const {
    uint32_t oldest = 0;
    for (size_t i = 0; i < slots_; ++i)
      if (flag(present_, i) && (!oldest || sequenceAt(i) < oldest)) oldest = sequenceAt(i);
    return oldest;
  }

 private:
  using Bits = uint8_t[kOutboxSlots / 8];
  static bool flag(const Bits &bits, size_t index) { return bits[index / 8] & (1u << (index % 8)); }
  static void setFlag(Bits &bits, size_t index, bool value) {
    const uint8_t mask = uint8_t(1u << (index % 8));
    if (value) bits[index / 8] |= mask;
    else bits[index / 8] &= uint8_t(~mask);
  }
  // Appends are consecutive, so the newest number that maps to a slot follows
  // from last_. An entry is present only while its slot holds that number.
  // 0: the slot was never reached.
  uint32_t sequenceAt(size_t index) const {
    if (!last_) return 0;
    const uint32_t behind = uint32_t((size_t(last_ - 1) % slots_ + slots_ - index) % slots_);
    return last_ > behind ? last_ - behind : 0;
  }
  bool active(size_t index) const { return flag(present_, index) && sequenceAt(index) > consumed_; }
  bool unsentAt(size_t index) const { return active(index) && !flag(retired_, index); }
  void remember(size_t index, const StoredRecord &r, const fort::lora_app::Record &app) {
    if (!flag(present_, index)) ++stored_;
    entries_[index] = {recordKey(r.client, r.generation, app), crc32(r.bytes, r.length), r.identityTag};
    setFlag(present_, index, true);
    setFlag(verified_, index, true);
  }
  // Boot scan only: when a slot is newer than the known mark, the slots
  // between the two marks belong to a lap that was not read there.
  void raiseLast(uint32_t sequence) {
    if (sequence <= last_) return;
    const uint32_t steps = sequence - last_ < slots_ ? sequence - last_ : uint32_t(slots_);
    for (uint32_t i = 0; i < steps; ++i) {
      const size_t index = (sequence - 1 - i) % slots_;
      if (flag(present_, index)) --stored_;
      setFlag(present_, index, false);
      setFlag(verified_, index, false);
    }
    last_ = sequence;
  }
  static bool zeros(OutboxFile &file, size_t size, bool &readable) {
    uint8_t part[kSlotBytes];
    for (size_t at = 0; at < size; at += sizeof(part)) {
      memset(part, 0, sizeof(part));
      readable = file.read(at, part, size - at < sizeof(part) ? size - at : sizeof(part));
      if (!readable || !empty(part)) return false;
    }
    return true;
  }
  template <size_t N> static bool empty(const uint8_t (&s)[N]) {
    for (uint8_t b : s) if (b) return false;
    return true;
  }
  // 16 bytes per slot: this table is the largest static object of the image
  // and shares internal RAM with the TLS record buffers.
  struct Entry { uint64_t key; uint32_t crc, tag; };
  static_assert(sizeof(Entry) == 16, "outbox index entry");
  OutboxFile *file_ = nullptr;
  LockFn lock_ = nullptr, unlock_ = nullptr;
  void *guard_ = nullptr;
  bool online_ = false;
  bool rowFailed_ = false;  // the last state row is perhaps not in the flash
  enum class Unfinished : uint8_t { No, Slot, Number } unfinished_ = Unfinished::No;  // step at which the last append failed
  size_t slots_ = 0, stored_ = 0, corrupt_ = 0;
  uint32_t last_ = 0, consumed_ = 0, ioErrors_ = 0;
  uint32_t badState_ = 0;
  uint8_t badStateReads_ = 0;
  uint64_t damagedSince_ = 0;
  uint64_t lastFailure_ = 0, renewAt_ = 0;
  uint32_t seenErrors_ = 0;
  bool failing_ = false;
  Entry entries_[kOutboxSlots] = {};
  Bits present_{}, verified_{}, failedThisBoot_{};
  Bits retired_{};  // storage owner only; follows the state rows
};

}} // namespace gw::adaptive
