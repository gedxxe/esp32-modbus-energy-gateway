// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "common/config/device_config.h"
#include "common/protocol/frame_codec.h"
#include "common/radio/radio_transport.h"

namespace adaptive_lora {
// One queued line, including its newline and terminator. The widest
// adaptive V3_LINK_SAMPLE line is 528 characters with every field at its
// largest value. A longer line is counted as dropped, never cut.
constexpr size_t kLogLineBytes = 640;
constexpr size_t kLogQueueLines = 16;
// Largest single Serial.write, so one call cannot hold the loop for long.
constexpr size_t kLogWriteChunk = 128;
class SerialLogger {
public:
    void begin(const DeviceConfig& config) { config_ = config; }
    void event(const char* name, const char* result, const Frame* frame = nullptr,
               const RadioEvent* rx = nullptr, int16_t code = 0, uint32_t toa = 0, uint8_t sf = 0);
    void text(const char* line);
    void drain();
    bool empty() const { return count_ == 0; }
    uint32_t dropped() const { return dropped_; }
private:
    DeviceConfig config_{};
    char lines_[kLogQueueLines][kLogLineBytes]{};
    size_t head_ = 0;
    size_t tail_ = 0;
    size_t count_ = 0;
    size_t offset_ = 0;
    uint32_t dropped_ = 0;
};
}  // namespace adaptive_lora
