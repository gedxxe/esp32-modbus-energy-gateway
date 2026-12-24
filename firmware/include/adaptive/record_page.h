// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// The page of stored records for the dashboard, the rule that decides when it
// may be read, and the rule for the release of exported records. Pure C++17 for
// the native tests.
#include <stddef.h>
#include <stdint.h>
#include "adaptive/outbox.h"

namespace gw { namespace adaptive {

constexpr size_t kRecordPage = 16;
struct RecordPage {
  bool ok = false;
  uint32_t lastSequence = 0, consumed = 0, oldest = 0;
  size_t count = 0;  // entries behind it are left from an earlier page
  // An entry with length 0 names a waiting record that could not be read.
  StoredRecord records[kRecordPage];
  uint32_t identityTags[kRecordPage]{};
  const char *quarantineReasons[kRecordPage]{};
};

// How far the records were read out without a gap since the start. Without a
// website the operator releases records by hand. A release must not pass a
// record that no page has shown, whatever sequence the request names.
class ReadOut {
 public:
  void begin(uint32_t consumed) { if (consumed > through_) through_ = consumed; }
  void passed(uint32_t sequence) { if (uint64_t(sequence) == uint64_t(through_) + 1) through_ = sequence; }
  bool covers(uint32_t upTo) const { return upTo <= through_; }

 private:
  uint32_t through_ = 0;
};

// Fills the page with the records after `after`, oldest first. A waiting record
// that cannot be read gets its own entry. A finished one is passed silently.
// `describe(page, position)` adds the identity of a record that was read.
template <class Describe>
void readRecordPage(Outbox &outbox, uint32_t after, RecordPage &page, ReadOut &readOut, Describe describe) {
  page.count = 0;
  page.ok = outbox.online();
  page.lastSequence = outbox.lastSequence();
  page.consumed = outbox.consumed();
  page.oldest = outbox.oldestRetained();
  if (!page.ok) return;
  readOut.begin(page.consumed);
  // The first waiting record can be missing in the index when it was not readable at the start.
  uint32_t seq = page.oldest && page.oldest <= page.consumed ? page.oldest : page.consumed + 1;
  if (after + 1 > seq) seq = after + 1;
  for (; seq && seq <= page.lastSequence && page.count < kRecordPage; ++seq) {
    const size_t pos = page.count;
    StoredRecord &record = page.records[pos];
    page.identityTags[pos] = 0;
    page.quarantineReasons[pos] = nullptr;
    if (outbox.read(seq, record)) {
      describe(page, pos);
      ++page.count;
      readOut.passed(seq);
      continue;
    }
    if (seq <= page.consumed) continue;
    SlotState state;
    if (outbox.readState(seq, state) && state.retired != Retired::None) {
      readOut.passed(seq);
      continue;
    }
    record = StoredRecord{};
    record.sequence = seq;
    ++page.count;
  }
}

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
