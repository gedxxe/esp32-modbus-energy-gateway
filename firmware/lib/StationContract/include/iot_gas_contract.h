// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "flow_hourly.h"
#include "iot_contract.h"
#include <cstdlib>

namespace fort { namespace iot {
constexpr uint32_t GAS_HEARTBEAT_DEFAULT = 15, GAS_LIVE_DEFAULT = 2;
constexpr uint32_t GAS_TREND_SECONDS = 300;
// The point for a slot is the first fresh, valid sample captured within
// [slot, slot + 120 s]. Matches IOT_GAS_TREND_CAPTURE_WINDOW_SECONDS on the website.
constexpr uint32_t GAS_TREND_CAPTURE_WINDOW_SECONDS = 120;
constexpr uint32_t GAS_LIVE_MAX_AGE_MS = 5000;

inline uint32_t trendSlot(uint32_t utc) { return utc - utc % GAS_TREND_SECONDS; }
inline bool trendCaptureInWindow(uint32_t slot, uint32_t captured) {
    return slot && slot == trendSlot(slot) && captured >= slot &&
           captured - slot <= GAS_TREND_CAPTURE_WINDOW_SECONDS;
}
// Capture is independent of the network: an unsent point is stored and
// resent later (gas_trend_store.h), so there is no upload deadline here.
inline bool trendDue(uint32_t utc, uint32_t lastSlot, uint32_t captured, uint32_t sampleAgeMs) {
    const uint32_t slot = trendSlot(captured);
    return captured && captured <= utc && slot > lastSlot && trendCaptureInWindow(slot, captured) &&
           sampleAgeMs < flow_meter::FRESH_MS;
}

inline bool gasBinding(const Binding &binding) {
    return strcmp(binding.profile, flow_meter::PROFILE_KEY) == 0;
}
inline bool gasBackfillWindowExceeded(uint32_t latest,uint32_t acknowledged) {
    return backfillWindowExceeded(latest,acknowledged,flow_meter::RETENTION_DAYS-1);
}

inline bool gasDecimal(double value, bool signedValue, char (&out)[50]) {
    if (!std::isfinite(value) || (!signedValue && value < 0)) return false;
    // Normalize signed zero and sub-precision negative values.
    if (std::abs(value) < 0.0000005) value = 0;
    const int n = snprintf(out, sizeof(out), "%.6f", value);
    return n > 0 && n < int(sizeof(out));
}

inline bool gasFloatDecimal(float value, bool signedValue, char (&out)[50]) {
    if (!std::isfinite(value) || (!signedValue && value < 0)) return false;
    // Round to the meter float's meaningful precision before emitting a plain decimal.
    char significant[24];
    const int n = snprintf(significant, sizeof(significant), "%.7g", double(value));
    return n > 0 && n < int(sizeof(significant)) &&
           gasDecimal(std::strtod(significant, nullptr), signedValue, out);
}

inline bool gasReadings(const flow_meter::Sample &sample, char (&out)[340],
                        bool requireStandard = false) {
    char number[50];
    if (!gasDecimal(sample.total, false, number)) return false;
    size_t used = size_t(snprintf(out, sizeof(out), "{\"standard_volume_nm3\":\"%s\"", number));
    const struct { const char *key; float value; bool signedValue, required; } fields[] = {
        {"standard_flow_nm3h", sample.standard, false, requireStandard},
        {"actual_flow_m3h", sample.actual, false, false},
        {"pressure_kpa", sample.pressure, false, false},
        {"temperature_c", sample.temperature, true, false}
    };
    for (const auto &field : fields) {
        if (!gasFloatDecimal(field.value, field.signedValue, number)) {
            if (field.required) return false;
            continue;
        }
        const int n = snprintf(out + used, sizeof(out) - used, ",\"%s\":\"%s\"", field.key, number);
        if (n <= 0 || size_t(n) >= sizeof(out) - used) return false;
        used += size_t(n);
    }
    if (used + 2 > sizeof(out)) return false;
    memcpy(out + used, "}", 2);
    return true;
}

inline bool gasTrend(uint32_t slot, uint32_t capturedUTC, const flow_meter::Sample &sample,
                     const Binding &binding, Event &out) {
    out = Event{};
    if (!valid(binding) || !gasBinding(binding) || !trendCaptureInWindow(slot, capturedUTC))
        return false;
    char scheduled[21], captured[21], readings[340];
    if (!utcText(slot, scheduled) || !utcText(capturedUTC, captured) ||
        !gasReadings(sample, readings, true)) return false;
    snprintf(out.id, sizeof(out.id), "gast_%.4s%.2s%.2sT%.2s%.2sZ", scheduled, scheduled + 5,
             scheduled + 8, scheduled + 11, scheduled + 14);
    const int n = snprintf(out.json, sizeof(out.json),
        "{\"schema_version\":1,\"device_id\":\"%s\",\"meter_id\":\"%s\",\"meter_profile\":\"%s\","
        "\"event_type\":\"trend\",\"event_id\":\"%s\",\"scheduled_at\":\"%s\","
        "\"captured_at\":\"%s\",\"quality\":\"valid\",\"readings\":%s}",
        binding.device, binding.meter, binding.profile, out.id, scheduled, captured, readings);
    if (n <= 0 || n >= int(sizeof(out.json))) return false;
    out.size = size_t(n);
    return true;
}

inline bool gasCheckpoint(uint32_t hour, const flow_meter::HourlyRecord &record,
                          const Binding &binding, Event &out) {
    out = Event{};
    if (!valid(binding) || !gasBinding(binding) ||
        !flow_meter::admitted(hour, record.started, record.captured)) return false;
    char scheduled[21], started[21], captured[21], readings[340];
    if (!utcText(hour, scheduled) || !utcText(record.started, started) ||
        !utcText(record.captured, captured) || !gasReadings(record.sample, readings)) return false;
    snprintf(out.id, sizeof(out.id), "gas_%.4s%.2s%.2sT%.2sZ", scheduled, scheduled + 5,
             scheduled + 8, scheduled + 11);
    const int n = snprintf(out.json, sizeof(out.json),
        "{\"schema_version\":1,\"event_id\":\"%s\",\"device_id\":\"%s\",\"meter_id\":\"%s\","
        "\"meter_profile\":\"%s\",\"event_type\":\"checkpoint\",\"scheduled_at\":\"%s\","
        "\"started_at\":\"%s\",\"captured_at\":\"%s\",\"quality\":\"valid\",\"readings\":%s}",
        out.id, binding.device, binding.meter, binding.profile, scheduled, started, captured, readings);
    if (n <= 0 || n >= int(sizeof(out.json))) return false;
    out.size = size_t(n);
    out.day = hour / 86400;
    out.index = (hour / flow_meter::HOUR_SECONDS) % flow_meter::HOURS_PER_DAY;
    return true;
}

inline bool gasLive(uint32_t utc, const flow_meter::Sample &sample, uint8_t alarms,
                    const Binding &binding, Event &out) {
    out = Event{};
    if (!valid(binding) || !gasBinding(binding)) return false;
    char captured[21], readings[340], alarmJson[88]{};
    if (!utcText(utc, captured) || !gasReadings(sample, readings)) return false;
    if (alarms & ((1u << flow_meter::ALARM_COUNT) - 1)) {
        size_t used = snprintf(alarmJson, sizeof(alarmJson), ",\"alarms\":[");
        bool comma = false;
        for (unsigned i = 0; i < flow_meter::ALARM_COUNT; ++i) {
            if (!(alarms & (1u << i))) continue;
            used += snprintf(alarmJson + used, sizeof(alarmJson) - used, "%s\"%s\"",
                             comma ? "," : "", flow_meter::ALARM_NAMES[i]);
            comma = true;
        }
        memcpy(alarmJson + used, "]", 2);
    }
    const int n = snprintf(out.json, sizeof(out.json),
        "{\"schema_version\":1,\"device_id\":\"%s\",\"meter_id\":\"%s\",\"meter_profile\":\"%s\","
        "\"event_type\":\"live\",\"captured_at\":\"%s\",\"quality\":\"valid\",\"readings\":%s%s}",
        binding.device, binding.meter, binding.profile, captured, readings, alarmJson);
    if (n <= 0 || n >= int(sizeof(out.json))) return false;
    out.size = size_t(n);
    return true;
}

}} // namespace fort::iot
