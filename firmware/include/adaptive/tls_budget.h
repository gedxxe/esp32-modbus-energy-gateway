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
// With a 16 KiB IN and 4 KiB OUT record (dynamic buffers), the Client bench
// (LoraExperimental v0.3.0, same SDK fragment and website chain) peaked at
// about 37 KB per HTTPS session. 24 KiB for the handshake, X.509 and session
// allocations keeps a margin above that. The former 32 KiB figure came from
// two 16.7 KB records and never admitted a session after 802.1X joined, when
// the supplicant keeps about 10 KB of EAP state.
inline constexpr std::size_t kHandshakeBytes = 24 * 1024;
}  // namespace gw::adaptive::tls
#endif
#endif
