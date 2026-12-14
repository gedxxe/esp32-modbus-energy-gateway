// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <algorithm>
#include "adaptive/gateway_provisioning.h"
#include "board_profile.h"
#include "core/bytes.h"

namespace gw::adaptive {

struct PairingSettings {
  uint32_t frequency = 922000;
  uint16_t network = 0;  // Auto-generate when omitted.
  uint16_t capacity = 8;
  int16_t antenna = 30;
  uint16_t feeder = 3;
  int8_t power = 10;
  adaptive_lora::regulatory::ProfileId profile = adaptive_lora::regulatory::ProfileId::ID_920_923;
  bool filter = false;
};

constexpr uint16_t kWizardGateway = 1;
constexpr size_t kClientRecord = kRecordPrefix + adaptive_lora::secure::publicKeyBytes +
    kPairKeyBytes + adaptive_lora::kNetworkProfileDigestBytes;
constexpr char kCsvHeader[] = "key,type,encoding,value\r\nalora_v7cfg,namespace,,\r\ndevice,data,hex2bin,";
constexpr char kCsvCredential[] = "\r\nalora_sec,namespace,,\r\nv7,data,hex2bin,";
constexpr size_t kCsvPrefixBytes = sizeof(kCsvHeader) + sizeof(kCsvCredential) + 1;  // Final CRLF + NUL.
constexpr size_t kGatewayCsvBytes = kCsvPrefixBytes + 2 * (adaptive_lora::kConfigBlobSize + kMaxGatewayRecord);
constexpr size_t kClientCsvBytes = kCsvPrefixBytes + 2 * (adaptive_lora::kConfigBlobSize + kClientRecord);

struct SecretGuard {
  void *data;
  size_t size;
  ~SecretGuard() { wipe(data, size); }
};

inline const char *capacityError(const adaptive_lora::regulatory::Profile &p, uint16_t count) {
  using namespace adaptive_lora;
  if (!count || count > multiclient::kPopulationLimit) return "security_invalid_registry";
  return multiclient::scheduleFeasibility(regulatory::accessRules(p, true), regulatory::accessRules(p, false),
                                         count, fort::lora_app::PAYLOAD_CEILING).reason;
}

inline const char *replacementError(bool existing, bool confirmed) {
  return existing && !confirmed ? "type_CONFIRM_to_replace_network" : nullptr;
}

inline const char *wizardConfig(const PairingSettings &s, adaptive_lora::DeviceConfig &c) {
  using namespace adaptive_lora;
  const auto *profile = regulatory::find(s.profile);
  if (!profile) return "rf_profile_missing";
  c.role = DeviceRole::GATEWAY;
  c.workload = Workload::APPLICATION;
  c.nodeId = c.gatewayId = kWizardGateway;
  c.networkId = s.network ? s.network : 1;
  c.helloIntervalMs = 3000;
  c.payloadCeiling = fort::lora_app::PAYLOAD_CEILING;
  c.rf.frequencyKhz = s.frequency;
  c.rf.txPowerDbm = s.power;
  c.site = {s.profile, profile->revision, s.antenna, s.feeder, s.filter};
  if (const char *error = validateConfig(c)) return error;
  c.role = DeviceRole::CLIENT;
  c.nodeId = kWizardGateway + 1;
  const char *error = validateConfig(c);
  c.role = DeviceRole::GATEWAY;
  c.nodeId = kWizardGateway;
  return error ? error : capacityError(*profile, s.capacity);
}

inline bool derivePublicKey(const uint8_t *scalar, adaptive_lora::secure::Entropy random, void *ctx,
                            uint8_t *publicKey) {
  using namespace adaptive_lora;
  mbedtls_ecp_group group;
  mbedtls_ecp_point q;
  mbedtls_mpi d;
  mbedtls_ecp_group_init(&group);
  mbedtls_ecp_point_init(&q);
  mbedtls_mpi_init(&d);
  size_t written = 0;
  const bool valid = !mbedtls_ecp_group_load(&group, MBEDTLS_ECP_DP_SECP256R1) &&
      !mbedtls_mpi_read_binary(&d, scalar, kPrivateKeyBytes) &&
      !mbedtls_ecp_check_privkey(&group, &d) &&
      !mbedtls_ecp_mul(&group, &q, &d, &group.G, random, ctx) &&
      !mbedtls_ecp_point_write_binary(&group, &q, MBEDTLS_ECP_PF_UNCOMPRESSED, &written,
                                      publicKey, secure::publicKeyBytes) &&
      written == secure::publicKeyBytes;
  mbedtls_mpi_free(&d);
  mbedtls_ecp_point_free(&q);
  mbedtls_ecp_group_free(&group);
  return valid;
}

// Entropy is injectable for format tests. On-device callers use a DRBG seeded
// exclusively from the hardware RNG. The scalar is sampled without reduction.
inline const char *generateGateway(const PairingSettings &s, adaptive_lora::secure::Entropy random, void *ctx,
                                   GatewayBundle &out) {
  using namespace adaptive_lora;
  if (const char *error = wizardConfig(s, out.config)) return error;
  if (!s.network) {
    uint8_t bytes[2];
    out.config.networkId = 0;
    for (unsigned attempt = 0; attempt < 4 && !out.config.networkId; ++attempt) {
      if (random(ctx, bytes, sizeof(bytes))) return "pairing_entropy_failed";
      out.config.networkId = adaptive_lora::get16(bytes);
    }
    if (!out.config.networkId) return "pairing_entropy_failed";
  }
  uint8_t *scalar = out.record + kRecordPrefix;
  if (random(ctx, scalar, kPrivateKeyBytes)) return "pairing_entropy_failed";
  const uint8_t zero[kGenerationBytes]{};
  if (random(ctx, out.record + 12, kGenerationBytes) || secure::equal(out.record + 12, zero, sizeof(zero)))
    return "pairing_entropy_failed";
  uint8_t *pairs = scalar + kPrivateKeyBytes;
  for (uint16_t i = 0; i < s.capacity; ++i) {
    uint8_t *pair = pairs + i * kPairKeyBytes;
    if (random(ctx, pair, kPairKeyBytes) || secure::equal(pair, zero, sizeof(zero)))
      return "pairing_entropy_failed";
    for (uint16_t j = 0; j < i; ++j)
      if (secure::equal(pair, pairs + j * kPairKeyBytes, kPairKeyBytes)) return "security_duplicate_key";
  }
  uint8_t publicKey[secure::publicKeyBytes];
  if (!derivePublicKey(scalar, random, ctx, publicKey)) return "pairing_keygen_failed";
  memcpy(out.record, "AL08", 4);
  out.record[4] = uint8_t(DeviceRole::GATEWAY);
  adaptive_lora::put16(out.record + 5, out.config.networkId);
  adaptive_lora::put16(out.record + 7, out.config.gatewayId);
  adaptive_lora::put16(out.record + 9, out.config.nodeId);
  out.record[11] = uint8_t(s.capacity);
  out.clients = s.capacity;
  out.recordSize = gatewayRecordSize(s.capacity);
  uint8_t digest[kNetworkProfileDigestBytes];
  if (!networkProfileDigest(out.config, digest) || !encodeConfig(out.config, out.device, sizeof(out.device)))
    return "pairing_encoding_failed";
  memcpy(out.record + out.recordSize - sizeof(digest), digest, sizeof(digest));
  return nullptr;
}

// csv.writer's default dialect uses CRLF (including the final row).
inline size_t writeBoardCsv(char *out, const uint8_t *device, const uint8_t *record, size_t recordSize) {
  char *p = out;
  const auto append = [&p](const char *s) { while (*s) *p++ = *s++; };
  const auto hex = [&p](const uint8_t *data, size_t n) {
    constexpr char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < n; ++i) {
      *p++ = digits[data[i] >> 4];
      *p++ = digits[data[i] & 15];
    }
  };
  append(kCsvHeader);
  hex(device, adaptive_lora::kConfigBlobSize);
  append(kCsvCredential);
  hex(record, recordSize);
  append("\r\n");
  *p = 0;
  return size_t(p - out);
}

inline const char *clientCsv(const GatewayBundle &b, uint16_t pos, adaptive_lora::secure::Entropy random, void *ctx,
                            char (&csv)[kClientCsvBytes], size_t &size) {
  using namespace adaptive_lora;
  if (pos >= b.clients || b.config.gatewayId != kWizardGateway) return "pairing_unknown_position";
  DeviceConfig c = b.config;
  c.role = DeviceRole::CLIENT;
  c.nodeId = uint16_t(kWizardGateway + 1 + pos);
  if (const char *error = validateConfig(c)) return error;
  uint8_t device[kConfigBlobSize], record[kClientRecord];
  SecretGuard guard{record, sizeof(record)};
  memcpy(record, b.record, kRecordPrefix);
  record[4] = uint8_t(c.role);
  adaptive_lora::put16(record + 9, c.nodeId);
  const bool valid = derivePublicKey(b.record + kRecordPrefix, random, ctx, record + kRecordPrefix);
  if (!valid || !encodeConfig(c, device, sizeof(device))) return "pairing_public_key_failed";
  memcpy(record + kRecordPrefix + secure::publicKeyBytes,
         b.record + kRecordPrefix + kPrivateKeyBytes + pos * kPairKeyBytes, kPairKeyBytes);
  memcpy(record + sizeof(record) - kNetworkProfileDigestBytes,
         b.record + b.recordSize - kNetworkProfileDigestBytes, kNetworkProfileDigestBytes);
  size = writeBoardCsv(csv, device, record, sizeof(record));
  return nullptr;
}

}  // namespace gw::adaptive
