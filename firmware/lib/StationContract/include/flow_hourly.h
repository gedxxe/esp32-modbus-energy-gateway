// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "clock_guard.h"
#include "energy.h"
#include "flow_meter.h"

namespace fort { namespace flow_meter {

constexpr uint32_t HOUR_SECONDS = 3600;
constexpr unsigned HOURS_PER_DAY = 24;
constexpr unsigned RETENTION_DAYS = 62;
constexpr unsigned HISTORY_HOURS = 48;
constexpr uint32_t CAPTURE_WINDOW_SECONDS = 5, REQUEST_WINDOW_SECONDS = 2;
// A failed boundary read may be retried inside the capture window, but not
// back to back: leave the bus and the meter a short recovery gap.
constexpr uint32_t HOUR_RETRY_GAP_MS = 500;

inline uint32_t wholeHour(uint32_t utc) { return utc - utc % HOUR_SECONDS; }

inline bool retryPendingHourOutsideFlow(uint32_t pendingHour, bool flowActive, bool powerWindow) {
    return pendingHour && !flowActive && !powerWindow;
}

// Same margin as the power checkpoint hold: keep archive uploads, which save
// the ACK cursor to flash, away from the boundary read. Live posts write no
// flash and are not held.
constexpr uint32_t UPLOAD_HOLD_MARGIN_SECONDS = 15;
inline bool hourWindowProtected(uint32_t utc) {
    const uint32_t into = utc % HOUR_SECONDS;
    return into + UPLOAD_HOLD_MARGIN_SECONDS >= HOUR_SECONDS ||
           into <= CAPTURE_WINDOW_SECONDS + UPLOAD_HOLD_MARGIN_SECONDS;
}

inline bool admitted(uint32_t hour, uint32_t start, uint32_t end) {
    return hour >= CLOCK_MIN_UTC && hour <= CLOCK_MAX_UTC &&
           wholeHour(hour) == hour && start >= hour && end >= start &&
           end - hour <= CAPTURE_WINDOW_SECONDS && end - start <= REQUEST_WINDOW_SECONDS;
}

struct HourGate {
    uint32_t previous = 0, pending = 0, attempted = 0;

    void interrupt() { previous = pending = 0; }

    bool due(uint32_t utc) {
        if (!utc) { interrupt(); return false; }
        const uint32_t hour = wholeHour(utc);
        if (previous && utc < previous) interrupt();
        if (previous && wholeHour(previous) + HOUR_SECONDS == hour)
            pending = hour;
        previous = utc;
        return pending == hour && attempted != hour && utc - hour <= CAPTURE_WINDOW_SECONDS;
    }

    uint32_t begin(uint32_t utc) {
        if (!due(utc)) return 0;
        attempted = pending;
        return attempted;
    }

    // Reopen a boundary whose read failed. due() still closes it once the
    // capture window has passed, so a retry can never produce a late value.
    void retry(uint32_t hour) {
        if (hour && attempted == hour) attempted = 0;
    }

    // After a good reading: true when it is the record of `hour`. Without an
    // end time it is not, and the hour is read again inside the window.
    bool finish(uint32_t hour, uint32_t started, uint32_t captured) {
        if (!captured) retry(hour);
        return captured && admitted(hour, started, captured);
    }
};

struct HourlyRecord {
    uint32_t started = 0, captured = 0;
    Sample sample{};
};

struct HourlyDay {
    uint32_t number = 0;
    HourlyRecord records[HOURS_PER_DAY]{};
};

inline uint32_t hourAt(uint32_t day, unsigned slot) {
    return (day * HOURS_PER_DAY + slot) * HOUR_SECONDS;
}

constexpr size_t HOURLY_ROW_BYTES = 32;
constexpr size_t HOURLY_DAY_BYTES = 8 + HOURS_PER_DAY * HOURLY_ROW_BYTES + 2;

template<class Bits, class Value>
inline void putNumber(uint8_t *out, Value value) {
    static_assert(sizeof(Bits) == sizeof(Value), "Unexpected value width");
    Bits bits;
    memcpy(&bits, &value, sizeof(bits));
    for (unsigned i = 0; i < sizeof(bits); ++i) out[i] = uint8_t(bits >> (i * 8));
}

template<class Bits, class Value>
inline Value getNumber(const uint8_t *in) {
    static_assert(sizeof(Bits) == sizeof(Value), "Unexpected value width");
    Bits bits = 0;
    for (unsigned i = 0; i < sizeof(bits); ++i) bits |= Bits(in[i]) << (i * 8);
    Value value;
    memcpy(&value, &bits, sizeof(value));
    return value;
}

inline void encodeHourlyRow(const HourlyRecord &record, uint8_t *out) {
    putNumber<uint32_t>(out, record.started);
    putNumber<uint32_t>(out + 4, record.captured);
    putNumber<uint64_t>(out + 8, record.sample.total);
    putNumber<uint32_t>(out + 16, record.sample.temperature);
    putNumber<uint32_t>(out + 20, record.sample.pressure);
    putNumber<uint32_t>(out + 24, record.sample.actual);
    putNumber<uint32_t>(out + 28, record.sample.standard);
}

inline void encodeHourlyDay(const HourlyDay &day, uint8_t (&out)[HOURLY_DAY_BYTES]) {
    memcpy(out, "GHR1", 4);
    putNumber<uint32_t>(out + 4, day.number);
    for (unsigned i = 0; i < HOURS_PER_DAY; ++i)
        encodeHourlyRow(day.records[i], out + 8 + i * HOURLY_ROW_BYTES);
    putNumber<uint16_t>(out + HOURLY_DAY_BYTES - 2, crc16(out, HOURLY_DAY_BYTES - 2));
}

inline bool decodeHourlyDay(const uint8_t (&in)[HOURLY_DAY_BYTES], HourlyDay &out) {
    if (memcmp(in, "GHR1", 4) ||
        crc16(in, HOURLY_DAY_BYTES - 2) != getNumber<uint16_t, uint16_t>(in + HOURLY_DAY_BYTES - 2))
        return false;
    const uint32_t day = getNumber<uint32_t, uint32_t>(in + 4);
    if (day < CLOCK_MIN_UTC / 86400 || day > CLOCK_MAX_UTC / 86400) return false;
    HourlyDay next;
    next.number = day;
    for (unsigned i = 0; i < HOURS_PER_DAY; ++i) {
        auto &record = next.records[i];
        const uint8_t *bytes = in + 8 + i * HOURLY_ROW_BYTES;
        record.started = getNumber<uint32_t, uint32_t>(bytes);
        record.captured = getNumber<uint32_t, uint32_t>(bytes + 4);
        if (!record.captured) {
            const uint8_t empty[HOURLY_ROW_BYTES]{};
            if (memcmp(bytes, empty, sizeof(empty))) return false;
            continue;
        }
        record.sample.total = getNumber<uint64_t, double>(bytes + 8);
        record.sample.temperature = getNumber<uint32_t, float>(bytes + 16);
        record.sample.pressure = getNumber<uint32_t, float>(bytes + 20);
        record.sample.actual = getNumber<uint32_t, float>(bytes + 24);
        record.sample.standard = getNumber<uint32_t, float>(bytes + 28);
        if (!admitted(hourAt(day, i), record.started, record.captured) ||
            !isfinite(record.sample.total) || record.sample.total < 0) return false;
    }
    out = next;
    return true;
}

inline bool hourlyExtends(const HourlyDay &next, const HourlyDay &previous) {
    if (next.number != previous.number) return false;
    for (unsigned i = 0; i < HOURS_PER_DAY; ++i) {
        if (!previous.records[i].captured) continue;
        uint8_t before[HOURLY_ROW_BYTES], after[HOURLY_ROW_BYTES];
        encodeHourlyRow(previous.records[i], before);
        encodeHourlyRow(next.records[i], after);
        if (memcmp(before, after, sizeof(before))) return false;
    }
    return true;
}

inline bool consumption(uint32_t earlierHour, const HourlyRecord &earlier,
                        uint32_t laterHour, const HourlyRecord &later,
                        double modulus, double &result) {
    if (laterHour != earlierHour + HOUR_SECONDS ||
        !admitted(earlierHour, earlier.started, earlier.captured) ||
        !admitted(laterHour, later.started, later.captured)) return false;
    const double a = earlier.sample.total, b = later.sample.total;
    if (!isfinite(a) || !isfinite(b) || a < 0 || b < 0) return false;
    if (b >= a) result = b - a;
    else if (a <= modulus && a > 0.9 * modulus && b < 0.1 * modulus)
        result = modulus - a + b;
    else return false;
    return true;
}

}} // namespace fort::flow_meter
