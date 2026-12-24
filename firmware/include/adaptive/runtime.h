// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Heltec V3.4 Adaptive-LoRa Gateway runtime (GATEWAY_STACK_ADAPTIVE builds).
//
// Core 1 owns the radio, link, sink, session allocation and airtime ledger.
// Core 0 owns the outbox and provisioning. HTTP copies snapshots and queues commands.
#include <stddef.h>
#include <stdint.h>
#include "adaptive/outbox.h"
#include "adaptive/record_page.h"
#include "adaptive/station_sink.h"

namespace gw { namespace adaptive {
struct PairingSettings;
struct PairingAssignments;

// Operator-facing state of the radio worker.
enum class State : uint8_t {
  STARTING, NO_VALID_CREDENTIALS, RADIO_INITIALIZING, RADIO_RECOVERY, WAITING_FOR_AIRTIME,
  BEACONING_NO_CLIENT_YET, ONLINE, STALE
};
const char *stateName(State s);

struct LinkCounters {
  uint32_t frame = 0, session = 0, rxPackets = 0, authenticated = 0, data = 0, accepted = 0, refused = 0,
           duplicates = 0, retries = 0, authDrops = 0, cryptoLate = 0, radioErrors = 0, airtimeDeferrals = 0,
           recordDuplicates = 0, worstSinkUs = 0, worstCryptoTxUs = 0, worstCryptoRxUs = 0, retunes = 0,
           logDropped = 0;
  uint32_t rxFiltered = 0, rxOlderFrame = 0, rxCrcErrors = 0, rxLengthErrors = 0, authenticatedRequests = 0;
  uint32_t worstLoopGapUs = 0, worstIrqPollUs = 0, worstLedgerWriteUs = 0;
  uint16_t unreachable = 0, firstUnreachable = 0;
  uint8_t lastDataSf = 0;
  bool airtimeWaiting = false, bitmapSeen = false;
  uint32_t bitmapFrame = 0;
  uint8_t bitmapAccepted = 0, bitmapRound = 0;
};

struct StorageStatus {
  bool mounted = false, online = false;
  char error[40] = {};
  uint32_t capacity = 0, stored = 0, unconsumed = 0, lastSequence = 0, consumed = 0, corrupt = 0, ioErrors = 0;
  uint32_t writes = 0, writeFailures = 0, worstWriteUs = 0, stackMin = 0;
  uint32_t fsUsed = 0, fsTotal = 0;
  uint32_t pairingStackMin = 0, pairingHeapBefore = 0, pairingHeapMin = 0, pairingKeygenMs = 0;
};

// Radio-worker snapshot of the regional airtime budget and verified flash lease.
struct AirtimeStatus {
  bool limited = false;
  const char *ledgerReason = "unlimited";
  uint64_t availableUs = 0, usedUs = 0, limitUs = 0, windowUs = 0, bootChargeClearsUs = 0, txUs = 0;
  uint32_t persistedLeaseUs = 0, ledgerWrites = 0, checkpoints = 0;
  uint32_t transmissions = 0, refused = 0, framesDeferred = 0;
  bool waived = false;      // Operator attested that the radio was silent for one window.
};

struct GatewayStatus {
  bool configured = false, profileBound = false, rebootRequired = false, sessionFloorMissing = false;
  State state = State::STARTING;
  char error[48] = {};
  int16_t radioCode = 0;
  uint32_t radioRestarts = 0, radioInitAttempts = 0;
  uint16_t network = 0, gateway = 0, population = 0;
  uint32_t generationTag = 0;
  uint32_t frequencyKhz = 0;
  int8_t txPowerDbm = 0;
  uint8_t payloadCeiling = 0;
  char region[32] = {};
  char scheduler[12] = {};
  LinkCounters link{};
  SinkCounters sink{};
  uint32_t pendingWrites = 0;
  StorageStatus storage{};
  uint32_t freeInternal = 0, largestInternal = 0, minimumInternal = 0, radioStackMin = 0;
  AirtimeStatus airtime{};
  char resetReason[20] = {};
  uint32_t bootCount = 0;   // Since power-on (RTC no-init memory); 1 after a cold start.
  bool psram = false;       // Always false on the Heltec V3.4 (ESP32-S3FN8 has no PSRAM).
};

// The part of GatewayStatus that the website and storage tasks need.
struct NetworkStatus {
  bool configured = false;
  uint16_t network = 0, gateway = 0, population = 0;
  uint32_t generationTag = 0, frequencyKhz = 0;
  char region[sizeof(GatewayStatus::region)] = {};
};

struct CommandResult {
  uint32_t id = 0;
  bool done = false, ok = false;
  char message[96] = {};
};

// Starts the storage owner and the radio worker. Call after Wi-Fi is up so the
// hardware RNG has RF entropy (esp_fill_random).
bool start();
void wakeWebsiteStorage();
// A change in the directory of the outbox failed, see KeptFiles.
void suspectOutboxFiles();
bool status(GatewayStatus &out);
bool status(NetworkStatus &out);
// Copies one registry position under the snapshot lock.
bool client(uint16_t position, ClientState &out);
// Copies the CSV (bounded) and queues verification + NVS write. Returns the id.
// The caller holds the HeapUser::Provisioning turn and hands it over when the
// id is not zero; the storage task ends it.
uint32_t provision(const char *csv, size_t size, const char *&error);
uint32_t createNetwork(const PairingSettings &settings, bool confirmed, const char *&error);
enum class PairingAction : uint8_t { INVENTORY, ADD, UNASSIGN, DOWNLOAD, BIND, WEBSITE_FILE };
struct PairingReply;
PairingReply *pairingRequest(PairingAction action, uint16_t position, const char *label, uint32_t generation = 0,
                             const char *websiteDevice = nullptr);
uint32_t consume(uint32_t upTo, const char *&error);
// Queues a verified NVS write of the owner's AP password and access code
// (8-63 printable characters each). Applied at the next boot.
uint32_t saveAccess(const char *ap, const char *code, const char *&error);
// Operator attestation: this Gateway radio has not transmitted during the last
// regional duty window. The radio worker clears the boot charge only if no
// frame was sent in this boot. Returns the command id.
uint32_t waiveAirtime(const char *&error);
bool lastResult(CommandResult &out);
// Records with sequence > after, oldest first, at most kRecordPage. Web server
// task only. The page stays unchanged until the next call; null after 5 s
// without an answer.
const RecordPage *records(uint32_t after);
const char *upstreamCommit();
const char *clientCommit();

}} // namespace gw::adaptive
