// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Sends a response through one small caller-owned buffer, so its size does not
// depend on the length of the response. Satisfies ArduinoJson's writer
// interface. Pure C++17 for the native tests.
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace gw {

class ChunkWriter {
 public:
  using Send = bool (*)(void *context, const char *bytes, size_t size);
  ChunkWriter(char *buffer, size_t capacity, Send send, void *context)
      : buffer_(buffer), capacity_(capacity), send_(send), context_(context) {}

  size_t write(uint8_t c) {
    if (section_) {
      if (first_) { first_ = false; return 1; }  // the section's opening brace
      if (held_ >= 0) put(char(held_));
      held_ = c;
      return 1;
    }
    put(char(c));
    return 1;
  }
  size_t write(const uint8_t *bytes, size_t size) {
    for (size_t i = 0; i < size; ++i) write(bytes[i]);
    return size;
  }
  void text(const char *s) { write(reinterpret_cast<const uint8_t *>(s), strlen(s)); }

  // Members of one top-level object can come from several documents. Between
  // these two calls the outer braces of the serialized object are dropped.
  void beginSection() { section_ = first_ = true; held_ = -1; }
  void endSection() { section_ = false; held_ = -1; }

  bool flush() {
    if (used_ && ok_) ok_ = send_(context_, buffer_, used_);
    used_ = 0;
    return ok_;
  }
  bool ok() const { return ok_; }

 private:
  void put(char c) {
    if (used_ == capacity_) flush();
    buffer_[used_++] = c;
  }
  char *buffer_;
  size_t capacity_, used_ = 0;
  Send send_;
  void *context_;
  bool ok_ = true, section_ = false, first_ = false;
  int held_ = -1;
};

}  // namespace gw
