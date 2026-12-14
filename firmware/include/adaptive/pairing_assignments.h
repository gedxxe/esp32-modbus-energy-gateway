// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <memory>
#include <mbedtls/sha256.h>
#include "adaptive/pairing.h"

namespace gw::adaptive {

// Generation-bound operator inventory. The AL08 record remains the radio's
// authority. Removing a label/assignment is an inventory action.
struct PairingAssignments {
  static constexpr size_t kLabel = 25;  // At most 24 UTF-8 bytes plus NUL.
  static constexpr size_t kStart = 22, kSlot = 1 + kLabel + 3 * sizeof(uint32_t);
  static constexpr size_t kMaxSize = kStart + kSlot * adaptive_lora::multiclient::kPopulationLimit + 4;
  uint8_t bytes[kMaxSize]{};

  uint16_t capacity() const { return adaptive_lora::get16(bytes + 20); }
  static size_t sizeFor(uint16_t n) { return kStart + n * kSlot + 4; }
  size_t size() const { return sizeFor(capacity()); }
  const uint8_t *slot(uint16_t pos) const { return bytes + kStart + pos * kSlot; }
  uint8_t *slot(uint16_t pos) { return bytes + kStart + pos * kSlot; }
  bool assigned(uint16_t pos) const { return slot(pos)[0] == 1; }
  const char *label(uint16_t pos) const { return reinterpret_cast<const char *>(slot(pos) + 1); }
  uint32_t downloadedUtc(uint16_t pos) const { return adaptive_lora::get32(slot(pos) + 1 + kLabel); }
  uint32_t downloadedUptime(uint16_t pos) const { return adaptive_lora::get32(slot(pos) + 5 + kLabel); }
  uint32_t downloadedBoot(uint16_t pos) const { return adaptive_lora::get32(slot(pos) + 9 + kLabel); }

  void seal() { adaptive_lora::put32(bytes + size() - 4, gw::crc32(bytes, size() - 4)); }
  void start(const GatewayBundle &b) {
    memset(bytes, 0, sizeof(bytes));
    memcpy(bytes, "PA01", 4);
    memcpy(bytes + 4, b.record + 12, kGenerationBytes);
    adaptive_lora::put16(bytes + 20, b.clients);
    seal();
  }
  bool matches(const GatewayBundle &b) const {
    return capacity() == b.clients && !memcmp(bytes + 4, b.record + 12, kGenerationBytes);
  }
  uint32_t generationTag() const {
    uint8_t digest[32];
    if (mbedtls_sha256(bytes + 4, kGenerationBytes, digest, 0)) return 0;
    return uint32_t(digest[0]) << 24 | uint32_t(digest[1]) << 16 | uint32_t(digest[2]) << 8 | digest[3];
  }
  bool valid(size_t stored) const {
    if (memcmp(bytes, "PA01", 4) || !capacity() || capacity() > adaptive_lora::multiclient::kPopulationLimit ||
        stored != size() ||
        adaptive_lora::get32(bytes + size() - 4) != gw::crc32(bytes, size() - 4)) return false;
    for (uint16_t i = 0; i < capacity(); ++i)
      if (slot(i)[0] > 1 || !memchr(label(i), 0, kLabel)) return false;
    return true;
  }
  uint16_t nextFree() const {
    for (uint16_t i = 0; i < capacity(); ++i)
      if (!assigned(i)) return i;
    return capacity();
  }
  uint16_t add(const char *name) {
    const uint16_t pos = nextFree();
    if (pos < capacity()) {
      slot(pos)[0] = 1;
      memcpy(slot(pos) + 1, name, strlen(name) + 1);  // Requested label is already bounded.
    }
    return pos;
  }
  void unassign(uint16_t pos) { memset(slot(pos), 0, kSlot); }
  void downloaded(uint16_t pos, uint32_t utc, uint32_t uptime, uint32_t boot) {
    adaptive_lora::put32(slot(pos) + 1 + kLabel, utc);
    adaptive_lora::put32(slot(pos) + 5 + kLabel, uptime);
    adaptive_lora::put32(slot(pos) + 9 + kLabel, boot);
  }
};

// A small enrollment marker is committed before changing the radio records.
// Until the first assignment, it represents an empty inventory.
struct PairingEnrollment {
  uint8_t bytes[4 + kGenerationBytes + 2 + 4]{};
  void start(const GatewayBundle &bundle) {
    memcpy(bytes, "PE01", 4);
    memcpy(bytes + 4, bundle.record + 12, kGenerationBytes);
    adaptive_lora::put16(bytes + 4 + kGenerationBytes, bundle.clients);
    adaptive_lora::put32(bytes + sizeof(bytes) - 4, gw::crc32(bytes, sizeof(bytes) - 4));
  }
  bool matches(const GatewayBundle &bundle) const {
    PairingEnrollment expected;
    expected.start(bundle);
    return !memcmp(bytes, expected.bytes, sizeof(bytes));
  }
};

struct PairingReply {
  uint32_t id = 0;
  const char *error = nullptr;
  std::unique_ptr<PairingAssignments> inventory;
  bool replacement = false;
  uint16_t position = 0;
  size_t csvSize = 0;
  char csv[kClientCsvBytes]{};
  ~PairingReply() { wipe(csv, sizeof(csv)); }
};

}  // namespace gw::adaptive
