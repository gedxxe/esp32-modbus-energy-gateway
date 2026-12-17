// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <cstddef>

namespace gw::adaptive::website {

struct HeapBlocks {
  size_t free = 0, largest = 0, second = 0;

  void add(size_t bytes) {
    free += bytes;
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

}  // namespace gw::adaptive::website
