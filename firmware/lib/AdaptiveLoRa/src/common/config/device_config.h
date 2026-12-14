// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <cstddef>
#include <cstdint>
#include "project_config.h"
#include "radio_config.h"
#include "regional_profiles.h"

namespace adaptive_lora {
enum class DeviceRole : uint8_t { UNSET = 0, GATEWAY = 1, CLIENT = 2 };
// Where a Client's samples come from: the application through
// submitPayload, or a fixed-size synthetic bench sample on the report
// interval. A Gateway ignores the field.
enum class Workload : uint8_t { APPLICATION = 0, SYNTHETIC = 1 };
constexpr Workload kDefaultWorkload = kSecureAutoSample ? Workload::SYNTHETIC : Workload::APPLICATION;

// The provisioned role record (docs/en/CONFIGURATION.md). Every field is
// read once at boot and validated before the radio starts.
struct DeviceConfig {
    uint16_t schema = kConfigSchema;
    DeviceRole role = DeviceRole::UNSET;
    uint16_t networkId = 1;
    uint16_t nodeId = 2;
    uint16_t gatewayId = 1;
    uint32_t helloIntervalMs = kDefaultHelloIntervalMs;  // Synthetic report interval, ms.
    phy::RfSettings rf{};                                // Channel centre, kHz, and TX power, dBm.
    uint8_t payloadCeiling = kDefaultPayloadCeiling;     // DATA bytes per registry position.
    Workload workload = kDefaultWorkload;
    regulatory::Installation site{};                     // Regional profile, antenna and feeder.
};
const char* roleName(DeviceRole role);
const char* workloadName(Workload workload);
const char* regionalProfileName(regulatory::ProfileId profile);
// nullptr means valid. The last rules are the regional RF profile checks
// of checkRfCompliance, so a valid record may transmit on this board.
const char* validateConfig(const DeviceConfig& config);
// A record that is valid except that it names no regional RF profile.
constexpr char kRfProfileMissing[] = "rf_profile_missing";
// Schema 3 record, and the schema 2 and 1 records that the decoder still reads.
constexpr size_t kConfigBlobSize = 36;
constexpr size_t kConfigBlobSizeV2 = 32;
constexpr size_t kConfigBlobSizeV1 = 24;
bool encodeConfig(const DeviceConfig& config, uint8_t* bytes, size_t capacity);
// A schema 1 or 2 record decodes with the defaults for the fields it lacks
// and no regional RF profile. Such a record, or any record whose only fault
// is the missing profile, returns kRfProfileMissing and still fills config
// and storedSchema, so the console can stage the profile. Every other error
// leaves both untouched. storedSchema receives the schema of the stored bytes.
const char* decodeConfig(const uint8_t* bytes, size_t length, DeviceConfig& config,
                         uint16_t* storedSchema = nullptr);
bool rfProfileMissing(const char* error);
}  // namespace adaptive_lora
