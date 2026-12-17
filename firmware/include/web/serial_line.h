// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "core/bytes.h"

namespace gw {

enum class SerialLineResult { Reading, Ready, Rejected };

template <size_t Capacity> class SerialLine {
 public:
  SerialLineResult push(char ch) {
    if (ch == '\r' || ch == '\n') {
      if (rejected_) { clear(); return SerialLineResult::Rejected; }
      return used_ ? SerialLineResult::Ready : SerialLineResult::Reading;
    }
    if (rejected_) return SerialLineResult::Reading;
    if (used_ == Capacity - 1 || !ch) {
      clear();
      rejected_ = true;
    } else line_[used_++] = ch;
    return SerialLineResult::Reading;
  }
  char *data() { return line_; }
  void clear() {
    wipe(line_, sizeof(line_));
    used_ = 0;
    rejected_ = false;
  }
 private:
  char line_[Capacity]{};
  size_t used_ = 0;
  bool rejected_ = false;
};

}  // namespace gw
