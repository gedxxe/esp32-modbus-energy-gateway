// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#if defined(GATEWAY_STACK_ADAPTIVE)
#include <cstddef>
#include <sdkconfig.h>

#if !defined(CONFIG_MBEDTLS_ASYMMETRIC_CONTENT_LEN) || \
    !defined(CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN) || \
    !defined(CONFIG_MBEDTLS_SSL_OUT_CONTENT_LEN)
static_assert(false, "Adaptive Gateway requires asymmetric mbedTLS record buffers");
#else
static_assert(CONFIG_MBEDTLS_ASYMMETRIC_CONTENT_LEN == 1 &&
                  CONFIG_MBEDTLS_SSL_OUT_CONTENT_LEN <= 4096,
              "Adaptive Gateway requires asymmetric mbedTLS records with a <= 4096-byte output buffer");

namespace gw::adaptive::tls {
inline constexpr std::size_t kInContentBytes = CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN;
inline constexpr std::size_t kOutContentBytes = CONFIG_MBEDTLS_SSL_OUT_CONTENT_LEN;
// Rounded heap allowance for mbedTLS record framing, cryptographic expansion,
// and allocator overhead. Handshake allocations are budgeted separately.
inline constexpr std::size_t kRecordOverheadBytes = 384;
inline constexpr std::size_t kInBufferBytes = kInContentBytes + kRecordOverheadBytes;
inline constexpr std::size_t kOutBufferBytes = kOutContentBytes + kRecordOverheadBytes;
// The v0.2.1 bench needed about 66 KB for a TLS session with two 16.7 KB
// record buffers. Allow 32 KiB for the remaining handshake, X.509 and
// session allocations. The certificate chain can change this estimate.
inline constexpr std::size_t kHandshakeBytes = 32 * 1024;
}  // namespace gw::adaptive::tls
#endif
#endif
