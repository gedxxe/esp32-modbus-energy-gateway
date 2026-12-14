// SPDX-License-Identifier: GPL-3.0-only
#include "nvs_config_store.h"
#include <cstring>

namespace adaptive_lora {
namespace {
// The wire-v7 role record (ADR-053), in the alora_nvs partition (ADR-057).
constexpr char kConfigNamespace[] = "alora_v7cfg";
static_assert(sizeof(kConfigNamespace) <= 16, "NVS namespaces hold at most 15 characters");
}

const char* NvsConfigStore::load(DeviceConfig& config) {
    storedSchema_ = 0;
    if (!storage_.begin(kConfigNamespace, true)) return "nvs_missing_or_unreadable";
    uint8_t bytes[kConfigBlobSize]{};
    const size_t length = storage_.getBytesLength("device");
    if (length != kConfigBlobSize && length != kConfigBlobSizeV2 && length != kConfigBlobSizeV1) {
        storage_.end();
        return "nvs_missing_or_length";
    }
    const size_t read = storage_.getBytes("device", bytes, length);
    storage_.end();
    if (read != length) return "nvs_read_failed";
    uint16_t schema = 0;
    const char* error = decodeConfig(bytes, length, config, &schema);
    // A record without a regional profile still reports its schema.
    if (!error || rfProfileMissing(error)) storedSchema_ = schema;
    return error;
}
const char* NvsConfigStore::save(const DeviceConfig& config) {
    if (const char* error = validateConfig(config)) return error;
    uint8_t bytes[kConfigBlobSize]{};
    if (!encodeConfig(config, bytes, sizeof(bytes))) return "config_encode_failed";
    if (!storage_.begin(kConfigNamespace, false)) return "nvs_open_failed";
    // Keep the complete config in one blob; successful save also requires readback.
    const size_t written = storage_.putBytes("device", bytes, sizeof(bytes));
    storage_.end();
    if (written != sizeof(bytes)) return "nvs_write_failed";
    DeviceConfig verified;
    if (const char* error = load(verified)) return error;
    // The readback must be the schema 3 record just written, byte for byte.
    uint8_t readback[kConfigBlobSize]{};
    if (storedSchema_ != kConfigSchema || !encodeConfig(verified, readback, sizeof(readback)) ||
        std::memcmp(bytes, readback, sizeof(bytes)))
        return "nvs_verify_failed";
    return nullptr;
}
}  // namespace adaptive_lora
