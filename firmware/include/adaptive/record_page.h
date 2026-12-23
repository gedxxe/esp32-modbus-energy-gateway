// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// The page of stored records for the dashboard, and the rule that decides when
// it may be read. Pure C++17 for the native tests.
#include <stddef.h>
#include <stdint.h>
#include "adaptive/outbox.h"

namespace gw { namespace adaptive {

constexpr size_t kRecordPage = 16;
struct RecordPage {
  bool ok = false;
  uint32_t lastSequence = 0, consumed = 0, oldest = 0;
  size_t count = 0;  // entries behind it are left from an earlier page
  StoredRecord records[kRecordPage];
  uint32_t identityTags[kRecordPage]{};
  const char *quarantineReasons[kRecordPage]{};
};

// There is one page. The storage task writes it for each request and then
// answers with the ticket of that request. Only the single web server task
// sends requests, and they are served in order. When the answer to the newest
// ticket arrives, no older request is left that could still write the page. It
// then stays unchanged until the next request. An answer to a request that has
// timed out carries an older ticket and is ignored.
class PageTickets {
 public:
  uint32_t issue() { return ++last_; }
  // `receive(ticket)` waits for the next answer and is false when time is up.
  template <class Receive>
  bool answered(Receive receive) const {
    for (uint32_t ticket = 0; receive(ticket);) if (ticket == last_) return true;
    return false;
  }

 private:
  uint32_t last_ = 0;
};

}}  // namespace gw::adaptive
