// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <cstddef>
#include <cstdio>

namespace gw::adaptive::website {

// The reason of a failed website request: the operation and the HTTP status,
// or no answer. Never the address, a header or text from the server.
inline void requestError(char *out, size_t size, const char *operation, int status) {
  if (status > 0) snprintf(out, size, "%s HTTP %d", operation, status);
  else snprintf(out, size, "%s connection failed", operation);
}

// `text` as the value of website_error="..." in the serial status. Letters,
// digits, space, '_', '-' and '.' stay; any other byte becomes '?'. So the
// value cannot end the quotes or the line. Both texts end within their arrays.
template <size_t Out, size_t In>
void serialErrorText(char (&out)[Out], const char (&text)[In]) {
  size_t n = 0;
  for (; n + 1 < Out && n < In && text[n]; ++n) {
    const char c = text[n];
    const bool plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
        c == ' ' || c == '_' || c == '-' || c == '.';
    out[n] = plain ? c : '?';
  }
  out[n] = '\0';
}

}  // namespace gw::adaptive::website
