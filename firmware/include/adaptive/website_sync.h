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

// Walk the envelope and deliver each row separately so JSON allocation for
// candidates cannot exhaust the memory needed to validate the bindings.
// Reader supplies read() and returns -1 at end. Consumers validate each row.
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
            if (!fit || !card(true, row, length)) return false;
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
