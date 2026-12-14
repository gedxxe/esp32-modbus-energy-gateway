// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "common/config/device_config.h"
#include "config_storage.h"
namespace adaptive_lora {
class NvsConfigStore {
public:
    explicit NvsConfigStore(ConfigStorage& storage) : storage_(storage) {}
    const char* load(DeviceConfig& config);
    // Writes a schema 3 record and verifies it by reading it back.
    const char* save(const DeviceConfig& config);
    // Schema of the record that the last load read, or 0. It is also set when
    // the only fault is a missing regional RF profile.
    uint16_t storedSchema() const { return storedSchema_; }
private:
    ConfigStorage& storage_;
    uint16_t storedSchema_ = 0;
};
}
