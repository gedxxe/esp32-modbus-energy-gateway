// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#if defined(GATEWAY_STACK_ADAPTIVE)
#include <cstddef>
#include <sdkconfig.h>
#include "adaptive/website_heap.h"

#if !defined(CONFIG_MBEDTLS_ASYMMETRIC_CONTENT_LEN) || \
    !defined(CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN) || \
    !defined(CONFIG_MBEDTLS_SSL_OUT_CONTENT_LEN)
static_assert(false, "Adaptive Gateway requires asymmetric mbedTLS record buffers");
#else
static_assert(CONFIG_MBEDTLS_ASYMMETRIC_CONTENT_LEN == 1 &&
                  CONFIG_MBEDTLS_SSL_OUT_CONTENT_LEN <= 4096,
              "Adaptive Gateway requires asymmetric mbedTLS records with a <= 4096-byte output buffer");

// The limits in website_heap.h rely on two properties of the SDK build: buffers
// exist only while a record is processed, and one received record needs its
// content length plus framing, padding and allocator overhead.
#if !defined(CONFIG_MBEDTLS_DYNAMIC_BUFFER)
static_assert(false, "The heap limits of the Adaptive Gateway require dynamic mbedTLS buffers");
#endif
inline constexpr std::size_t kTlsRecordOverhead = 384;
static_assert(CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN + kTlsRecordOverhead <=
                  gw::adaptive::website::kSyncBlock,
              "One full TLS record must fit in the block limit of a sync");
static_assert(CONFIG_MBEDTLS_SSL_OUT_CONTENT_LEN + 2 * kTlsRecordOverhead <=
                  gw::adaptive::website::kUploadBlock,
              "One transmit record must fit in the block limit of an upload");
#endif
#endif
