// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Free heap before and after each class of request, for the serial console.
// Every class is written by one task only; a reader may see a row between two
// updates, which is acceptable for a diagnostic. Pure C++17 for the native tests.
#include <cstddef>
#include <cstdint>

namespace gw::adaptive {

enum class HeapOp : uint8_t { Sync, Upload, Bind, RadiusLogin, Pairing, Status, Records, Logs, Count };
inline const char *heapOpName(HeapOp op) {
  switch (op) {
    case HeapOp::Sync: return "sync";
    case HeapOp::Upload: return "upload";
    case HeapOp::Bind: return "bind";
    case HeapOp::RadiusLogin: return "radius_login";
    case HeapOp::Pairing: return "pairing";
    case HeapOp::Status: return "status_page";
    case HeapOp::Records: return "records_page";
    case HeapOp::Logs: return "log_page";
    case HeapOp::Count: break;
  }
  return "unknown";
}

// `main` is the main RAM area alone. The total also counts a separate 32 KB
// area and RTC RAM, and one allocation cannot span two areas.
struct HeapSample { uint32_t free = 0, main = 0, largest = 0; };

class HeapTrace {
 public:
  static constexpr uint32_t kUnmeasured = UINT32_MAX;
  static constexpr uint32_t kReportStep = 1024;
  struct Row {
    uint32_t count = 0;
    HeapSample before, after;
    uint32_t minimum = kUnmeasured;       // lowest free heap during the last request, if measured
    uint32_t worstMinimum = kUnmeasured;  // lowest value seen in this class
    uint32_t worstLargest = kUnmeasured;  // smallest largest-block after a request
  };

  // true: a first or clearly worse result, worth one log line.
  bool note(HeapOp op, const HeapSample &before, const HeapSample &after, uint32_t minimum) {
    if (op >= HeapOp::Count) return false;
    Row &row = rows_[size_t(op)];
    const uint32_t low = minimum != kUnmeasured ? minimum : after.free < before.free ? after.free : before.free;
    const bool report = !row.count || worse(low, row.worstMinimum) || worse(after.largest, row.worstLargest);
    ++row.count;
    row.before = before;
    row.after = after;
    row.minimum = minimum;
    // Keep the old mark until a report, so a slow decline is reported as well.
    if (report) {
      if (low < row.worstMinimum) row.worstMinimum = low;
      if (after.largest < row.worstLargest) row.worstLargest = after.largest;
    }
    return report;
  }
  const Row &row(HeapOp op) const { return rows_[size_t(op)]; }

 private:
  static bool worse(uint32_t value, uint32_t mark) { return mark == kUnmeasured || value + kReportStep <= mark; }
  Row rows_[size_t(HeapOp::Count)];
};

// Firmware only, in adaptive/runtime.cpp.
void printHeapTrace();
// Samples at construction and at the end of the scope.
class HeapSpan {
 public:
  explicit HeapSpan(HeapOp op);
  HeapSpan(const HeapSpan &) = delete;
  HeapSpan &operator=(const HeapSpan &) = delete;
  ~HeapSpan();

 private:
  HeapOp op_;
  HeapSample before_;
};

HeapSample sampleHeap();
void noteHeap(HeapOp op, const HeapSample &before, uint32_t minimum);

}  // namespace gw::adaptive
