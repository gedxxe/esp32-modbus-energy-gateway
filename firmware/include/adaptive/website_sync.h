// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "adaptive/website_contract.h"

namespace gw::adaptive::website {

// One maximum-length row with each UTF-16 code unit escaped, plus framing.
// An astral character takes up to 12 JSON bytes (two escaped surrogate units).
constexpr size_t kSyncRowMax = 2 * 80 * 12 + 4 * 64 * 6 + 256;
constexpr size_t kSyncBodyMax = (kLastNode - 1 + kMaxCandidates) * (kSyncRowMax + 1) + 1024;
constexpr size_t kPackedCardMax = 6 + 4 * 65 + 2 * 321;
constexpr size_t kBindingCacheMax = kCacheHeader + (kLastNode - 1) * kPackedCardMax + kCacheFooter;

// Decides what happens to each binding row of a sync answer. One bad row must
// not stop the other nodes, and it must not remove a binding that works.
class BindingRows {
 public:
  enum class Action : uint8_t { Store, KeepPrevious, Skip };
  // node 0: the row does not say which node it belongs to.
  Action row(uint16_t node, bool valid) {
    if (nodeId(node) && !seen_[node]) {
      seen_[node] = true;
      if (valid) return Action::Store;
      ++skipped_;
      return Action::KeepPrevious;
    }
    ++skipped_;
    if (!nodeId(node)) unknown_ = true;
    return Action::Skip;
  }
  // After the last row: a row of an unknown node may stand for any node that
  // is missing in the answer, so the missing nodes keep their binding.
  bool keepsMissing(uint16_t node) const { return unknown_ && nodeId(node) && !seen_[node]; }
  uint16_t skipped() const { return skipped_; }

 private:
  bool seen_[kLastNode + 1]{};
  bool unknown_ = false;
  uint16_t skipped_ = 0;
};

// Walk the envelope and deliver each row separately so JSON allocation for
// candidates cannot exhaust the memory needed to validate the bindings.
// Reader supplies read() and returns -1 at end. Consumers validate each row.
// A binding row that is longer than the buffer is reported with length 0.
template <typename Reader, typename CardConsumer, typename FieldConsumer>
bool readSync(Reader &reader, char (&row)[kSyncRowMax], CardConsumer card, FieldConsumer field,
              bool &candidatesUnavailable,
              bool &discardedCandidateTail) {
  struct Parser {
    Reader &in;
    int look = -2;
    size_t count = 0;
    bool limited = false;
    int peek() {
      if (look == -2) {
        if (count == kSyncBodyMax) { limited = true; return -1; }
        ++count;
        look = in.read();
      }
      return look;
    }
    int take() { const int c = peek(); look = -2; return c; }
    void space() { while (peek() == ' ' || peek() == '\t' || peek() == '\n' || peek() == '\r') take(); }
    bool expect(int c) { space(); return take() == c; }
    bool value(char *out, size_t capacity, size_t &length) {
      space();
      length = 0;
      const int first = peek();
      if (first == -1 || first == '}' || first == ']' || first == ',') return false;
      const bool scalar = first != '{' && first != '[' && first != '"';
      size_t depth = 0;
      bool quoted = false, escaped = false;
      do {
        const int c = peek();
        if (c < 0) return scalar && length;
        if (scalar && (c == '}' || c == ']' || c == ',' || c == ' ' || c == '\t' || c == '\r' || c == '\n'))
          return length != 0;
        take();
        if (length < capacity) out[length] = char(c);
        ++length;
        if (quoted) {
          if (escaped) escaped = false;
          else if (c == '\\') escaped = true;
          else if (c == '"') quoted = false;
        } else if (c == '"') quoted = true;
        else if (c == '{' || c == '[') ++depth;
        else if (c == '}' || c == ']') { if (!depth) return false; --depth; }
      } while (scalar || quoted || depth);
      return true;
    }
  } p{reader};
  bool bindings = false, candidates = false;
  auto candidateTail = [&] {
    discardedCandidateTail = candidatesUnavailable = true;
    return bindings;
  };
  if (!p.expect('{')) return false;
  for (;;) {
    char key[32]{};
    size_t length = 0;
    p.space();
    if (p.peek() != '"' || !p.value(key, sizeof(key) - 1, length) || !p.expect(':')) return false;
    const bool bound = !strcmp(key, "\"bindings\"");
    const bool available = !strcmp(key, "\"candidates\"");
    p.space();
    if (bound || available) {
      if ((bound && bindings) || (available && candidates)) return false;
      if (bound) bindings = true;
      else candidates = true;
      if (p.peek() != '[') {
        if (bound) return false;
        if (!p.value(nullptr, 0, length)) return candidateTail();
        candidatesUnavailable = true;
      } else {
        p.take();
        p.space();
        size_t rows = 0;
        if (p.peek() != ']') for (;;) {
          if (!p.value(row, sizeof(row), length)) return bound ? false : candidateTail();
          ++rows;
          const bool fit = length <= sizeof(row) && rows <= (bound ? kLastNode - 1 : kMaxCandidates);
          if (bound) {
            if (rows > kLastNode - 1 || !card(true, row, fit ? length : 0)) return false;
          } else if (!candidatesUnavailable && (!fit || !card(false, row, length))) {
            candidatesUnavailable = true;
          }
          p.space();
          if (p.peek() != ',') break;
          p.take();
        }
        if (!p.expect(']')) return bound ? false : candidateTail();
      }
    } else {
      if (!p.value(row, sizeof(row), length)) return false;
      field(key, row, length <= sizeof(row) ? length : 0);
    }
    p.space();
    if (p.peek() != ',') break;
    p.take();
  }
  if (!p.expect('}')) return false;
  p.space();
  candidatesUnavailable |= !candidates;
  return bindings && p.peek() == -1 && !p.limited;
}
}  // namespace gw::adaptive::website
