// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "adaptive/website_contract.h"

namespace gw::adaptive {
struct PairingReply;
struct ClientState;

namespace website {
struct Credentials {
  char endpoint[256]{}, gateway[65]{}, bearer[44]{};
};
struct WifiSettings {
  char ssid[33]{}, password[65]{};
};
struct View {
  bool wifiConfigured = false, credentialsConfigured = false, staConnected = false;
  bool clockReady = false, online = false, settingsPending = false;
  // parkedSequence: last record skipped (never accepted by the website).
  uint32_t lastSync = 0, lastForward = 0, parkedSequence = 0, heapSkips = 0, skippedRecords = 0;
  uint32_t stackMin = 0;  // gw-website task high-water mark, bytes
  uint32_t lostRecords = 0, quarantinedRecords = 0;
  uint32_t pinnedSequence = 0;
  uint16_t pinnedNode = 0;
  const char *pinnedReason = nullptr;
  bool candidatesUnavailable = false, candidatesTruncated = false;
  char lastRejectedEvent[64]{}, lastRejectedCode[24]{};
  char state[24] = "starting", error[48]{}, settingsResult[48]{};
};
struct NodeView {
  Card card;
  const char *fingerprint = "unbound";
  const char *forwarding = "unbound";
  uint32_t lastForward = 0;
  uint32_t quarantinedRecords = 0, quarantineTag = 0, quotaNotAdmitted = 0;
};

enum class QuarantineAction : uint8_t { List, Attach, Discard };

bool init();
bool start();
bool valid(const Credentials &settings);
bool valid(const WifiSettings &settings);
bool save(const Credentials &settings);
bool save(const WifiSettings &settings);
void refresh();
bool view(View &out);
void nodeView(uint32_t generation, const ClientState &client, NodeView &out);
bool candidate(unsigned index, Card &out);
bool ownsOutbox();
bool knownFingerprint(uint16_t node, uint32_t generation, uint32_t &fingerprint);
void reportFingerprint(uint16_t node, uint32_t generation, uint32_t fingerprint);
bool requestQuarantine(QuarantineAction action, uint16_t node = 0, const char *device = nullptr);

// These entry points run exclusively on the Gateway storage owner.
using MakeFile = const char *(*)(uint16_t node, uint32_t generation, PairingReply &reply);
void storageInit();
void storageTick(Outbox &outbox, MakeFile makeFile);
bool tagAdmission(StoredRecord &record, bool reportsIdentity);
void noteQuota(uint16_t node);
const char *archiveQuarantineReason(Outbox &outbox, const StoredRecord &record, uint32_t generation, uint32_t &tag);
bool saveIntent(uint16_t node, uint32_t generation, const char *device);
bool unassign(uint16_t node, uint32_t generation);
}  // namespace website
}  // namespace gw::adaptive
