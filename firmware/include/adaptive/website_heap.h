// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <cstddef>

namespace gw::adaptive::website {

struct HeapBlocks {
  size_t free = 0, largest = 0, second = 0;
  // Free bytes in blocks that can hold the largest request of an RSA-4096
  // signature check. Many small pieces add to `free` but not to this.
  size_t usable = 0;
  static constexpr size_t kUsableBlock = 2600;

  void add(size_t bytes) {
    free += bytes;
    if (bytes >= kUsableBlock) usable += bytes;
    if (bytes >= largest) {
      second = largest;
      largest = bytes;
    } else if (bytes > second) {
      second = bytes;
    }
  }
};

struct TlsHeapBudget {
  size_t in, out, handshake, reserve;

  constexpr size_t minimumFree() const { return in + out + handshake + reserve; }

  constexpr bool admits(const HeapBlocks &heap) const {
    return heap.free >= minimumFree() && heap.largest >= in &&
        (heap.second >= out || heap.largest - in >= out);
  }
};

// With dynamic TLS buffers the record buffers belong to the measured peak of a
// whole exchange. `block` is the largest single request inside that peak.
constexpr TlsHeapBudget exchangeBudget(size_t peak, size_t block, size_t reserve) {
  return {block, 0, peak - block, reserve};
}

// Limits of the Gateway, all in one place.
// Peak of one HTTPS session with the public chain: about 37 KB, measured on a
// Heltec V3.4 with the Client firmware and the same SDK options. It includes
// the HTTP client, socket and receive buffers. TLS alone peaks at 22,728 bytes
// with a short answer (host measurement on the SDK heap).
constexpr size_t kExchangePeak = 37 * 1024;
// Stays free for Wi-Fi, lwIP and the other tasks during an exchange.
constexpr size_t kHeapReserve = 12 * 1024;
// Largest-block readings are rounded down to an allocator step less 12 bytes.
// A sync answer can fill a 16 KB record (about 17,050 bytes). The answer to an
// upload is short; its largest request is below 5 KB.
constexpr size_t kSyncBlock = 17 * 1024 - 12, kUploadBlock = 12 * 1024 - 12;
constexpr TlsHeapBudget kSyncBudget = exchangeBudget(kExchangePeak, kSyncBlock, kHeapReserve);
constexpr TlsHeapBudget kUploadBudget = exchangeBudget(kExchangePeak, kUploadBlock, kHeapReserve);
// No layout of the host measurement failed with 24,576 usable bytes and a short
// answer (2,700 layouts, six chains). 2 KB are added for the socket.
constexpr size_t kExchangeUsable = 26 * 1024;
constexpr bool layoutAdmits(const HeapBlocks &heap) { return heap.usable >= kExchangeUsable; }

}  // namespace gw::adaptive::website
