// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "flow_settings.h"

namespace fort { namespace flow_meter {
constexpr char PROFILE_KEY[] = "gas-turbine", PROFILE_NAME[] = "Gas turbine flow meter";
constexpr uint8_t WORD_COUNT = 12, TRACE_PROFILE = 254;
constexpr uint16_t ADDRESS = 0, RESPONSE_MS = 450;
constexpr uint32_t RETRY_MS = 5000;
constexpr uint8_t RETRY_FAILURES = 3;
constexpr float TOTAL_COMPONENT_SCALE = 100, TOTAL_HIGH_MAX = 10000000;

struct Sample {
    float temperature = 0, pressure = 0, actual = 0, standard = 0;
    double total = 0;
};

inline float decodeCDAB(const uint8_t *bytes) {
    const uint32_t bits = (uint32_t(bytes[2]) << 24) | (uint32_t(bytes[3]) << 16) |
                          (uint32_t(bytes[0]) << 8) | uint32_t(bytes[1]);
    float value;
    static_assert(sizeof(value) == sizeof(bits), "IEEE Float32 required");
    memcpy(&value, &bits, sizeof(value));
    return value;
}
inline float decodeOptional(const uint8_t *bytes, bool signedValue) {
    const float value = decodeCDAB(bytes);
    return isfinite(value) && (signedValue || value >= 0) ? value : float(NAN);
}
inline bool decodeSample(const uint8_t (&bytes)[WORD_COUNT * 2], Sample &sample) {
    Sample next;
    next.temperature = decodeOptional(bytes, true);
    next.pressure = decodeOptional(bytes + 4, false);
    next.actual = decodeOptional(bytes + 8, false);
    next.standard = decodeOptional(bytes + 12, false);
    const float high = decodeCDAB(bytes + 16), low = decodeCDAB(bytes + 20);
    if (!isfinite(high) || !isfinite(low) || high < 0 || high > TOTAL_HIGH_MAX ||
        floorf(high) != high || low < 0 || low >= TOTAL_COMPONENT_SCALE) return false;
    next.total = double(high) * TOTAL_COMPONENT_SCALE + double(low);
    sample = next;
    return true;
}

struct Live {
    Sample sample{};
    uint32_t receivedAt = 0, startedAt = 0, capturedUTC = 0;
    uint8_t failures = 0;
    bool attempted = false, accepted = false;

    bool due(uint32_t now, uint32_t pollMs = DEFAULT_POLL_MS) const {
        const uint32_t gap = failures >= RETRY_FAILURES && pollMs < RETRY_MS ? RETRY_MS : pollMs;
        return !attempted || uint32_t(now - startedAt) >= gap;
    }
    bool fresh(uint32_t now) const {
        return accepted && uint32_t(now - receivedAt) < FRESH_MS;
    }
    void accept(const Sample &next, uint32_t now, uint32_t start, uint32_t utc = 0) {
        sample = next;
        startedAt = start;
        receivedAt = now;
        capturedUTC = utc;
        attempted = accepted = true;
        failures = 0;
    }
    void reject(uint32_t start) {
        startedAt = start;
        attempted = true;
        accepted = false;
        capturedUTC = 0;
        if (failures < RETRY_FAILURES) ++failures;
    }
};
}} // namespace fort::flow_meter
