/* SPDX-License-Identifier: GPL-3.0-only */
/* Host replacement for mbedtls_platform_zeroize when MinGW lacks the SDK one.
   secure_mbedtls_config.h enables it on Windows only. */
#include <stddef.h>
#if defined(_WIN32)
void mbedtls_platform_zeroize(void *buffer, size_t size) {
    volatile unsigned char *byte = (volatile unsigned char *)buffer;
    while (size--) *byte++ = 0;
}
#endif
