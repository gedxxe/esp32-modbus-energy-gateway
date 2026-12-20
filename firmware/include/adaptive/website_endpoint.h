// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <cstring>

namespace gw::adaptive::website {
inline const char *endpointAuthority(const char *endpoint, size_t &length) {
  constexpr char scheme[] = "https://";
  if (strncmp(endpoint, scheme, sizeof(scheme) - 1) != 0) return nullptr;
  const char *authority = endpoint + sizeof(scheme) - 1;
  const char *path = strchr(authority, '/');
  if (!path || path == authority || strcmp(path, "/api/iot-gateway") != 0) return nullptr;
  length = path - authority;
  return authority;
}

inline bool validEndpoint(const char *endpoint) {
  size_t length;
  const char *host = endpointAuthority(endpoint, length);
  if (!host) return false;
  const char *authorityEnd = host + length;
  const char *colon = static_cast<const char *>(memchr(host, ':', length));
  const char *hostEnd = colon ? colon : authorityEnd;
  if (hostEnd == host || hostEnd[-1] == '.' || hostEnd[-1] == '-') return false;
  for (const char *p = host; p < hostEnd; ++p) {
    const char ch = *p;
    if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9')) continue;
    if (p == host || p[-1] == '.' || (ch != '.' && ch != '-')) return false;
  }

  if (!colon) return true;
  const char *port = colon + 1;
  if (port == authorityEnd || authorityEnd - port > 5 || *port == '0') return false;
  unsigned number = 0;
  for (const char *p = port; p < authorityEnd; ++p) {
    if (*p < '0' || *p > '9') return false;
    number = number * 10 + (*p - '0');
  }
  return number <= 65535;
}
}
