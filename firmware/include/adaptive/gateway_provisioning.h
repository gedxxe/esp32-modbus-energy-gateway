// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Pre-write gate for the Gateway credential bundle that upstream
// tools/secure_provision.py writes as gateway-<id>.csv. Only a schema 3 role
// record (36 bytes) and a profile-bound AL08 Gateway record are accepted. The
// final authority is the vendored SecureLink::load, which the caller runs on an
// in-memory copy before anything is written to flash.
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "app/config_storage.h"
#include "app/secure_link.h"
#include "common/config/device_config.h"
#include "common/protocol/multiclient_protocol.h"
#include "lora_app_payload.h"
#include "core/bytes.h"

namespace gw { namespace adaptive {

constexpr char kNvsPartition[] = "alora_nvs";
constexpr char kConfigNamespace[] = "alora_v7cfg", kConfigKey[] = "device";
constexpr char kCredentialNamespace[] = "alora_sec", kCredentialKey[] = "v7";
constexpr char kSessionNamespace[] = "alora_ses", kSessionKey[] = "gateway";
constexpr size_t kGenerationBytes = 16, kPrivateKeyBytes = 32, kPairKeyBytes = 16;
constexpr size_t kRecordPrefix = 12 + kGenerationBytes;
constexpr size_t kMaxGatewayRecord = kRecordPrefix + kPrivateKeyBytes +
    adaptive_lora::multiclient::kPopulationLimit * kPairKeyBytes + adaptive_lora::kNetworkProfileDigestBytes;
constexpr size_t kMaxProvisioningCsv = 8192;

static_assert(kGenerationBytes == adaptive_lora::secure::epochBytes && kPrivateKeyBytes == adaptive_lora::secure::privateKeyBytes &&
              kPairKeyBytes == adaptive_lora::secure::keyBytes, "Gateway record layout follows SecureLink");

inline size_t gatewayRecordSize(uint16_t clients) {
  return kRecordPrefix + kPrivateKeyBytes + size_t(clients) * kPairKeyBytes + adaptive_lora::kNetworkProfileDigestBytes;
}

struct GatewayBundle {
  uint8_t device[adaptive_lora::kConfigBlobSize] = {};
  uint8_t record[kMaxGatewayRecord] = {};
  size_t recordSize = 0;
  bool hasFloor = false;
  uint32_t floor = 0;  // Last Gateway session already used (ADR-071).
  adaptive_lora::DeviceConfig config{};
  uint16_t clients = 0;
};

namespace detail {
inline int hexValue(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}
// Decodes `value` (exact hex, even length) into out. Returns bytes or 0.
inline size_t hex(const char *value, size_t length, uint8_t *out, size_t capacity) {
  if (!length || length % 2 || length / 2 > capacity) return 0;
  for (size_t i = 0; i < length / 2; ++i) {
    const int hi = hexValue(value[2 * i]), lo = hexValue(value[2 * i + 1]);
    if (hi < 0 || lo < 0) return 0;
    out[i] = uint8_t(hi << 4 | lo);
  }
  return length / 2;
}
inline bool starts(const char *line, size_t length, const char *prefix, size_t &skip) {
  skip = strlen(prefix);
  return length >= skip && !memcmp(line, prefix, skip);
}
} // namespace detail

inline const char *validateGatewayBundle(GatewayBundle &b) {
  using namespace adaptive_lora;
  if (b.hasFloor && b.floor == UINT32_MAX) return "provisioning_session_floor_exhausted";
  if (const char *error = decodeConfig(b.device, sizeof(b.device), b.config)) return error;
  const DeviceConfig &c = b.config;
  if (c.role != DeviceRole::GATEWAY) return "gateway_requires_gateway_role";
  if (c.payloadCeiling != fort::lora_app::PAYLOAD_CEILING) return "gateway_payload_ceiling_must_be_32";
  if (b.recordSize < kRecordPrefix || memcmp(b.record, "AL08", 4)) return "gateway_requires_al08_credential";
  if (b.record[4] != uint8_t(DeviceRole::GATEWAY)) return "credential_role_not_gateway";
  b.clients = b.record[11];
  if (!b.clients || b.clients > multiclient::kPopulationLimit) return "security_invalid_registry";
  if (b.recordSize != gatewayRecordSize(b.clients)) return "security_invalid_length";
  const auto id16 = [&](size_t at) { return uint16_t(b.record[at] | b.record[at + 1] << 8); };
  if (id16(5) != c.networkId || id16(7) != c.gatewayId || id16(9) != c.nodeId) return "credential_identity_mismatch";
  uint8_t digest[kNetworkProfileDigestBytes];
  if (!networkProfileDigest(c, digest) || memcmp(digest, b.record + b.recordSize - sizeof(digest), sizeof(digest)))
    return "security_profile_mismatch";
  const auto *profile = regulatory::find(c.site.profile);
  if (!profile) return "rf_profile_missing";
  return multiclient::scheduleFeasibility(regulatory::accessRules(*profile, true),
      regulatory::accessRules(*profile, false), b.clients, c.payloadCeiling).reason;
}

// Parses the CSV text. nullptr means structurally valid; the bundle is filled.
inline const char *parseGatewayCsv(const char *text, size_t size, GatewayBundle &out) {
  if (!text || !size) return "provisioning_empty";
  if (size > kMaxProvisioningCsv) return "provisioning_too_large";
  GatewayBundle b;
  struct WipeBundle {
    GatewayBundle &bundle;
    ~WipeBundle() { wipe(&bundle, sizeof(bundle)); }
  } wipeBundle{b};
  enum { NONE, CONFIG, CREDENTIAL, SESSION, OTHER } ns = NONE;
  bool device = false, record = false, header = false;
  size_t start = 0;
  while (start < size) {
    size_t end = start;
    while (end < size && text[end] != '\n') ++end;
    size_t length = end - start;
    const char *line = text + start;
    if (length && line[length - 1] == '\r') --length;
    start = end + 1;
    if (!length) continue;
    size_t skip = 0;
    if (!header) {
      if (length != 23 || memcmp(line, "key,type,encoding,value", 23)) return "provisioning_header";
      header = true;
      continue;
    }
    if (detail::starts(line, length, "alora_v7cfg,namespace,,", skip) && skip == length) { ns = CONFIG; continue; }
    if (detail::starts(line, length, "alora_sec,namespace,,", skip) && skip == length) { ns = CREDENTIAL; continue; }
    if (detail::starts(line, length, "alora_ses,namespace,,", skip) && skip == length) { ns = SESSION; continue; }
    if (length > 11 && !memcmp(line + length - 11, ",namespace,", 10)) { ns = OTHER; continue; }
    if (ns == CONFIG && detail::starts(line, length, "device,data,hex2bin,", skip)) {
      if (device) return "provisioning_duplicate_device";
      if (detail::hex(line + skip, length - skip, b.device, sizeof(b.device)) != sizeof(b.device))
        return "provisioning_requires_schema3_device";
      device = true;
    } else if (ns == CREDENTIAL && detail::starts(line, length, "v7,data,hex2bin,", skip)) {
      if (record) return "provisioning_duplicate_record";
      b.recordSize = detail::hex(line + skip, length - skip, b.record, sizeof(b.record));
      if (!b.recordSize) return "provisioning_record_format";
      record = true;
    } else if (ns == SESSION && detail::starts(line, length, "gateway,data,hex2bin,", skip)) {
      uint8_t floor[4];
      if (b.hasFloor || detail::hex(line + skip, length - skip, floor, sizeof(floor)) != 4)
        return "provisioning_session_floor";
      b.hasFloor = true;
      b.floor = uint32_t(floor[0]) | uint32_t(floor[1]) << 8 | uint32_t(floor[2]) << 16 | uint32_t(floor[3]) << 24;
    } else {
      return "provisioning_unexpected_entry";
    }
  }
  if (!device || !record) return "provisioning_incomplete";
  if (const char *error = validateGatewayBundle(b)) return error;
  out = b;
  return nullptr;
}

// Read-only ConfigStorage over a parsed bundle, so SecureLink::load can be the
// final check before anything reaches NVS. Session reads report "absent".
class BundleStorage final : public adaptive_lora::ConfigStorage {
 public:
  explicit BundleStorage(const GatewayBundle &b) : b_(b) {}
  bool begin(const char *name, bool readOnly) override {
    if (open_ || !readOnly) return false;
    if (!strcmp(name, kConfigNamespace)) open_ = 1;
    else if (!strcmp(name, kCredentialNamespace)) open_ = 2;
    else return false;
    return true;
  }
  size_t getBytesLength(const char *key) override {
    if (open_ == 1 && !strcmp(key, kConfigKey)) return sizeof(b_.device);
    if (open_ == 2 && !strcmp(key, kCredentialKey)) return b_.recordSize;
    return 0;
  }
  size_t getBytes(const char *key, void *bytes, size_t capacity) override {
    const size_t n = getBytesLength(key);
    if (!n || !bytes || capacity < n) return 0;
    memcpy(bytes, open_ == 1 ? b_.device : b_.record, n);
    return n;
  }
  size_t putBytes(const char *, const void *, size_t) override { return 0; }
  void end() override { open_ = 0; }

 private:
  const GatewayBundle &b_;
  uint8_t open_ = 0;
};

}} // namespace gw::adaptive
