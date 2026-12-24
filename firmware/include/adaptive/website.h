// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "adaptive/website_contract.h"
#include "adaptive/enterprise_profile.h"
#include <memory>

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
constexpr size_t kNtpHostCapacity = 65;
struct WebsiteCa { char pem[enterprise::kPemCapacity]{}; };
struct EnterpriseStatus {
  const char *state = "unset", *reasonLabel = "none";
  unsigned reason = 0;
  uint8_t authFailures = 0;
};
constexpr uint32_t kHeapUnmeasured = UINT32_MAX;
struct TlsDiagnostics {
  uint32_t freeBefore = kHeapUnmeasured, largestBefore = kHeapUnmeasured;
  uint32_t exchangeMin = kHeapUnmeasured;
  uint32_t openAlloc = 0, openConnect = 0, openCertificate = 0, openTimeout = 0;
  int32_t lastMbedTlsCode = 0;
};
struct View {
  bool wifiConfigured = false, credentialsConfigured = false, staConnected = false;
  bool clockReady = false, online = false, settingsPending = false;
  // parkedSequence: last record skipped (never accepted by the website).
  uint32_t lastSync = 0, lastForward = 0, parkedSequence = 0, heapSkips = 0, syncRescues = 0, skippedBindings = 0, skippedRecords = 0;
  const char *clockSource = "none";  // who set the trusted clock
  uint32_t clockRefusals = 0;        // network times outside the accepted range
  uint32_t stackMin = 0;  // gw-website task high-water mark, bytes
  uint32_t lostRecords = 0, quarantinedRecords = 0;
  Backlog backlog;
  uint32_t pinnedSequence = 0;
  uint16_t pinnedNode = 0;
  const char *pinnedReason = nullptr;
  bool candidatesUnavailable = false, candidatesTruncated = false;
  char lastRejectedEvent[64]{}, lastRejectedCode[24]{};
  char state[24] = "starting", error[48]{}, settingsResult[48]{};
  TlsDiagnostics tls;
  EnterpriseStatus enterprise;
  uint8_t enterpriseUsernameLength = 0;
  char enterpriseSsid[33]{};  // not secret; shown by wifi-enterprise-status
  bool enterpriseConfigured = false, radiusCaConfigured = false, websiteCaConfigured = false;
};

// ESP-IDF's minimum-heap reset is global. Pairing and HTTPS share this guard.
class HeapLowWater {
 public:
  HeapLowWater() = default;
  HeapLowWater(const HeapLowWater &) = delete;
  HeapLowWater &operator=(const HeapLowWater &) = delete;
  ~HeapLowWater() { finish(); }
  void start();
  uint32_t finish();

 private:
  bool active_ = false;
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
bool saveEnterprise(std::unique_ptr<enterprise::Profile> settings);
bool saveWebsiteCa(std::unique_ptr<WebsiteCa> certificate);
bool setClock(uint64_t unixSeconds);
// NTP host asked before the DHCP and public servers. Empty removes it.
bool saveNtpHost(const char *host);
// UTC only after SNTP or wifi-time set it; 0 while the clock holds the build-time floor.
uint32_t trustedUtc();
// Empty SSID: use the saved enterprise profile's SSID.
bool requestEnterpriseLearn(const char *ssid);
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
bool tagAdmission(Outbox &outbox, StoredRecord &record, bool reportsIdentity);
void noteQuota(uint16_t node);
const char *archiveQuarantineReason(Outbox &outbox, const StoredRecord &record, uint32_t generation, uint32_t &tag);
bool saveIntent(uint16_t node, uint32_t generation, const char *device);
// false: the binding cache is not loaded or not readable, so a removal is refused.
bool bindingKnown(uint16_t node, uint32_t generation);
const char *unassign(uint16_t node, uint32_t generation);  // nullptr, or the error
}  // namespace website
}  // namespace gw::adaptive
