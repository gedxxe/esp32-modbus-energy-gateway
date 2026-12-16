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
  char state[24] = "starting", error[48]{}, settingsResult[48]{};
};
struct NodeView {
  Card card;
  const char *fingerprint = "unbound";
  const char *forwarding = "unbound";
  uint32_t lastForward = 0;
};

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
bool candidateAvailable(const char *device);
bool ownsOutbox();

// These entry points run exclusively on the Gateway storage owner.
using MakeFile = const char *(*)(uint16_t node, uint32_t generation, PairingReply &reply);
void storageInit();
void storageTick(Outbox &outbox, MakeFile makeFile);
bool saveIntent(uint16_t node, uint32_t generation, const char *device);
bool unassign(uint16_t node, uint32_t generation);
}  // namespace website
}  // namespace gw::adaptive
