// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "settings_bank.h"
#include <math.h>

namespace fort { namespace flow_meter {

enum Source : uint8_t { POWER, FLOW };
enum Alarm : uint8_t { PRESSURE_LOW, PRESSURE_HIGH, FLOW_HIGH, LINK_LOST, ALARM_COUNT };
constexpr unsigned THRESHOLD_COUNT = LINK_LOST;
constexpr const char *ALARM_NAMES[] = {"pressure_low", "pressure_high", "flow_high", "link_lost"};

constexpr uint8_t DEFAULT_SLAVE = 1, DEFAULT_DEBOUNCE = 3, MAX_DEBOUNCE = 30;
constexpr uint32_t DEFAULT_BAUD = 9600, DEFAULT_POLL_MS = 1000, MAX_POLL_MS = 60000;
constexpr uint32_t DEFAULT_GAUGE_MAX = 50, GAUGE_MAX = 10000000;
constexpr uint32_t DEFAULT_ROLLOVER = 100000000, MAX_ROLLOVER = 1000000000;
constexpr uint32_t DEFAULT_LINK_LOST_MS = 10000, MAX_LINK_LOST_MS = 3600000;
constexpr uint32_t FRESH_MS = 3500;
constexpr float MAX_PRESSURE = 50000, MAX_ALARM_FLOW = 10000000;
constexpr float DEFAULT_LOW_PRESSURE = 0, DEFAULT_HIGH_PRESSURE = MAX_PRESSURE;
constexpr float DEFAULT_HIGH_FLOW = DEFAULT_GAUGE_MAX, DEFAULT_HYSTERESIS = 0;
constexpr uint8_t DEFAULT_ALARMS_ENABLED = 0;

struct Threshold { float value, hysteresis; };
struct AlarmSettings {
    uint8_t enabled = DEFAULT_ALARMS_ENABLED, debounce = DEFAULT_DEBOUNCE;
    uint32_t linkLostMs = DEFAULT_LINK_LOST_MS;
    Threshold thresholds[THRESHOLD_COUNT] = {
        {DEFAULT_LOW_PRESSURE, DEFAULT_HYSTERESIS}, {DEFAULT_HIGH_PRESSURE, DEFAULT_HYSTERESIS},
        {DEFAULT_HIGH_FLOW, DEFAULT_HYSTERESIS}
    };
};

struct Settings {
    Source source = POWER;
    uint8_t slave = DEFAULT_SLAVE;
    uint32_t gaugeMax = DEFAULT_GAUGE_MAX, baud = DEFAULT_BAUD, pollMs = DEFAULT_POLL_MS;
    uint32_t rollover = DEFAULT_ROLLOVER;
    AlarmSettings alarms{};
};

constexpr size_t SETTINGS_V1_BYTES = 6, SETTINGS_BYTES = 49;
constexpr char SETTINGS_A[] = "source2_a", SETTINGS_B[] = "source2_b";
constexpr char LEGACY_SETTINGS_A[] = "source_a", LEGACY_SETTINGS_B[] = "source_b";

inline bool valid(const Settings &s) {
    if ((s.source != POWER && s.source != FLOW) || s.slave < 1 || s.slave > 247 ||
        (s.baud != 1200 && s.baud != 2400 && s.baud != 4800 && s.baud != 9600) ||
        s.gaugeMax < 1 || s.gaugeMax > GAUGE_MAX || s.pollMs < DEFAULT_POLL_MS ||
        s.pollMs > MAX_POLL_MS || !s.rollover || s.rollover > MAX_ROLLOVER ||
        s.alarms.enabled >= (1u << ALARM_COUNT) || s.alarms.debounce < 1 ||
        s.alarms.debounce > MAX_DEBOUNCE || s.alarms.linkLostMs < FRESH_MS ||
        s.alarms.linkLostMs > MAX_LINK_LOST_MS) return false;
    for (unsigned i = 0; i < THRESHOLD_COUNT; ++i) {
        const auto &t = s.alarms.thresholds[i];
        const float max = i == FLOW_HIGH ? MAX_ALARM_FLOW : MAX_PRESSURE;
        const float maxHysteresis = i == PRESSURE_LOW ? max - t.value : t.value;
        if (!isfinite(t.value) || !isfinite(t.hysteresis) ||
            t.value < 0 || t.value > max || t.hysteresis < 0 || t.hysteresis > maxHysteresis)
            return false;
    }
    return true;
}

inline void putSetting(uint8_t *bytes, uint32_t value) {
    for (unsigned i = 0; i < 4; ++i) bytes[i] = uint8_t(value >> (8 * i));
}
inline uint32_t getSetting(const uint8_t *bytes) {
    uint32_t value = 0;
    for (unsigned i = 0; i < 4; ++i) value |= uint32_t(bytes[i]) << (8 * i);
    return value;
}
inline void putThreshold(uint8_t *bytes, float value) {
    static_assert(sizeof(float) == sizeof(uint32_t), "Expected IEEE Float32");
    uint32_t bits;
    memcpy(&bits, &value, sizeof(bits));
    putSetting(bytes, bits);
}
inline float getThreshold(const uint8_t *bytes) {
    const uint32_t bits = getSetting(bytes);
    float value;
    memcpy(&value, &bits, sizeof(value));
    return value;
}

// SettingsBank wraps the payload with a CRC and verified generation.
inline void encode(const Settings &s, uint8_t *bytes) {
    bytes[0] = 2;
    bytes[1] = uint8_t(s.source);
    putSetting(bytes + 2, s.gaugeMax);
    bytes[6] = s.slave;
    putSetting(bytes + 7, s.baud);
    putSetting(bytes + 11, s.pollMs);
    putSetting(bytes + 15, s.rollover);
    bytes[19] = s.alarms.enabled;
    bytes[20] = s.alarms.debounce;
    putSetting(bytes + 21, s.alarms.linkLostMs);
    for (unsigned i = 0; i < THRESHOLD_COUNT; ++i) {
        putThreshold(bytes + 25 + 8 * i, s.alarms.thresholds[i].value);
        putThreshold(bytes + 29 + 8 * i, s.alarms.thresholds[i].hysteresis);
    }
}

inline bool decodeSettings(const uint8_t *bytes, size_t size, Settings &settings) {
    const bool legacy = size == SETTINGS_V1_BYTES && bytes[0] == 1;
    if ((!legacy && (size != SETTINGS_BYTES || bytes[0] != 2)) || bytes[1] > FLOW)
        return false;
    Settings next;
    next.source = Source(bytes[1]);
    next.gaugeMax = getSetting(bytes + 2);
    if (!legacy) {
        next.slave = bytes[6];
        next.baud = getSetting(bytes + 7);
        next.pollMs = getSetting(bytes + 11);
        next.rollover = getSetting(bytes + 15);
        next.alarms.enabled = bytes[19];
        next.alarms.debounce = bytes[20];
        next.alarms.linkLostMs = getSetting(bytes + 21);
        for (unsigned i = 0; i < THRESHOLD_COUNT; ++i) {
            next.alarms.thresholds[i].value = getThreshold(bytes + 25 + 8 * i);
            next.alarms.thresholds[i].hysteresis = getThreshold(bytes + 29 + 8 * i);
        }
    }
    if (!valid(next)) return false;
    settings = next;
    return true;
}

inline bool equal(const Settings &a, const Settings &b) {
    uint8_t lhs[SETTINGS_BYTES], rhs[SETTINGS_BYTES];
    encode(a, lhs);
    encode(b, rhs);
    return !memcmp(lhs, rhs, sizeof(lhs));
}

inline bool sameAlarms(const AlarmSettings &a, const AlarmSettings &b) {
    if (a.enabled != b.enabled || a.debounce != b.debounce || a.linkLostMs != b.linkLostMs)
        return false;
    for (unsigned i = 0; i < THRESHOLD_COUNT; ++i)
        if (a.thresholds[i].value != b.thresholds[i].value ||
            a.thresholds[i].hysteresis != b.thresholds[i].hysteresis) return false;
    return true;
}

// What the two settings banks hold. Damaged is never treated as None: a
// station whose saved mode cannot be read stops reading until an operator
// saves a mode again.
enum class SavedMode : uint8_t { Saved, None, Damaged };

// Reads the current bank, or the older source_a/source_b bank when no
// current bank exists. A damaged current bank never falls back to the older one.
template<class Store>
SavedMode loadSavedMode(Store &store, SettingsBank<SETTINGS_BYTES> &bank,
                        Settings &out, bool &legacyDegraded) {
    auto validate = [](const uint8_t *bytes, size_t size) {
        Settings value;
        return decodeSettings(bytes, size, value);
    };
    legacyDegraded = false;
    if (!bank.load(store, SETTINGS_A, SETTINGS_B, validate)) return SavedMode::Damaged;
    if (bank.present)
        return decodeSettings(bank.payload(), SETTINGS_BYTES, out) ? SavedMode::Saved
                                                                   : SavedMode::Damaged;
    SettingsBank<SETTINGS_V1_BYTES> legacy;
    const bool healthy = legacy.load(store, LEGACY_SETTINGS_A, LEGACY_SETTINGS_B, validate);
    legacyDegraded = legacy.degraded;
    if (!healthy) return SavedMode::Damaged;
    if (!legacy.present) return SavedMode::None;
    return decodeSettings(legacy.payload(), SETTINGS_V1_BYTES, out) ? SavedMode::Saved
                                                                    : SavedMode::Damaged;
}

template<class Store>
bool loadSettings(Store &store, SettingsBank<SETTINGS_BYTES> &bank,
                  Settings &out, bool &legacyDegraded) {
    return loadSavedMode(store, bank, out, legacyDegraded) != SavedMode::Damaged;
}

}} // namespace fort::flow_meter
