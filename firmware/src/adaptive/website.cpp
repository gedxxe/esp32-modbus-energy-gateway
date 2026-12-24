// SPDX-License-Identifier: GPL-3.0-only
#if defined(GATEWAY_STACK_ADAPTIVE)
#include "adaptive/website.h"
#include "adaptive/clock_policy.h"
#include "adaptive/heap_admission.h"
#include "adaptive/heap_trace.h"
#include "adaptive/node_identity.h"
#include "adaptive/tls_budget.h"
#include "adaptive/uplink.h"
#include "adaptive/website_endpoint.h"
#include "adaptive/website_error.h"
#include "adaptive/website_heap.h"
#include "adaptive/website_sync.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <LittleFS.h>
#include <atomic>
#include <WiFi.h>
#include <esp_attr.h>
#include <esp_crt_bundle.h>
#include <esp_heap_caps.h>
#include <esp_http_client.h>
#include <esp_tls_errors.h>
#include <esp_sntp.h>
#include <esp_timer.h>
#include <mbedtls/bignum.h>
#include <mbedtls/ecp.h>
#include <mbedtls/pk.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509.h>
#include <nvs_flash.h>
#include <algorithm>
#include <cerrno>
#include <cctype>
#include <ctime>
#include <memory>
#include <new>
#include <strings.h>
#include <utility>
#include <sys/time.h>
#include "adaptive/pairing_assignments.h"
#include "adaptive/runtime.h"
#include "core/bytes.h"
#include "app/runtime.h"

namespace gw::adaptive::website {
namespace {
constexpr char kNamespace[] = "gw_website", kPartition[] = "gw_nvs";
constexpr char kCredentials[] = "credentials", kWifi[] = "wifi", kCache[] = "bindings";
constexpr char kEnterprise[] = "enterprise1", kWebsiteCa[] = "website_ca", kNtpHost[] = "ntp_host";
constexpr uint32_t kDefaultPoll = 60, kSaneUtc = 1704067200;
constexpr char kBindingFile[] = "/alora/website.cache", kBindingTemp[] = "/alora/website.tmp";
constexpr uint32_t kHeapCaps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
constexpr uint32_t kIoTimeoutMs = 3500, kExchangeMs = 10000;
std::atomic_flag heapMonitor = ATOMIC_FLAG_INIT;

uint64_t seconds() { return uint64_t(esp_timer_get_time()) / 1000000; }

// The PEAP certificate check needs a wall clock before SNTP can run (SNTP
// needs the network that PEAP opens). The system clock is raised to this build
// time floor for the supplicant only; utc() stays 0 until SNTP or wifi-time
// set a trusted time, so no record or website exchange uses the floor.
constexpr int buildMonth(const char *d) {
  return d[0] == 'J' ? (d[1] == 'a' ? 1 : d[2] == 'n' ? 6 : 7) : d[0] == 'F' ? 2 : d[0] == 'M' ? (d[2] == 'r' ? 3 : 5) :
         d[0] == 'A' ? (d[1] == 'p' ? 4 : 8) : d[0] == 'S' ? 9 : d[0] == 'O' ? 10 : d[0] == 'N' ? 11 : 12;
}
constexpr int digit(char c) { return c == ' ' ? 0 : c - '0'; }
static_assert(civilDays(1970, 1, 1) == 0 && civilDays(2000, 3, 1) == 11017 && civilDays(2026, 12, 20) == 20807,
              "civil day count");
static_assert(buildMonth("Jan") == 1 && buildMonth("Jun") == 6 && buildMonth("Jul") == 7 &&
                  buildMonth("Mar") == 3 && buildMonth("May") == 5 && buildMonth("Apr") == 4 &&
                  buildMonth("Aug") == 8 && buildMonth("Dec") == 12,
              "build month");
// __DATE__ is "Mmm dd yyyy" in build-machine local time; a day of margin
// keeps the floor earlier than the real UTC time.
constexpr time_t kBuildFloor = time_t(
    (civilDays(digit(__DATE__[7]) * 1000 + digit(__DATE__[8]) * 100 + digit(__DATE__[9]) * 10 + digit(__DATE__[10]),
               buildMonth(__DATE__), digit(__DATE__[4]) * 10 + digit(__DATE__[5])) - 1) * 86400);
static_assert(kBuildFloor > kSaneUtc, "build time floor");
std::atomic<bool> clockTrusted{false};
// Written by the website task, read by the lwIP task for each answer.
std::atomic<uint32_t> clockFloor{uint32_t(kBuildFloor)};
std::atomic<bool> clockAnswered{false}, clockRefused{false};
std::atomic<bool> learnRequest{false};
char learnSsid[enterprise::kSsidCapacity]{};  // written before learnRequest is set

void applyClockFloor() {
  if (time(nullptr) >= kBuildFloor) return;
  timeval floor{kBuildFloor, 0};
  settimeofday(&floor, nullptr);
}

uint32_t utc() {
  if (!clockTrusted.load()) return 0;
  const auto now = time(nullptr);
  return now >= kSaneUtc && uint64_t(now) <= UINT32_MAX ? uint32_t(now) : 0;
}

struct Buffer {
  std::unique_ptr<uint8_t, decltype(&free)> data{nullptr, free};
  size_t size = 0, capacity = 0;
  bool reserve(size_t n) {
    if (n <= capacity) return true;
    if (heap_caps_get_free_size(kHeapCaps) < n + kHeapReserve) return false;
    auto *p = static_cast<uint8_t *>(heap_caps_realloc(data.get(), n, kHeapCaps));
    if (!p) return false;
    data.release();
    data.reset(p);
    capacity = n;
    return true;
  }
  bool add(const uint8_t *p, size_t n, size_t max) {
    if (n > max - size || !reserve(std::min(max, std::max(size + n, capacity * 2)))) return false;
    if (n) memcpy(data.get() + size, p, n);
    size += n;
    return true;
  }
};
struct GuardedJson : ArduinoJson::Allocator {
  GuardedJson() = default;
  GuardedJson(char *bytes, size_t size) {
    void *aligned = bytes;
    if (std::align(alignof(Block), sizeof(Block), aligned, size)) {
      arena_ = static_cast<char *>(aligned);
      capacity_ = size;
    }
  }

  void *allocate(size_t size) override { return reallocate(nullptr, size); }
  void deallocate(void *ptr) override {
    if (!inArena(ptr)) { free(ptr); return; }
    auto *block = static_cast<Block *>(ptr) - 1;
    if (end(block) == used_) used_ = reinterpret_cast<char *>(block) - arena_;
  }
  void *reallocate(void *ptr, size_t size) override {
    if (!size) { deallocate(ptr); return nullptr; }
    if (inArena(ptr)) {
      auto *block = static_cast<Block *>(ptr) - 1;
      if (end(block) == used_ && size <= capacity_ - (static_cast<char *>(ptr) - arena_)) {
        block->size = size;
        used_ = end(block);
        return ptr;
      }
      if (size <= block->size) return ptr;
      void *next = allocate(size);
      if (next) memcpy(next, ptr, block->size);
      return next;
    }
    if (!ptr && arena_) {
      const size_t offset = (used_ + alignof(Block) - 1) & ~(alignof(Block) - 1);
      if (offset + sizeof(Block) <= capacity_ && size <= capacity_ - offset - sizeof(Block)) {
        auto *block = new (arena_ + offset) Block{size};
        used_ = end(block);
        return block + 1;
      }
    }
    if (ptr && size <= heap_caps_get_allocated_size(ptr)) return ptr;
    if (heap_caps_get_free_size(kHeapCaps) < size + kHeapReserve) return nullptr;
    return heap_caps_realloc(ptr, size, kHeapCaps);
  }

 private:
  struct alignas(uint64_t) Block { size_t size; };
  bool inArena(void *ptr) const {
    return arena_ && uintptr_t(ptr) - uintptr_t(arena_) < capacity_;
  }
  size_t end(const Block *block) const {
    return reinterpret_cast<const char *>(block + 1) - arena_ + block->size;
  }
  char *arena_ = nullptr;
  size_t capacity_ = 0, used_ = 0;
};
struct Intent {
  uint32_t generation = 0, scope = 0;
  char device[65]{};
  uint8_t unbind = 0;
};
struct IntentRef {
  uint32_t generation = 0, scope = 0;
  bool present = false;
};
struct BindingJob {
  Intent intent;
  uint16_t node = 0;
  uint32_t revision = 0;
  std::unique_ptr<PairingReply> file;
  const char *error = nullptr;
};
struct Forward {
  uint64_t telemetryUs = 0;
  uint32_t at = 0;
  const char *state = nullptr;
};
struct SettingsUpdate {
  enum class Kind { Credentials, Psk, Enterprise, WebsiteCa, NtpHost } kind = Kind::Credentials;
  char ntpHost[kNtpHostCapacity]{};  // empty removes the setting
  Credentials credentials;
  WifiSettings wifi;
  std::unique_ptr<enterprise::Profile> enterprise;
  std::unique_ptr<char[]> websiteCa;
  ~SettingsUpdate() { gw::wipe(&credentials, sizeof(credentials)); gw::wipe(&wifi, sizeof(wifi)); }
};

SemaphoreHandle_t mutex = nullptr, cardQueryMutex = nullptr, cardDone = nullptr;
struct CardQuery {
  uint32_t ticket = 0, answered = 0, generation = 0;
  uint16_t node = 0;
  Card card;
};
CardQuery query;
struct Lock {
  Lock() { xSemaphoreTake(mutex, portMAX_DELAY); }
  ~Lock() { xSemaphoreGive(mutex); }
};
View published;
ExchangePacing pacing;  // Website task only. Shared by every HTTPS operation.
Credentials credentials;
WifiSettings wifi;
std::unique_ptr<enterprise::Profile> nextEnterprise;
std::unique_ptr<char[]> nextWebsiteCa, websiteCa;  // website task owns the active CA.
bool nextWebsiteCaInvalid = false;
uint32_t enterpriseRevision = 0, websiteCaRevision = 0, ntpRevision = 0;
char ntpHost[kNtpHostCapacity]{};
uint32_t activeScope = 0;
uint32_t configRevision = 0, wifiRevision = 0, revision = 1, completedSyncRevision = 0;
std::unique_ptr<SettingsUpdate> settingsUpdate;
Buffer candidates;
struct BindingRow { uint32_t offset = 0; uint16_t length = 0; };
struct BindingIndex {
  uint32_t generation = 0;
  bool loaded = false;
  ProfileRecheck profiles;  // the marks of an unfitting profile, compared with these cards
  BindingRow rows[kLastNode + 1]{};
  uint32_t tags[kLastNode + 1]{};
};
// RTC slow memory (8 KB, otherwise unused: no ULP program) holds these
// per-node tables so main DRAM keeps room for the two mbedTLS record buffers.
// RTC_DATA_ATTR is reloaded from the image on every boot except deep-sleep wake.
RTC_DATA_ATTR BindingIndex bindings;
struct PendingCache {
  uint32_t scope = 0;
  bool changed = false, candidatesUnavailable = false, candidatesTruncated = false;
  Buffer candidates;
};
PendingCache pendingCache;
bool cachePending = false, cacheFailed = false;
uint32_t pendingRevision = 0;
Forward forwards[kLastNode + 1]{};
RTC_DATA_ATTR IntentRef intents[kLastNode + 1]{};  // RTC slow, see bindings.
uint16_t wantBindNode = 0;
BindingJob bindingReply;
// The storage owner publishes a small window. There is at most one pending
// website completion until its independent outbox marker has verified.
StoredRecord window[kWindow];
uint8_t windowCount = 0;
bool windowDirty = true, quarantineBusy = false;
struct Completion {
  uint32_t sequence = 0;
  uint16_t node = 0;
  Retired kind = Retired::None;
  bool profileMismatch = false;
  char event[64]{}, code[24]{};
};
Completion completion;
uint32_t inFlight = 0;
ForwardingHolds holds;
RefusalStreak refusals;  // Website task only.
uint32_t quotaRefusals[kLastNode + 1]{};
struct QuarantineCount { uint32_t count = 0, tag = 0; };
RTC_DATA_ATTR QuarantineCount quarantine[kLastNode + 1]{};  // RTC slow, see bindings.
struct QuarantineJob {
  QuarantineAction action = QuarantineAction::List;
  uint16_t node = 0;
  char device[65]{};
  bool pending = false;
};
QuarantineJob quarantineJob;

// RTC slow, see bindings.
RTC_DATA_ATTR ReportedIdentity reports[kLastNode + 1]{};
// What flash holds, once `seen` is set. Written by the storage owner only.
RTC_DATA_ATTR ReportedIdentity verifiedIdentity[kLastNode + 1]{};
uint16_t identityNext = 2;
struct DeliveryDiagnostics {
  uint32_t rejected = 0, lastRejectedSequence = 0, retiredLost = 0, lostThrough = 0;
  char event[64]{}, code[24]{};
};
DeliveryDiagnostics savedDiagnostics;
bool diagnosticsLoaded = false;
bool nvsReady = false;

uint32_t credentialScope(const Credentials &c) {
  if (!valid(c)) return 0;
  return crc32(reinterpret_cast<const uint8_t *>(c.endpoint), strlen(c.endpoint) + 1,
               crc32(reinterpret_cast<const uint8_t *>(c.gateway), strlen(c.gateway)));
}
bool pendingLocked(uint16_t node, uint32_t generation) {
  const IntentRef &ref = intents[node];
  return ref.present && ref.generation == generation && ref.scope == activeScope;
}
void keyFor(char (&key)[10], char prefix, uint16_t node) { snprintf(key, sizeof(key), "%c%u", prefix, unsigned(node)); }

// Both the outbound website task and the storage owner may read the verified
// binding cache. HTTP requests obtain a copy through the storage owner.
bool bindingLocked(uint32_t generation, uint16_t node, Card &card) {
  if (!nodeId(node) || bindings.generation != generation) return false;
  const BindingRow row = bindings.rows[node];
  if (!row.length) return false;
  uint8_t bytes[kPackedCardMax];
  File file = LittleFS.open(kBindingFile, "r");
  return file && file.seek(row.offset) && file.read(bytes, row.length) == row.length &&
      decodeCard(bytes, row.length, card) == row.length && card.node == node &&
      card.fingerprint == bindings.tags[node];
}

Bound boundLocked(uint32_t generation, uint16_t node, Card &card) {
  const bool loaded = bindings.loaded && bindings.generation == generation;
  const bool row = loaded && nodeId(node) && bindings.rows[node].length;
  return boundState(activeScope != 0, loaded, row, row && bindingLocked(generation, node, card));
}

// Compare the streamed snapshot against the active file. Open the staging
// file only at the first difference, so an unchanged poll does not erase
// flash. The storage owner validates the complete result before activation.
// Only the website task uses these buffers. Sync and forwarding run serially:
// transfer holds one sync row or one ingest request, and card is reused per row.
struct WebsiteScratch {
  char transfer[kSyncRowMax];
  Card card;
  fort::iot::Event event;
  uint8_t packed[kPackedCardMax];
  uint8_t io[1024];
};
// RTC fast memory (8 KB, reachable from both cores, otherwise idle heap here)
// keeps this website-task scratch out of the internal heap used for TLS.
RTC_FAST_ATTR WebsiteScratch scratch;
static_assert(sizeof(scratch.transfer) >= sizeof(scratch.event.json) + 64);

class BindingStage {
 public:
  bool append(const uint8_t *bytes, size_t size) {
    if (size > kPackedCardMax) return false;
    if (!staged_) {
      auto &previous = scratch.io;
      if (prior_ && prior_.read(previous, size) == size && !memcmp(previous, bytes, size)) {
        offset_ += size;
        return true;
      }
      if (!copyPrefix()) return false;
    }
    if (staged_.write(bytes, size) != size) return false;
    offset_ += size;
    return true;
  }

  bool finish() {
    // Removing rows can leave a verified prefix with bytes beyond it. The
    // staged replacement must end at the newly computed footer.
    if (!staged_ && prior_ && prior_.size() != offset_ && !copyPrefix()) return false;
    changed = bool(staged_);
    staged_.close();
    prior_.close();
    return true;
  }

  bool changed = false;

 private:
  bool copyPrefix() {
    staged_ = LittleFS.open(kBindingTemp, "w");
    if (!staged_) {
      suspectOutboxFiles();
      return false;
    }
    if (offset_ && (!prior_ || !prior_.seek(0))) return false;
    auto &chunk = scratch.io;
    for (size_t copied = 0; copied < offset_;) {
      const size_t n = std::min(sizeof(chunk), offset_ - copied);
      if (prior_.read(chunk, n) != n || staged_.write(chunk, n) != n) return false;
      copied += n;
    }
    prior_.close();
    return true;
  }

  File prior_ = LittleFS.open(kBindingFile, "r");
  File staged_;
  size_t offset_ = 0;
};

// Storage task only: loadBindingIndex(), resolveQuarantine() and the scan of
// storageTick() use them in turn. None keeps a value in them between two calls.
Card storageCard;
fort::iot::Event storageEvent;

bool loadBindingIndex(const char *path, uint32_t scope, BindingIndex &out) {
  File file = LittleFS.open(path, "r");
  const size_t size = file ? file.size() : 0;
  if (size < kCacheHeader + kCacheFooter || size > kBindingCacheMax) return false;
  uint8_t header[kCacheHeader];
  if (file.read(header, sizeof(header)) != sizeof(header) || memcmp(header, "WC01", 4) ||
      get32(header + 4) != scope) return false;
  out = {};
  out.generation = get32(header + 8);
  uint32_t checksum = crc32(header, sizeof(header));
  const size_t end = size - kCacheFooter;
  // Storage owner only (single caller task): keep the card buffers off its
  // 8 KB stack, which LittleFS::open also needs.
  static uint8_t bytes[kPackedCardMax];
  Card &card = storageCard;
  for (size_t pos = kCacheHeader; pos < end;) {
    const size_t want = std::min(sizeof(bytes), end - pos);
    if (!file.seek(pos) || file.read(bytes, want) != want) return false;
    card = {};
    const size_t n = decodeCard(bytes, want, card);
    if (!n || !nodeId(card.node) || out.rows[card.node].length) return false;
    out.rows[card.node] = {uint32_t(pos), uint16_t(n)};
    out.tags[card.node] = card.fingerprint;
    checksum = crc32(bytes, n, checksum);
    pos += n;
  }
  uint8_t footer[kCacheFooter];
  if (!file.seek(end) || file.read(footer, sizeof(footer)) != sizeof(footer) || get32(footer) != checksum)
    return false;
  out.loaded = true;
  return true;
}
bool activateBindings() {
  if (LittleFS.rename(kBindingTemp, kBindingFile)) return true;
  suspectOutboxFiles();
  return false;
}
bool candidateLocked(unsigned index, Card &out) {
  if (!published.online) return false;
  for (size_t pos = 0; pos < candidates.size;) {
    const size_t n = decodeCard(candidates.data.get() + pos, candidates.size - pos, out);
    if (!n) break;
    if (index-- == 0) return true;
    pos += n;
  }
  return false;
}
bool writeVerified(const char *key, const void *value, size_t size, bool secret = false,
                   bool *changed = nullptr) {
  if (!nvsReady) return false;
  auto back = std::unique_ptr<uint8_t[]>(new (std::nothrow) uint8_t[size]);
  if (!back) return false;
  Preferences prefs;
  if (!prefs.begin(kNamespace, false, kPartition)) return false;
  const bool same = changed && prefs.getBytesLength(key) == size && prefs.getBytes(key, back.get(), size) == size &&
      !memcmp(value, back.get(), size);
  const bool ok = same || (prefs.putBytes(key, value, size) == size &&
      prefs.getBytes(key, back.get(), size) == size && !memcmp(value, back.get(), size));
  if (secret) gw::wipe(back.get(), size);
  if (changed) *changed = ok && !same;
  return ok;
}

bool removeSetting(const char *key, bool &changed) {
  Preferences prefs;
  if (!nvsReady || !prefs.begin(kNamespace, false, kPartition)) return false;
  if (!prefs.isKey(key)) { changed = false; return true; }
  changed = prefs.remove(key) && !prefs.isKey(key);
  return changed;
}

void publishEnterprise(const enterprise::Profile *profile) {
  published.enterpriseConfigured = profile != nullptr;
  published.radiusCaConfigured = profile && profile->ca[0];
  published.enterpriseUsernameLength = profile ? strlen(profile->login.username) : 0;
  memset(published.enterpriseSsid, 0, sizeof(published.enterpriseSsid));
  if (profile) memcpy(published.enterpriseSsid, profile->ssid, sizeof(published.enterpriseSsid));
}
bool loadDiagnostics() {
  if (diagnosticsLoaded) return true;
  nvs_handle_t handle;
  if (!nvsReady || nvs_open_from_partition(kPartition, kNamespace, NVS_READWRITE, &handle) != ESP_OK) return false;
  DeliveryDiagnostics saved;
  size_t size = sizeof(saved);
  const esp_err_t result = nvs_get_blob(handle, "delivery", &saved, &size);
  nvs_close(handle);
  if (result != ESP_ERR_NVS_NOT_FOUND &&
      (result != ESP_OK || size != sizeof(saved) || !memchr(saved.event, 0, sizeof(saved.event)) ||
       !memchr(saved.code, 0, sizeof(saved.code)))) return false;
  if (result == ESP_OK) savedDiagnostics = saved;
  diagnosticsLoaded = true;
  Lock lock;
  published.skippedRecords = savedDiagnostics.rejected;
  published.parkedSequence = savedDiagnostics.lastRejectedSequence;
  published.lostRecords = savedDiagnostics.retiredLost;
  strlcpy(published.lastRejectedEvent, savedDiagnostics.event, sizeof(published.lastRejectedEvent));
  strlcpy(published.lastRejectedCode, savedDiagnostics.code, sizeof(published.lastRejectedCode));
  return true;
}

bool persistRejection(const Completion &item) {
  if (!loadDiagnostics()) return false;
  if (savedDiagnostics.lastRejectedSequence == item.sequence &&
      !strcmp(savedDiagnostics.event, item.event) && !strcmp(savedDiagnostics.code, item.code)) return true;
  DeliveryDiagnostics next = savedDiagnostics;
  ++next.rejected;
  next.lastRejectedSequence = item.sequence;
  strlcpy(next.event, item.event, sizeof(next.event));
  strlcpy(next.code, item.code, sizeof(next.code));
  // Persist the rejection before the completion marker. If we lose power
  // between the two writes, replaying the same rejection counts it once.
  if (!writeVerified("delivery", &next, sizeof(next))) return false;
  savedDiagnostics = next;
  return true;
}

void setState(const char *state, bool online, const char *error = nullptr) {
  Lock lock;
  strlcpy(published.state, state, sizeof(published.state));
  published.online = online;
  if (error) strlcpy(published.error, error, sizeof(published.error));
}
void forwarded(uint16_t node) {
  Lock lock;
  published.lastForward = utc();
  forwards[node].at = published.lastForward;
  forwards[node].state = "forwarded";
}
void forwardState(uint16_t node, const char *state) {
  if (!nodeId(node)) return;
  Lock lock;
  forwards[node].state = state;
}
void httpError(const char *operation, int status) {
  Lock lock;
  requestError(published.error, sizeof(published.error), operation, status);
}
bool enqueueSettings(std::unique_ptr<SettingsUpdate> update) {
  if (!mutex || !update) return false;
  Lock lock;
  if (published.settingsPending) return false;
  published.settingsPending = true;
  published.settingsResult[0] = '\0';
  settingsUpdate = std::move(update);
  return true;
}

struct Http {
  explicit Http(HeapOp op) : op(op), before(sampleHeap()) {}
  HeapOp op;
  HeapSample before;
  esp_http_client_handle_t handle = nullptr;
  HeapLowWater lowWater;
  bool attempted = false;
  ~Http() {
    if (handle) esp_http_client_cleanup(handle);
    const uint32_t minimum = lowWater.finish();
    if (attempted) {
      noteHeap(op, before, minimum);
      Lock lock;
      published.tls.exchangeMin = minimum;
    }
  }
};

HeapBlocks tlsHeap() {
  multi_heap_info_t info{};
  heap_caps_get_info(&info, kHeapCaps);
  HeapBlocks heap;
  heap.free = info.total_free_bytes;
  heap.largest = info.largest_free_block;
  return heap;
}
// Walks all blocks inside the allocator's lock: once per exchange, not in a loop.
size_t usableHeap() {
  HeapBlocks blocks;
  heap_caps_walk(kHeapCaps, [](walker_heap_into_t, walker_block_info_t block, void *context) {
    if (!block.used) static_cast<HeapBlocks *>(context)->add(block.size);
    return true;
  }, &blocks);
  return blocks.usable;
}

void dropCandidateCache() {
  Lock lock;
  candidates = {};
  published.candidatesUnavailable = true;
  published.candidatesTruncated = false;
}

bool ensureTlsHeap(HeapBlocks &heap, const TlsHeapBudget &budget) {
  return tlsHeadroom([&] { heap = tlsHeap(); return budget.admits(heap); }, dropCandidateCache);
}

void noteHeapSkip(const HeapBlocks &heap) {
  Serial.printf("[Website] TLS skipped: internal free=%u largest=%u usable=%u\n",
                unsigned(heap.free), unsigned(heap.largest), unsigned(heap.usable));
  Lock lock;
  ++published.heapSkips;
}

bool certificateDate = false;  // Website task only: the last exchange failed on the validity dates.

void noteOpenFailure(esp_err_t error, int code, int flags, int socketError) {
  Lock lock;
  auto &tls = published.tls;
  tls.lastMbedTlsCode = code;
  const int high = code < 0 ? -(-code & 0xff80) : 0;
  const int low = code < 0 ? -(-code & 0x7f) : 0;
  if (error == ESP_ERR_NO_MEM || socketError == ENOMEM || socketError == ENOBUFS ||
      high == MBEDTLS_ERR_SSL_ALLOC_FAILED || high == MBEDTLS_ERR_X509_ALLOC_FAILED ||
      high == MBEDTLS_ERR_PK_ALLOC_FAILED || high == MBEDTLS_ERR_ECP_ALLOC_FAILED ||
      low == MBEDTLS_ERR_MPI_ALLOC_FAILED) {
    ++tls.openAlloc;
  } else if (flags || high == MBEDTLS_ERR_X509_CERT_VERIFY_FAILED ||
             error == ESP_ERR_MBEDTLS_X509_CRT_PARSE_FAILED || error == ESP_ERR_MBEDTLS_CERT_PARTLY_OK) {
    ++tls.openCertificate;
    certificateDate = flags & (MBEDTLS_X509_BADCERT_EXPIRED | MBEDTLS_X509_BADCERT_FUTURE);
  } else if (error == ESP_ERR_ESP_TLS_CONNECTION_TIMEOUT || error == ESP_ERR_ESP_TLS_SERVER_HANDSHAKE_TIMEOUT ||
             high == MBEDTLS_ERR_SSL_TIMEOUT || socketError == ETIMEDOUT) {
    ++tls.openTimeout;
  } else {
    ++tls.openConnect;
  }
}

// Website task only. Keeps the lwIP client on the planned servers. A DHCP
// answer replaces slot 0 and empties the others, so the slots are compared
// with the plan and written again when they differ.
class NetworkClock {
 public:
  void begin() {
    // Before the first DHCP request; otherwise lwIP ignores its time servers.
    esp_sntp_servermode_dhcp(true);
  }
  void setHost(const char *host) {
    // lwIP reads the name later from its own task: never change the buffer in use.
    active_ ^= 1;
    strlcpy(hosts_[active_], host, sizeof(hosts_[active_]));
    refused_ = 0;
    checkAt_ = 0;
  }
  void connected() {
    refused_ = 0;
    checkAt_ = 0;
    running_ = false;
  }
  // The clock was accepted, but the certificate check says the date is wrong.
  void distrust() { if (source_ != ClockSource::None && source_ != ClockSource::Operator && !verified_) clockRefused.store(true); }
  void verified(const char *serverTime, size_t size) {
    const int64_t server = parseServerTime(serverTime, size), local = utc();
    if (!server || !local) return;
    if (floor_.verify(server, local)) clockFloor.store(uint32_t(floor_.value()));
    verified_ = true;
  }
  void tick(uint64_t now) {
    if (clockAnswered.exchange(false)) {
      source_ = responder();
      verified_ = false;
      Serial.printf("[Clock] set from %s\n", clockSourceName(source_));
      publish();
    }
    if (clockRefused.exchange(false)) {
      const ClockSource source = responder();
      refused_ |= sourceBit(source);
      ++refusals_;
      Serial.printf("[Clock] time from %s refused\n", clockSourceName(source));
      publish();
      running_ = false;
      checkAt_ = now + 60;
    }
    if (now < checkAt_) return;
    checkAt_ = now + 5;
    const ip_addr_t *first = esp_sntp_getserver(0);
    if (!esp_sntp_getservername(0) && first && !ip_addr_isany(first) &&
        !(applied_.slots[0] == ClockSource::Dhcp && dhcpKnown_ && ip_addr_cmp(first, &dhcp_))) {
      if (!dhcpKnown_ || !ip_addr_cmp(first, &dhcp_)) refused_ &= uint8_t(~sourceBit(ClockSource::Dhcp));
      dhcp_ = *first;
      dhcpKnown_ = true;
      running_ = false;
    }
    // Slot 1 never holds only an address unless it is the DHCP server's.
    const ClockSource second = applied_.slots[1];
    if (second != ClockSource::None && second != ClockSource::Dhcp && !esp_sntp_getservername(1)) running_ = false;
    const NtpPlan plan = planNtp(hosts_[active_][0], dhcpKnown_, refused_);
    if (running_ && plan == applied_) return;
    if (esp_sntp_enabled()) esp_sntp_stop();
    for (uint8_t i = 0; i < kNtpSlots; ++i) {
      switch (plan.slots[i]) {
        case ClockSource::SavedHost: esp_sntp_setservername(i, hosts_[active_]); break;
        case ClockSource::Dhcp: esp_sntp_setserver(i, &dhcp_); break;
        case ClockSource::Pool: esp_sntp_setservername(i, "pool.ntp.org"); break;
        case ClockSource::PoolBackup: esp_sntp_setservername(i, "time.google.com"); break;
        default: esp_sntp_setservername(i, nullptr); break;
      }
    }
    esp_sntp_init();
    applied_ = plan;
    running_ = true;
  }

 private:
  // The slot that answered last has the newest bit of its history set.
  ClockSource responder() const {
    for (uint8_t i = 0; i < kNtpSlots; ++i)
      if (applied_.slots[i] != ClockSource::None && (esp_sntp_getreachability(i) & 1)) return applied_.slots[i];
    return applied_.slots[0];
  }
  void publish() {
    Lock lock;
    published.clockSource = clockSourceName(source_);
    published.clockRefusals = refusals_;
  }
  char hosts_[2][kNtpHostCapacity]{};
  uint8_t active_ = 0, refused_ = 0;
  ip_addr_t dhcp_{};
  bool dhcpKnown_ = false, running_ = false, verified_ = false;
  NtpPlan applied_;
  ClockFloor floor_{kBuildFloor, 0};
  ClockSource source_ = ClockSource::None;
  uint32_t refusals_ = 0;
  uint64_t checkAt_ = 0;
};
NetworkClock networkClock;

struct ResponseHeaders {
  uint32_t retryAfter = UINT32_MAX;
  static esp_err_t event(esp_http_client_event_t *event) {
    if (event->event_id == HTTP_EVENT_ON_HEADER && !strcasecmp(event->header_key, "Retry-After")) {
      auto &self = *static_cast<ResponseHeaders *>(event->user_data);
      // The website sends delta-seconds only; an HTTP-date falls back to the
      // caller's default delay (UINT32_MAX means "not given").
      self.retryAfter = retryAfterSeconds(event->header_value);
    }
    return ESP_OK;
  }
};

// Returned instead of an HTTP status when the exchange was not started, or the
// connection was not opened, because memory was short. No request was sent.
constexpr int kNotStarted = -2;
// The same, but an upload would have been admitted: only the block for a full
// record is missing.
constexpr int kBlockTooSmall = -3;

// Failed allocations of the website task. TLS reports them only as a generic
// error once the session is open.
TaskHandle_t websiteTask = nullptr;
std::atomic<uint32_t> failedAllocations{0};
void IRAM_ATTR onFailedAllocation(size_t, uint32_t, const char *) {
  if (xTaskGetCurrentTaskHandle() == websiteTask) failedAllocations.fetch_add(1);
}

int openPost(Http &http, const Credentials &config, const TlsHeapBudget &budget, const char *body, size_t length,
             int64_t deadline, int64_t &declared, ResponseHeaders &responseHeaders) {
  const auto refuse = [] { pacing.refused(seconds()); return kNotStarted; };
  if (!length || length > kSyncRequestMax) return 0;
  esp_http_client_config_t options{};
  options.url = config.endpoint;
  options.method = HTTP_METHOD_POST;
  options.timeout_ms = kIoTimeoutMs;
  options.disable_auto_redirect = true;
  if (websiteCa) {
    options.cert_pem = websiteCa.get();
    options.cert_len = strlen(websiteCa.get()) + 1;
  } else options.crt_bundle_attach = esp_crt_bundle_attach;
  // esp_http_client streams requests and parses response headers across reads.
  // The endpoint's Host header is bounded by Credentials::endpoint.
  options.buffer_size = 512;
  options.buffer_size_tx = 512;
  options.event_handler = ResponseHeaders::event;
  options.user_data = &responseHeaders;
  http.handle = esp_http_client_init(&options);
  if (!http.handle) return refuse();
  // ESP-IDF parses the TCP port separately from the TLS host. Preserve the
  // explicit port in HTTP Host, including :80 which ESP-IDF omits by default.
  size_t authorityLength;
  const char *authority = endpointAuthority(config.endpoint, authorityLength);
  if (authority && memchr(authority, ':', authorityLength)) {
    char hostHeader[sizeof(config.endpoint)];
    memcpy(hostHeader, authority, authorityLength);
    hostHeader[authorityLength] = '\0';
    if (esp_http_client_set_header(http.handle, "Host", hostHeader) != ESP_OK) return refuse();
  }
  char authorization[sizeof(config.bearer) + 7];
  snprintf(authorization, sizeof(authorization), "Bearer %s", config.bearer);
  const bool headers = esp_http_client_set_header(http.handle, "Authorization", authorization) == ESP_OK &&
      esp_http_client_set_header(http.handle, "X-Gateway-Id", config.gateway) == ESP_OK &&
      esp_http_client_set_header(http.handle, "Content-Type", "application/json") == ESP_OK;
  gw::wipe(authorization, sizeof(authorization));
  if (!headers) return refuse();
  http.lowWater.start();
  HeapBlocks heap;
  if (!ensureTlsHeap(heap, budget)) {
    noteHeapSkip(heap);
    // Uploads need a smaller block than a sync and may still run.
    return kUploadBudget.admits(heap) ? kBlockTooSmall : refuse();
  }
  heap.usable = usableHeap();
  if (!layoutAdmits(heap)) {
    noteHeapSkip(heap);
    return refuse();
  }
  http.attempted = true;
  const uint32_t failuresBefore = failedAllocations.load();
  const esp_err_t err = esp_http_client_open(http.handle, int(length));
  {
    Lock lock;
    published.tls.freeBefore = heap.free;
    published.tls.largestBefore = heap.largest;
  }
  if (err != ESP_OK) {
    int tlsCode = 0, tlsFlags = 0;
    const int socketError = esp_http_client_get_errno(http.handle);
    const esp_err_t detail = esp_http_client_get_and_clear_last_tls_error(http.handle, &tlsCode, &tlsFlags);
    noteOpenFailure(detail ? detail : err, tlsCode, tlsFlags, socketError);
    // Memory that ran out here says nothing about the server or the path.
    const bool memory = failedAllocations.load() != failuresBefore;
    if (memory) pacing.refused(seconds());
    else pacing.failed(seconds());
    if (std::exchange(certificateDate, false)) networkClock.distrust();
    Serial.printf("[Website] open failed: %s errno=%d tls=-0x%04x flags=0x%x internal free=%u min=%u\n",
                  esp_err_to_name(err), socketError, unsigned(-tlsCode), unsigned(tlsFlags),
                  unsigned(heap_caps_get_free_size(kHeapCaps)), unsigned(heap_caps_get_minimum_free_size(kHeapCaps)));
    if (memory) return kNotStarted;
    return 0;
  }
  pacing.opened();
  for (size_t pos = 0; pos < length;) {
    if (esp_timer_get_time() >= deadline) return 0;
    const int n = esp_http_client_write(http.handle, body + pos, int(length - pos));
    if (n <= 0) return 0;
    pos += size_t(n);
  }
  declared = esp_http_client_fetch_headers(http.handle);
  if (declared < 0 || esp_timer_get_time() >= deadline) return 0;
  return esp_http_client_get_status_code(http.handle);
}

int readHttp(Http &http, int64_t deadline, char *out, size_t capacity) {
  const int64_t remainingMs = (deadline - esp_timer_get_time()) / 1000;
  if (remainingMs <= 0) return -1;
  esp_http_client_set_timeout_ms(http.handle, int(std::min<int64_t>(kIoTimeoutMs, remainingMs)));
  return esp_http_client_read(http.handle, out, capacity);
}

int post(const Credentials &config, HeapOp op, const char *body, size_t length, size_t *responseSize = nullptr,
         uint32_t *retryAfter = nullptr) {
  ResponseHeaders headers;
  Http http(op);
  const int64_t deadline = esp_timer_get_time() + int64_t(kExchangeMs) * 1000;
  int64_t declared = 0;
  const int code = openPost(http, config, kUploadBudget, body, length, deadline, declared, headers);
  if (retryAfter) *retryAfter = headers.retryAfter;
  if (code <= 0 || !responseSize) return code;
  // Status-only node holds remain node holds even if their error body is large.
  if (code == 403 || code == 404) return code;
  // The status of a refusal counts even if its body is too large to read.
  if (declared > int64_t(kIngestResponseMax)) return code >= 400 ? code : -1;
  static_assert(sizeof(scratch.io) >= kIngestResponseMax);
  auto *response = reinterpret_cast<char *>(scratch.io);
  while (*responseSize < kIngestResponseMax) {
    const int n = readHttp(http, deadline, response + *responseSize, kIngestResponseMax - *responseSize);
    if (n < 0) return 0;
    if (!n) return esp_http_client_is_complete_data_received(http.handle) ? code : 0;
    *responseSize += size_t(n);
  }
  return esp_http_client_is_complete_data_received(http.handle) ? code : -1;
}

struct SyncInput {
  Http &http;
  int64_t deadline;
  char buffer[512];
  size_t pos = 0, size = 0;
  bool complete = false;
  int read() {
    if (pos == size) {
      const int n = readHttp(http, deadline, buffer, sizeof(buffer));
      if (n <= 0) {
        complete = n == 0 && esp_http_client_is_complete_data_received(http.handle);
        return -1;
      }
      pos = 0;
      size = size_t(n);
    }
    return uint8_t(buffer[pos++]);
  }
};

bool readCard(JsonObjectConst item, bool bound, Card &c) {
  auto copy = [&](const char *key, char *out, size_t size) {
    const auto value = item[key].as<JsonString>();
    if (value.isNull() || value.size() >= size || strlen(value.c_str()) != value.size()) return false;
    memcpy(out, value.c_str(), value.size() + 1);
    return true;
  };
  if (!copy("device_id", c.identity.device, sizeof(c.identity.device)) ||
      !copy("meter_id", c.identity.meter, sizeof(c.identity.meter)) ||
      !copy("meter_profile", c.identity.profile, sizeof(c.identity.profile)) ||
      !copy("plant", c.plant, sizeof(c.plant)) || !copy("display_name", c.name, sizeof(c.name)) ||
      !copy("location", c.location, sizeof(c.location))) return false;
  if (bound) {
    if (!item["lora_node_id"].is<uint16_t>()) return false;
    c.node = item["lora_node_id"].as<uint16_t>();
    if (!nodeId(c.node)) return false;
    c.fingerprint = fort::lora_app::deviceFingerprint(c.identity.device);
    char expected[9];
    fingerprintText(c.fingerprint, expected);
    if (strcmp(expected, item["device_fingerprint"] | "")) return false;
  }
  return cardValid(c);
}

bool makeSync(const NetworkStatus &gateway, size_t &length) {
  auto &body = scratch.transfer;
  {
    View diagnostics;
    view(diagnostics);
    GuardedJson allocator(reinterpret_cast<char *>(scratch.io), sizeof(scratch.io));
    JsonDocument doc(&allocator);
    doc["action"] = "sync";
    doc["firmware"] = kVersion;
    doc["network_id"] = gateway.network;
    doc["region"] = static_cast<const char *>(gateway.region);
    doc["frequency_khz"] = gateway.frequencyKhz;
    auto info = doc["diagnostics"].to<JsonObject>();
    info["rejected_records"] = diagnostics.skippedRecords;
    if (diagnostics.skippedRecords) {
      info["last_rejected_event_id"] = diagnostics.lastRejectedEvent;
      info["last_rejected_code"] = diagnostics.lastRejectedCode;
    }
    info["quarantined_records"] = diagnostics.quarantinedRecords;
    info["lost_records"] = diagnostics.lostRecords;
    info["candidates_unavailable"] = diagnostics.candidatesUnavailable;
    length = measureJson(doc);
    if (doc.overflowed() || length + 16 > sizeof(body) ||
        serializeJson(doc, body, sizeof(body)) != length) return false;
  }
  constexpr char nodes[] = ",\"nodes\":[";
  memcpy(body + --length, nodes, sizeof(nodes) - 1);
  length += sizeof(nodes) - 1;
  const uint64_t now = uint64_t(esp_timer_get_time());
  bool comma = false;
  // The website merges node metrics by ID. Continue with the first unsent
  // node when a roster spans multiple polls, reusing the same TLS scratch.
  static uint16_t start = 0;
  for (uint16_t i = 0; i < gateway.population; ++i) {
    const uint16_t pos = (start + i) % gateway.population;
    ClientState c;
    if (!client(pos, c) || !c.contact || !nodeId(c.id) || !c.metrics ||
        !std::isfinite(c.rssi) || !std::isfinite(c.snr)) continue;
    char fingerprint[12] = "null";
    if (c.reportsFingerprint) {
      snprintf(fingerprint, sizeof(fingerprint), "\"%08lx\"", (unsigned long)c.deviceFingerprint);
    }
    uint32_t quota, held;
    {
      Lock lock;
      quota = quotaRefusals[c.id];
      held = quarantine[c.id].count;
    }
    char counts[80]{};
    if (!syncCounters(counts, quota, held)) return false;
    const uint64_t age = now > c.contactUs ? (now - c.contactUs) / 1000000 : 0;
    char row[kSyncRequestRowMax];
    const int n = snprintf(row, sizeof(row),
        "%s{\"lora_node_id\":%u,\"seen_age_s\":%lu,\"rssi\":%g,\"snr\":%g,"
        "\"status_flags\":%u,\"device_fingerprint\":%s%s}",
        comma ? "," : "", unsigned(c.id), (unsigned long)std::min<uint64_t>(age, UINT32_MAX),
        std::round(c.rssi * 4) / 4, std::round(c.snr * 4) / 4, unsigned(c.statusFlags), fingerprint, counts);
    if (n <= 0 || size_t(n) >= sizeof(row)) return false;
    if (length + size_t(n) + 2 > sizeof(body)) { start = pos; break; }
    memcpy(body + length, row, size_t(n));
    length += size_t(n);
    comma = true;
  }
  memcpy(body + length, "]}", 2);
  length += 2;
  return true;
}

void syncedLocked(uint32_t requestRevision);

enum class SyncResult { Done, Failed, NotStarted, BlockTooSmall };

SyncResult sync(const Credentials &config, const NetworkStatus &gateway, const TlsHeapBudget &budget,
                uint32_t requestRevision, uint32_t &poll) {
  ResponseHeaders headers;
  Http http(HeapOp::Sync);
  int64_t declared = 0;
  const int64_t deadline = esp_timer_get_time() + int64_t(kExchangeMs) * 1000;
  size_t length;
  if (!makeSync(gateway, length)) {
    setState("sync_error", false, "sync_request_capacity");
    return SyncResult::Failed;
  }
  const int code = openPost(http, config, budget, scratch.transfer, length, deadline, declared, headers);
  if (code == kNotStarted) return SyncResult::NotStarted;
  if (code == kBlockTooSmall) return SyncResult::BlockTooSmall;
  if (code != 200) {
    httpError("sync", code);
    setState("sync_error", false);
    return SyncResult::Failed;
  }
  const uint32_t scope = credentialScope(config);
  BindingStage stage;
  uint8_t header[kCacheHeader] = {'W', 'C', '0', '1'};
  put32(header + 4, scope);
  put32(header + 8, gateway.generationTag);
  if (!stage.append(header, sizeof(header))) {
    setState("sync_error", false, "binding_cache_stage_failed");
    return SyncResult::Failed;
  }
  uint32_t checksum = crc32(header, sizeof(header));
  Buffer available;
  bool unavailable = false, discardedTail = false, truncated = false, sawPoll = false;
  SyncInput input{http, deadline, {}, 0, 0, false};
  static BindingRows rows;  // Website task only.
  rows = {};
  const auto storeBinding = [&](const Card &card) {
    const size_t size = encodeCard(card, scratch.packed, sizeof(scratch.packed));
    if (!size || !stage.append(scratch.packed, size)) return false;
    checksum = crc32(scratch.packed, size, checksum);
    return true;
  };
  // true also when there is no earlier binding to keep.
  const auto keepPrevious = [&](uint16_t node) {
    {
      Lock lock;
      if (activeScope != scope || bindings.generation != gateway.generationTag || !bindings.rows[node].length) return true;
      if (!bindingLocked(gateway.generationTag, node, scratch.card)) return false;
    }
    return storeBinding(scratch.card);
  };
  const bool parsed = readSync(input, scratch.transfer, [&](bool bound, const char *row, size_t length) {
    // Contract 10.2: a candidate problem never fails the sync. Drop the
    // list, report candidates_unavailable and keep parsing the bindings.
    const auto dropCandidates = [&] { available = {}; unavailable = true; return true; };
    if (!bound && unavailable) return true;
    auto &card = scratch.card;
    card = {};
    uint16_t rowNode = 0;
    const auto decode = [&] {
      // The parser owns only the occupied prefix of transfer during this call.
      GuardedJson allocator(scratch.transfer + length, sizeof(scratch.transfer) - length);
      JsonDocument doc(&allocator);
      const auto error = deserializeJson(doc, row, length, DeserializationOption::NestingLimit(2));
      if (error) return error;
      rowNode = doc["lora_node_id"] | uint16_t(0);
      return DeserializationError(readCard(doc.as<JsonObjectConst>(), bound, card)
          ? DeserializationError::Ok : DeserializationError::InvalidInput);
    };
    if (unavailable && bound) available = {};
    auto error = decode();
    if (error == DeserializationError::NoMemory && bound) {
      dropCandidates();
      dropCandidateCache();
      error = decode();
    }
    auto &packed = scratch.packed;
    const size_t size = error ? 0 : encodeCard(card, packed, sizeof(packed));
    if (bound) {
      // Short memory is no fault of the row: the sync is repeated.
      if (error == DeserializationError::NoMemory) return false;
      const auto action = rows.row(rowNode, size != 0);
      if (action != BindingRows::Action::Store)
        Serial.printf("[Website] binding row skipped: node=%u\n", unsigned(rowNode));
      return action == BindingRows::Action::Store ? storeBinding(card) :
             action == BindingRows::Action::Skip || keepPrevious(rowNode);
    }
    if (!size) return dropCandidates();
    {
      const size_t budget = std::min(kMaxCandidates * kPackedCardMax,
          std::max(available.size + size, available.capacity * 2));
      // Leave additional space for mandatory binding parsing and file I/O.
      constexpr size_t bindingWork = 4096;
      if ((budget > available.capacity && heap_caps_get_free_size(kHeapCaps) < kHeapReserve + bindingWork + budget) ||
          !available.add(packed, size, kMaxCandidates * kPackedCardMax)) return dropCandidates();
      return true;
    }
  }, [&](const char *key, const char *value, size_t length) {
    if (!strcmp(key, "\"poll_interval_s\"")) {
      GuardedJson allocator;
      JsonDocument doc(&allocator);
      sawPoll = !deserializeJson(doc, value, length) && doc.is<uint32_t>();
      if (sawPoll) poll = std::clamp<uint32_t>(doc.as<uint32_t>(), 5, 3600);
    }
    if (!strcmp(key, "\"server_time\"")) networkClock.verified(value, length);
    if (!strcmp(key, "\"candidates_truncated\"")) {
      if (length == 4 && !memcmp(value, "true", 4)) truncated = true;
      else if (length != 5 || memcmp(value, "false", 5)) unavailable = true;
    }
  }, unavailable, discardedTail);
  if (discardedTail && (!parsed || !sawPoll)) {
    Lock lock;
    if (revision == requestRevision && bindings.loaded && bindings.generation == gateway.generationTag &&
        activeScope == scope) {
      candidates = {};
      published.candidatesUnavailable = true;
      published.candidatesTruncated = false;
      published.online = true;
      completedSyncRevision = requestRevision;
      strlcpy(published.state, "online", sizeof(published.state));
      return SyncResult::Done;  // Preserve the previous verified bindings and node holds.
    }
  }
  bool kept = true;
  for (uint16_t node = 2; parsed && kept && node <= kLastNode; ++node)
    if (rows.keepsMissing(node)) kept = keepPrevious(node);
  uint8_t footer[kCacheFooter];
  put32(footer, checksum);
  const char *failure = !parsed ? "sync_response_invalid"
      : (!input.complete && !discardedTail) ? "sync_response_incomplete"
      : !sawPoll ? "sync_poll_interval_missing"
      : !kept ? "binding_cache_read_failed"
      : !stage.append(footer, sizeof(footer)) || !stage.finish() ? "binding_cache_write_failed" : nullptr;
  if (failure) {
    Serial.printf("[Website] sync rejected: %s complete=%d discarded=%d poll=%d free=%u\n", failure,
                  int(input.complete), int(discardedTail), int(sawPoll), unsigned(heap_caps_get_free_size(kHeapCaps)));
    setState("sync_error", false, failure);
    return SyncResult::Failed;
  }
  Lock lock;
  published.skippedBindings = rows.skipped();
  if (rows.skipped()) strlcpy(published.error, "binding_row_skipped", sizeof(published.error));
  if (revision != requestRevision || cachePending) return SyncResult::Failed;
  pendingCache.scope = scope;
  pendingCache.changed = stage.changed;
  pendingCache.candidatesUnavailable = unavailable;
  pendingCache.candidatesTruncated = truncated;
  if (!unavailable) pendingCache.candidates = std::move(available);
  pendingRevision = requestRevision;
  cachePending = true;
  wakeWebsiteStorage();
  return SyncResult::Done;
}

bool radioClient(const NetworkStatus &gateway, uint16_t id, ClientState &out) {
  if (!nodeId(id) || id == gateway.gateway) return false;
  const uint16_t pos = uint16_t(id - 1 - (id > gateway.gateway));
  return client(pos, out) && out.id == id;
}

const char *fingerprint(const Card &card, const ClientState &c) {
  if (!c.reportsFingerprint || !c.deviceFingerprint) return "unreported";
  return card.fingerprint == c.deviceFingerprint ? "match" : "mismatch";
}

void syncedLocked(uint32_t requestRevision) {
  holds.synced();
  windowDirty = true;
  published.lastSync = utc();
  published.online = true;
  completedSyncRevision = requestRevision;
  strlcpy(published.state, "online", sizeof(published.state));
}

struct IngestReply {
  Delivery action = Delivery::Retry;
  int status = 0;
  uint32_t retryAfter = UINT32_MAX;
  char code[24]{};
};

IngestReply ingest(const Credentials &config, const char *body, size_t size, const fort::iot::Event &event) {
  IngestReply reply;
  size_t response = 0;
  reply.status = post(config, HeapOp::Upload, body, size, &response, &reply.retryAfter);
  // The request has already been sent. Reuse its storage for JSON parsing.
  GuardedJson allocator(scratch.transfer, sizeof(scratch.transfer));
  JsonDocument doc(&allocator);
  if (singleJsonObject(scratch.io, response) && !deserializeJson(doc, scratch.io, response,
                                        DeserializationOption::NestingLimit(4)) && doc.is<JsonObject>()) {
    const JsonString code = doc["error"].as<JsonString>();
    const JsonString receipt = doc["event_id"].as<JsonString>();
    if (!code.isNull() && code.size() < sizeof(reply.code) && code.size() == strlen(code.c_str()))
      memcpy(reply.code, code.c_str(), code.size() + 1);
    const char *id = !receipt.isNull() && receipt.size() == strlen(receipt.c_str()) ? receipt.c_str() : "";
    reply.action = delivery(reply.status, reply.code, id, event.id);
  } else reply.action = delivery(reply.status, "", "", event.id);
  return reply;
}

bool forwardDurable(const Credentials &config, const NetworkStatus &gateway, Backoff &retry) {
  if (!retry.ready(seconds())) return false;
  static StoredRecord record;  // Website task only.
  auto &card = scratch.card;
  {
    Lock lock;
    if (completion.sequence || quarantineBusy) return false;
    const auto sendable = [&](const StoredRecord &r) {
      return holds.ready(r, seconds()) && !pendingLocked(r.client, gateway.generationTag) &&
          bindingLocked(gateway.generationTag, r.client, card) && r.generation == gateway.generationTag &&
          r.identityTag && r.identityTag == card.fingerprint;
    };
    uint8_t order[kWindow], next = 0;
    holds.order(window, windowCount, order);
    while (next < windowCount && !sendable(window[order[next]])) ++next;
    if (next == windowCount) return false;
    record = window[order[next]];
    inFlight = record.sequence;
  }
  auto &event = scratch.event;
  auto &body = scratch.transfer;
  const size_t n = buildDurableEvent(record, card.identity, event) ?
      ingestRequest(record.client, event, body, sizeof(body)) : 0;
  if (!n) {
    Lock lock;
    inFlight = 0;
    completion.sequence = record.sequence;
    completion.node = record.client;
    completion.profileMismatch = true;
    windowDirty = true;
    wakeWebsiteStorage();
    return true;
  }
  const IngestReply reply = ingest(config, body, n, event);
  if (reply.status == kNotStarted) {
    Lock lock;
    inFlight = 0;
    return true;
  }
  if (reply.action != Delivery::Consume) httpError("ingest", reply.status);
  {
    Lock lock;
    inFlight = 0;
    const Verdict verdict = judge(holds, refusals, record, reply.action, reply.status, reply.retryAfter, seconds());
    if (verdict.retire != Retired::None) {
      completion.sequence = record.sequence;
      completion.node = record.client;
      completion.kind = verdict.retire;
      strlcpy(completion.event, event.id, sizeof(completion.event));
      strlcpy(completion.code, reply.code, sizeof(completion.code));
      retry.reset();
    } else {
      forwards[record.client].state = reply.action == Delivery::HoldRecord ? "event_too_early" :
          reply.action == Delivery::HoldNode ? "held_by_website" : "retrying";
      windowDirty = true;
      if (verdict.wait) retry.retry(seconds(), verdict.minimum);
      if (refusals.open())
        strlcpy(published.error, "website_refuses_every_record", sizeof(published.error));
    }
  }
  return true;
}

bool forwardTelemetry(const Credentials &config, const NetworkStatus &gateway, uint16_t &next, Backoff &retry) {
  if (!gateway.population || !retry.ready(seconds())) return false;
  for (uint16_t examined = 0; examined < gateway.population; ++examined) {
    const uint16_t pos = next++ % gateway.population;
    ClientState c;
    if (!client(pos, c) || !c.hasTelemetry || !nodeId(c.id)) continue;
    const auto &live = c.live;
    auto &card = scratch.card;
    {
      Lock lock;
      if (holds.nodeHeld(c.id) || pendingLocked(c.id, gateway.generationTag) || forwards[c.id].telemetryUs == live.receivedUs ||
          !bindingLocked(gateway.generationTag, c.id, card))
        continue;
    }
    if (strcmp(fingerprint(card, c), "match")) continue;
    fort::lora_app::Record app{};
    app.kind = fort::lora_app::POWER_TELEMETRY;
    app.profile = live.profile; app.key = live.key; app.sequence = live.sequence;
    app.captured = live.captured; app.energy = live.energy;
    app.currentPresent = live.currentPresent; app.currentA = live.current;
    auto &event = scratch.event;
    auto &body = scratch.transfer;
    const size_t n = fort::lora_app::toWebsiteEvent(app, card.identity, event) ?
        ingestRequest(c.id, event, body, sizeof(body)) : 0;
    {
      Lock lock;
      forwards[c.id].telemetryUs = live.receivedUs;
    }
    if (!n) continue;
    const IngestReply reply = ingest(config, body, n, event);
    if (reply.status == kNotStarted) {
      Lock lock;
      forwards[c.id].telemetryUs = 0;  // Offer the same sample again.
      return true;
    }
    if (reply.action == Delivery::Consume) {
      forwarded(c.id);
      retry.reset();
    } else {
      httpError("telemetry", reply.status);
      if (reply.action == Delivery::Retry && retryScope(reply.status) == RetryScope::Path)
        retry.retry(seconds(), reply.retryAfter == UINT32_MAX ? 0 : reply.retryAfter);
      if (reply.action == Delivery::HoldNode) {
        Lock lock;
        holds.holdNode(c.id);
        windowDirty = true;
      }
    }
    return true;
  }
  return false;
}

bool bind(const Credentials &config, BindingJob &job) {
  if (job.intent.unbind) {
    char body[64];
    const int length = snprintf(body, sizeof(body), "{\"action\":\"unbind\",\"lora_node_id\":%u}", unsigned(job.node));
    const int code = post(config, HeapOp::Bind, body, size_t(length));
    if (code == 200) return true;
    if (code != kNotStarted) httpError("unbind", code);
    return false;
  }
  if (!job.file || job.error) { setState("online", true, job.error ? job.error : "bind_file_unavailable"); return false; }
  auto &body = scratch.transfer;
  size_t length;
  {
    GuardedJson allocator(reinterpret_cast<char *>(scratch.io), sizeof(scratch.io));
    JsonDocument doc(&allocator);
    doc["action"] = "bind";
    doc["lora_node_id"] = job.node;
    doc["device_id"] = static_cast<const char *>(job.intent.device);
    doc["lora_credential"] = static_cast<const char *>(job.file->csv);
    length = measureJson(doc);
    if (doc.overflowed() || length >= sizeof(body) || serializeJson(doc, body, sizeof(body)) != length)
      length = 0;
    const auto encodedFile = doc["lora_credential"].as<JsonString>();
    if (!encodedFile.isNull()) gw::wipe(const_cast<char *>(encodedFile.c_str()), encodedFile.size());
  }
  job.file.reset();  // The request holds the copy that is sent.
  if (!length) {
    gw::wipe(body, sizeof(body));
    setState("online", true, "bind_request_capacity");
    return false;
  }
  const int code = post(config, HeapOp::Bind, body, length);
  gw::wipe(body, length);
  if (code == 201) return true;
  if (code != kNotStarted) httpError("bind", code);
  return false;
}

void task(void *) {
  Credentials remote;
  static Uplink uplink;
  if (!uplink.start()) Serial.println("[Website] station initialization failed");
  networkClock.begin();
  websiteTask = xTaskGetCurrentTaskHandle();
  if (heap_caps_register_failed_alloc_callback(onFailedAllocation) != ESP_OK)
    Serial.println("[Website] allocation failures are not counted");
  BlockWait blockWait;
  uint32_t configSeen = 0, wifiSeen = 0, enterpriseSeen = 0, caSeen = 0, ntpSeen = 0, refreshSeen = 0, poll = kDefaultPoll;
  uint16_t nextLive = 0, nextBind = 2;
  uint32_t networkSeen = 0;
  uint64_t nextSync = 0, nextBindAt = 0, syncHeapAt = 0;
  Backoff syncRetry, durableRetry;
  bool wasConnected = false, invalidCa = false;
  bool liveTurn = false;
  static NetworkStatus gateway;
  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(250));
    uint32_t currentRevision, syncRevision;
    bool running, pending, problem;
    BindingJob job;
    {
      Lock lock;
      if (configSeen != configRevision) {
        configSeen = configRevision; remote = credentials;
        nextSync = 0; syncRetry.reset(); durableRetry.reset(); pacing.reset(); holds.endPause();
      }
      if (wifiSeen != wifiRevision) {
        wifiSeen = wifiRevision;
        uplink.setPsk(wifi);
      }
      if (enterpriseSeen != enterpriseRevision) {
        enterpriseSeen = enterpriseRevision;
        uplink.setEnterprise(std::move(nextEnterprise));
      }
      if (ntpSeen != ntpRevision) {
        ntpSeen = ntpRevision;
        networkClock.setHost(ntpHost);
      }
      if (caSeen != websiteCaRevision) {
        caSeen = websiteCaRevision;
        websiteCa = std::move(nextWebsiteCa);
        invalidCa = nextWebsiteCaInvalid;
        nextSync = 0; syncRetry.reset(); durableRetry.reset(); pacing.reset(); holds.endPause();
      }
      currentRevision = revision;
      syncRevision = completedSyncRevision;
      running = published.online;
      pending = cachePending;
      problem = cacheFailed;
      if (bindingReply.node) { job = std::move(bindingReply); bindingReply = {}; }
    }
    // A new PEAP exchange can only start before this task enters HTTPS and
    // station readiness stays false until the handshake and DHCP complete.
    if (learnRequest.exchange(false, std::memory_order_acquire)) uplink.requestLearn(learnSsid);
    applyClockFloor();
    const bool staUp = uplink.tick(seconds(), time(nullptr) >= kBuildFloor, [] {
      HeapBlocks heap;
      if (ensureTlsHeap(heap, kSyncBudget)) return HeapVerdict::Ready;
      return kUploadBudget.admits(heap) ? HeapVerdict::BlockTooSmall : HeapVerdict::Short;
    });
    if (staUp && !wasConnected) {
      networkClock.connected();
      nextSync = 0;
      syncRetry.reset();
      pacing.reset();
    }
    wasConnected = staUp;
    if (staUp) networkClock.tick(seconds());
    const bool timeSet = utc() != 0;
    {
      Lock lock;
      published.stackMin = uxTaskGetStackHighWaterMark(nullptr);
      published.staConnected = staUp;
      published.clockReady = timeSet;
      published.enterprise = uplink.status();
    }
    if (!valid(remote)) { setState("unconfigured", false); continue; }
    if (invalidCa) { setState("configuration_error", false, "website_ca_unreadable"); continue; }
    if (!staUp) { setState("waiting_wifi", false); continue; }
    if (!timeSet) { setState("waiting_sntp", false); continue; }
    if (!status(gateway) || !gateway.configured) { setState("waiting_network", false); continue; }
    if (gateway.gateway != 1) { setState("waiting_network", false, "website_requires_gateway_id_1"); continue; }
    if (networkSeen != gateway.generationTag) {
      networkSeen = gateway.generationTag; nextSync = 0; syncRetry.reset();
    }
    if (refreshSeen != currentRevision) {
      refreshSeen = currentRevision; nextSync = 0; syncRetry.reset();
      nextBindAt = 0;
    }
    if (pending || !pacing.ready(seconds())) continue;
    // Held for this pass of the loop, which starts at most one exchange.
    HeapTurn turn(heapAdmission(), HeapUser::Website);
    if (!turn.enter()) continue;
    HeapBlocks heap;
    if (!ensureTlsHeap(heap, kUploadBudget)) {
      noteHeapSkip(heap);
      pacing.refused(seconds());
      setState("heap_wait", running, "website_low_heap");
      continue;
    }
    if (problem) {
      Lock lock;
      cacheFailed = false;
      syncRetry.retry(seconds());
    }
    if ((!running || syncRevision != currentRevision || seconds() >= nextSync) && syncRetry.ready(seconds()) &&
        seconds() >= syncHeapAt) {
      const bool lastResort = !kSyncBudget.admits(heap) && blockWait.due(seconds());
      const ExchangePacing pacingBefore = pacing;
      const uint32_t failuresBefore = failedAllocations.load();
      if (lastResort) {
        blockWait.started(seconds());
        Serial.printf("[Website] sync with a small block: internal free=%u largest=%u\n", unsigned(heap.free),
                      unsigned(heap.largest));
        Lock lock;
        ++published.syncRescues;
      }
      SyncResult result = sync(remote, gateway, lastResort ? kUploadBudget : kSyncBudget, currentRevision, poll);
      if (lastResort && result == SyncResult::Failed && failedAllocations.load() != failuresBefore) {
        // Memory ran out in the attempt: neither the server nor the path failed.
        pacing = pacingBefore;
        pacing.refused(seconds());
        result = SyncResult::NotStarted;
      }
      switch (result) {
        case SyncResult::Done:
          blockWait.completed();
          nextSync = seconds() + poll;
          syncRetry.reset();
          break;
        case SyncResult::Failed: syncRetry.retry(seconds()); break;
        case SyncResult::BlockTooSmall: blockWait.blocked(seconds()); [[fallthrough]];
        case SyncResult::NotStarted:
          syncHeapAt = seconds() + ExchangePacing::kHeapWait;
          setState("heap_wait", running, "website_low_heap");
          break;
      }
      continue;
    }
    if (!running || syncRevision != currentRevision) continue;
    if (job.node && job.revision == currentRevision && job.intent.generation == gateway.generationTag &&
        job.intent.scope == credentialScope(remote)) {
      if (bind(remote, job)) {
        // The next sync confirms the binding or unbind, including after a lost reply.
        nextSync = 0;
        nextBindAt = seconds() + 5;
      } else nextBindAt = seconds() + 15;
      continue;
    }
    if (seconds() >= nextBindAt) {
      Lock lock;
      for (uint16_t examined = 2; examined <= kLastNode && !wantBindNode; ++examined) {
        const uint16_t id = nextBind;
        nextBind = id == kLastNode ? 2 : id + 1;
        if (!pendingLocked(id, gateway.generationTag)) continue;
        wantBindNode = id;
      }
      nextBindAt = seconds() + 5;
    }
    if (liveTurn && forwardTelemetry(remote, gateway, nextLive, durableRetry)) { liveTurn = false; continue; }
    if (forwardDurable(remote, gateway, durableRetry)) { liveTurn = true; continue; }
    forwardTelemetry(remote, gateway, nextLive, durableRetry);
  }
}
}  // namespace

// Replaces ESP-IDF's weak default. Runs in the lwIP task for every NTP answer.
extern "C" void sntp_sync_time(struct timeval *now) {
  ClockFloor floor;
  floor.build = kBuildFloor;
  floor.verified = clockFloor.load();
  if (!acceptsNetworkTime(now->tv_sec, floor) || settimeofday(now, nullptr) != 0) {
    clockRefused.store(true);
    return;
  }
  clockTrusted.store(true);
  clockAnswered.store(true);
}

void HeapLowWater::start() {
  if (active_ || heapMonitor.test_and_set(std::memory_order_acquire)) return;
  active_ = heap_caps_monitor_local_minimum_free_size_start() == ESP_OK;
  if (!active_) heapMonitor.clear(std::memory_order_release);
}

uint32_t HeapLowWater::finish() {
  if (!active_) return kHeapUnmeasured;
  const uint32_t minimum = heap_caps_get_minimum_free_size(kHeapCaps);
  heap_caps_monitor_local_minimum_free_size_stop();
  active_ = false;
  heapMonitor.clear(std::memory_order_release);
  return minimum;
}

bool valid(const Credentials &c) {
  if (!memchr(c.endpoint, 0, sizeof(c.endpoint)) || !memchr(c.gateway, 0, sizeof(c.gateway)) ||
      c.bearer[43] || !fort::iot::identifier(c.gateway) || !validEndpoint(c.endpoint)) return false;
  for (size_t i = 0; i < 43; ++i) {
    const char ch = c.bearer[i];
    if (!((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
          (ch >= '0' && ch <= '9') || ch == '_' || ch == '-')) return false;
  }
  return true;
}
bool valid(const WifiSettings &s) {
  if (!memchr(s.ssid, 0, sizeof(s.ssid)) || !memchr(s.password, 0, sizeof(s.password))) return false;
  const size_t length = strlen(s.password);
  if (!s.ssid[0] && length) return false;
  if (length && length < 8) return false;
  for (const unsigned char *p = reinterpret_cast<const unsigned char *>(s.password); *p; ++p) {
    if (*p < 32 || *p > 126 || (length == 64 && !isxdigit(*p))) return false;
  }
  return true;
}
bool init() {
  // Nothing from before a restart is valid. The bootloader reloads this memory
  // on every reset except deep-sleep wake, which the Gateway does not use; the
  // storage task then reads both tables from flash.
  for (auto &entry : verifiedIdentity) entry.seen.store(false);
  for (auto &intent : intents) intent = {};
  mutex = xSemaphoreCreateMutex();
  cardQueryMutex = xSemaphoreCreateMutex();
  cardDone = xSemaphoreCreateBinary();
  return mutex && cardQueryMutex && cardDone;
}
bool start() {
  return mutex && xTaskCreatePinnedToCore(task, "gw-website", 9216, nullptr, 1, nullptr, 0) == pdPASS;
}
bool save(const Credentials &s) {
  if (!valid(s)) return false;
  auto update = std::unique_ptr<SettingsUpdate>(new (std::nothrow) SettingsUpdate);
  if (update) update->credentials = s;
  return enqueueSettings(std::move(update));
}
bool save(const WifiSettings &s) {
  if (!valid(s)) return false;
  auto update = std::unique_ptr<SettingsUpdate>(new (std::nothrow) SettingsUpdate);
  if (update) { update->wifi = s; update->kind = SettingsUpdate::Kind::Psk; }
  return enqueueSettings(std::move(update));
}
bool saveEnterprise(std::unique_ptr<enterprise::Profile> profile) {
  if (profile && !profile->valid()) return false;
  auto update = std::unique_ptr<SettingsUpdate>(new (std::nothrow) SettingsUpdate);
  if (update) { update->kind = SettingsUpdate::Kind::Enterprise; update->enterprise = std::move(profile); }
  return enqueueSettings(std::move(update));
}
bool saveWebsiteCa(std::unique_ptr<WebsiteCa> certificate) {
  if (certificate && !enterprise::pemText(certificate->pem, sizeof(certificate->pem))) return false;
  auto update = std::unique_ptr<SettingsUpdate>(new (std::nothrow) SettingsUpdate);
  if (!update) return false;
  update->kind = SettingsUpdate::Kind::WebsiteCa;
  if (certificate) {
    const size_t length = strlen(certificate->pem) + 1;
    update->websiteCa.reset(new (std::nothrow) char[length]);
    if (!update->websiteCa) return false;
    memcpy(update->websiteCa.get(), certificate->pem, length);
  }
  return enqueueSettings(std::move(update));
}
bool setClock(uint64_t unixSeconds) {
  if (unixSeconds < kSaneUtc || unixSeconds > UINT32_MAX || unixSeconds < utc()) return false;
  timeval now{static_cast<time_t>(unixSeconds), 0};
  if (settimeofday(&now, nullptr) != 0) return false;
  clockTrusted.store(true);
  if (mutex) { Lock lock; published.clockSource = clockSourceName(ClockSource::Operator); }
  return true;
}
bool saveNtpHost(const char *host) {
  const size_t length = strnlen(host, kNtpHostCapacity);
  if (length == kNtpHostCapacity || (length && !enterprise::hostname(host, length))) return false;
  auto update = std::unique_ptr<SettingsUpdate>(new (std::nothrow) SettingsUpdate);
  if (update) {
    update->kind = SettingsUpdate::Kind::NtpHost;
    memcpy(update->ntpHost, host, length + 1);
  }
  return enqueueSettings(std::move(update));
}
uint32_t trustedUtc() { return utc(); }
bool requestEnterpriseLearn(const char *ssid) {
  if (learnRequest.load(std::memory_order_acquire)) return false;
  memset(learnSsid, 0, sizeof(learnSsid));
  if (ssid && ssid[0]) {
    if (!enterprise::ssidText(ssid, strnlen(ssid, sizeof(learnSsid)) + 1) || strlen(ssid) >= sizeof(learnSsid)) return false;
    memcpy(learnSsid, ssid, strlen(ssid));
  }
  learnRequest.store(true, std::memory_order_release);
  return true;
}
void refresh() {
  if (mutex) { Lock lock; ++revision; }
}
bool view(View &out) {
  if (!mutex) return false;
  Lock lock;
  out = published;
  return true;
}
bool queryCard(uint32_t generation, uint16_t node, Card &card) {
  if (!cardQueryMutex || xSemaphoreTake(cardQueryMutex, pdMS_TO_TICKS(75)) != pdTRUE) return false;
  xSemaphoreTake(cardDone, 0);
  uint32_t ticket;
  {
    Lock lock;
    query.generation = generation;
    query.node = node;
    ticket = ++query.ticket;
  }
  wakeWebsiteStorage();
  bool found = false;
  if (xSemaphoreTake(cardDone, pdMS_TO_TICKS(150)) == pdTRUE) {
    Lock lock;
    if (query.answered == ticket && query.card.node == node) {
      card = query.card;
      found = true;
    }
  }
  {
    Lock lock;
    if (query.ticket == ticket) query.node = 0;
  }
  xSemaphoreGive(cardQueryMutex);
  return found;
}

void nodeView(uint32_t generation, const ClientState &c, NodeView &out) {
  if (!mutex || !nodeId(c.id)) return;
  bool bound;
  {
    Lock lock;
    bound = bindings.generation == generation && bindings.rows[c.id].length;
  }
  if (bound) queryCard(generation, c.id, out.card);
  Lock lock;
  out.quarantinedRecords = quarantine[c.id].count;
  out.quarantineTag = quarantine[c.id].tag;
  out.quotaNotAdmitted = quotaRefusals[c.id];
  if (!out.card.node) {
    if (pendingLocked(c.id, generation)) out.forwarding = "binding_pending";
    return;
  }
  out.fingerprint = fingerprint(out.card, c);
  out.lastForward = forwards[c.id].at;
  out.forwarding = pendingLocked(c.id, generation) ? "binding_pending" :
      !strcmp(out.fingerprint, "mismatch") ? "fingerprint_mismatch" :
      forwards[c.id].state ? forwards[c.id].state : published.online ? "ready" : "website_offline";
}
bool candidate(unsigned index, Card &out) {
  if (!mutex) return false;
  Lock lock;
  return candidateLocked(index, out);
}
bool ownsOutbox() {
  if (!mutex) return false;
  Lock lock;
  return published.credentialsConfigured || published.settingsPending;
}

void storageInit() {
  nvsReady = nvs_flash_init_partition(kPartition) == ESP_OK;
  Preferences prefs;
  if (!nvsReady) { setState("storage_error", false, "website_nvs_unavailable"); return; }
  if (!prefs.begin(kNamespace, true, kPartition)) return;  // First boot.
  Credentials remote;
  WifiSettings sta;
  SecretGuard remoteGuard{&remote, sizeof(remote)}, staGuard{&sta, sizeof(sta)};
  if (prefs.getBytesLength(kCredentials) != sizeof(remote) ||
      prefs.getBytes(kCredentials, &remote, sizeof(remote)) != sizeof(remote) || !valid(remote)) remote = {};
  if (prefs.getBytesLength(kWifi) != sizeof(sta) ||
      prefs.getBytes(kWifi, &sta, sizeof(sta)) != sizeof(sta) || !valid(sta)) sta = {};
  std::unique_ptr<enterprise::Profile> savedEnterprise;
  const size_t enterpriseBytes = prefs.getBytesLength(kEnterprise);
  if (enterpriseBytes == sizeof(enterprise::Profile) || enterpriseBytes == enterprise::kV1Bytes) {
    savedEnterprise.reset(new (std::nothrow) enterprise::Profile);
    if (savedEnterprise && (prefs.getBytes(kEnterprise, savedEnterprise.get(), enterpriseBytes) != enterpriseBytes ||
                            !(enterpriseBytes == enterprise::kV1Bytes ? savedEnterprise->upgradeV1()
                                                                       : savedEnterprise->valid())))
      savedEnterprise.reset();
  }
  std::unique_ptr<char[]> savedCa;
  const size_t caLength = prefs.getBytesLength(kWebsiteCa);
  if (caLength && caLength <= enterprise::kPemCapacity) {
    savedCa.reset(new (std::nothrow) char[caLength]);
    if (savedCa && (prefs.getBytes(kWebsiteCa, savedCa.get(), caLength) != caLength ||
                    !enterprise::pemText(savedCa.get(), caLength))) savedCa.reset();
  }
  char savedNtp[kNtpHostCapacity]{};
  const size_t ntpLength = prefs.getBytesLength(kNtpHost);
  if (ntpLength > 1 && ntpLength <= sizeof(savedNtp) &&
      (prefs.getBytes(kNtpHost, savedNtp, ntpLength) != ntpLength ||
       !enterprise::hostname(savedNtp, strnlen(savedNtp, sizeof(savedNtp))))) savedNtp[0] = '\0';
  savedNtp[sizeof(savedNtp) - 1] = '\0';
  // Runs once at boot on the storage owner task. A temporary heap block keeps
  // these 3 KB off both its 8 KB stack and the DRAM that website TLS needs.
  struct InitScratch { BindingIndex cached; IntentRef storedIntents[kLastNode + 1]; };
  std::unique_ptr<InitScratch> scratchInit(new (std::nothrow) InitScratch());
  if (!scratchInit) { setState("storage_error", false, "website_init_no_memory"); return; }
  BindingIndex &cached = scratchInit->cached;
  auto &storedIntents = scratchInit->storedIntents;
  const uint32_t scope = credentialScope(remote);
  if (valid(remote) && !loadBindingIndex(kBindingFile, scope, cached)) {
    const size_t n = prefs.getBytesLength(kCache);
    Buffer legacy;
    if (n && n <= kMaxCache && legacy.reserve(n) && prefs.getBytes(kCache, legacy.data.get(), n) == n &&
        validCache(legacy.data.get(), n, scope)) {
      File stage = LittleFS.open(kBindingTemp, "w");
      if (stage && stage.write(legacy.data.get(), n) == n) {
        stage.close();
        if (loadBindingIndex(kBindingTemp, scope, cached) && !activateBindings())
          cached = {};
      } else if (!stage) {
        suspectOutboxFiles();
      }
    }
  }
  for (uint16_t id = 2; id <= kLastNode; ++id) {
    char key[10]; keyFor(key, 'i', id);
    Intent entry{};
    if (prefs.isKey(key) && prefs.getBytes(key, &entry, sizeof(entry)) == sizeof(entry) &&
        entry.unbind <= 1 && memchr(entry.device, 0, sizeof(entry.device)) &&
        fort::iot::identifier(entry.device))
      storedIntents[id] = {entry.generation, entry.scope, true};
  }
  prefs.end();
  // Earlier versions kept up to 24,000 bytes of bindings in NVS. Once the file
  // is in use, that copy only takes the space that settings and identities need.
  bool removed = false;
  if (cached.loaded && removeSetting(kCache, removed) && removed)
    Serial.println("[Website] old copy of the bindings removed from NVS");
  Lock lock;
  credentials = remote; wifi = sta;
  memcpy(ntpHost, savedNtp, sizeof(ntpHost));
  ++ntpRevision;
  publishEnterprise(savedEnterprise.get());
  published.websiteCaConfigured = bool(savedCa);
  nextEnterprise = std::move(savedEnterprise);
  nextWebsiteCaInvalid = caLength && !savedCa;
  nextWebsiteCa = std::move(savedCa);
  ++enterpriseRevision; ++websiteCaRevision;
  activeScope = credentialScope(remote);
  ++configRevision; ++wifiRevision; ++revision;
  published.credentialsConfigured = valid(remote);
  published.wifiConfigured = sta.ssid[0];
  bindings = cached;
  memcpy(intents, storedIntents, sizeof(intents));
}

bool saveIntent(uint16_t node, uint32_t generation, const char *device) {
  if (!nodeId(node) || !fort::iot::identifier(device)) return false;
  Intent intent{};
  intent.generation = generation;
  strlcpy(intent.device, device, sizeof(intent.device));
  {
    Lock lock;
    if (!published.credentialsConfigured) return false;
    Card current;
    if (bindingLocked(generation, node, current) && strcmp(current.identity.device, device)) return false;
    intent.scope = activeScope;
  }
  char key[10]; keyFor(key, 'i', node);
  if (!writeVerified(key, &intent, sizeof(intent))) return false;
  Lock lock;
  intents[node] = {intent.generation, intent.scope, true};
  ++revision;
  return true;
}

bool cancelIntent(uint16_t node) {
  if (!nodeId(node)) return false;
  {
    Lock lock;
    if (!intents[node].present) return true;
  }
  char key[10]; keyFor(key, 'i', node);
  Preferences prefs;
  if (!prefs.begin(kNamespace, false, kPartition) || !prefs.remove(key) || prefs.isKey(key)) return false;
  Lock lock;
  intents[node] = {};
  ++revision;
  return true;
}

bool bindingKnown(uint16_t node, uint32_t generation) {
  Lock lock;
  Card current;
  return boundLocked(generation, node, current) != Bound::Unknown;
}

const char *unassign(uint16_t node, uint32_t generation) {
  constexpr const char *kFailed = "website_unbind_intent_write_failed";
  if (!nodeId(node)) return kFailed;
  Intent intent{};
  Removal action;
  {
    Lock lock;
    Card current;
    action = removal(boundLocked(generation, node, current), pendingLocked(node, generation));
    intent.generation = generation;
    intent.scope = activeScope;
    intent.unbind = 1;
    if (action == Removal::UnbindCard) {
      strlcpy(intent.device, current.identity.device, sizeof(intent.device));
    }
  }
  if (action == Removal::Refuse) return "website_binding_not_known";
  if (action == Removal::DropRequest) return cancelIntent(node) ? nullptr : kFailed;
  char key[10]; keyFor(key, 'i', node);
  if (action == Removal::UnbindRequested) {
    // A bind could already be in flight while the operator unassigns. Keep an
    // unbind intent for the same device until a subsequent sync confirms it.
    Intent previous{};
    Preferences prefs;
    if (!prefs.begin(kNamespace, true, kPartition) ||
        prefs.getBytes(key, &previous, sizeof(previous)) != sizeof(previous) ||
        !memchr(previous.device, 0, sizeof(previous.device)) ||
        !fort::iot::identifier(previous.device)) return kFailed;
    strlcpy(intent.device, previous.device, sizeof(intent.device));
  }
  if (!writeVerified(key, &intent, sizeof(intent))) return kFailed;
  Lock lock;
  intents[node] = {intent.generation, intent.scope, true};
  ++revision;
  return nullptr;
}

void reportFingerprint(uint16_t node, uint32_t generation, uint32_t fingerprint) {
  if (!nodeId(node)) return;
  reports[node].generation.store(generation);
  reports[node].fingerprint.store(fingerprint);
  reports[node].seen.store(true);
}

bool knownFingerprint(uint16_t node, uint32_t generation, uint32_t &fingerprint) {
  if (!nodeId(node)) return false;
  const auto &source = reports[node].seen.load() ? reports[node] : verifiedIdentity[node];
  if (!source.seen.load()) return false;
  fingerprint = source.generation.load() == generation ? source.fingerprint.load() : 0;
  return true;
}

bool loadIdentity(uint16_t node) {
  auto &entry = verifiedIdentity[node];
  if (entry.seen.load()) return true;
  if (!nvsReady) return false;
  char key[10];
  keyFor(key, 'f', node);
  nvs_handle_t nvs;
  if (nvs_open_from_partition(kPartition, kNamespace, NVS_READWRITE, &nvs) != ESP_OK) return false;
  uint8_t value[8];
  size_t size = sizeof(value);
  const esp_err_t result = nvs_get_blob(nvs, key, value, &size);
  nvs_close(nvs);
  if (result == ESP_OK && size == sizeof(value)) entry.publish({get32(value), get32(value + 4), true});
  else if (result == ESP_ERR_NVS_NOT_FOUND) entry.publish({0, 0, true});
  else return false;
  return true;
}

bool saveIdentity(Outbox &outbox, uint16_t node, uint32_t generation, uint32_t fingerprint) {
  if (!loadIdentity(node)) return false;
  auto &entry = verifiedIdentity[node];
  if (entry.holds(generation, fingerprint)) return true;
  // First identity of this node under this credential: its earlier records
  // carry no tag. Attach before saving, so that a power loss repeats the step.
  const bool known = entry.generation.load() == generation && entry.fingerprint.load();
  // It also has to be repeated while the outbox is offline.
  if (!known) {
    uint32_t attached = 0;
    const bool complete = outbox.attachUntagged(node, generation, fingerprint, attached);
    if (attached) {
      char message[96];
      snprintf(message, sizeof(message), "first identity attached: node=%u tag=%08lx records=%lu%s", unsigned(node),
               (unsigned long)fingerprint, (unsigned long)attached, complete ? "" : ", storage error, repeated");
      logEvent(message);
    }
    if (!complete) return false;
  }
  char key[10];
  keyFor(key, 'f', node);
  if (!rememberIdentity(entry, generation, fingerprint, [&](const void *value, size_t size) {
    return writeVerified(key, value, size);
  })) return false;
  Lock lock;
  holds.retryNode(node);
  windowDirty = true;
  return true;
}

bool tagAdmission(Outbox &outbox, StoredRecord &record, bool reportsIdentity) {
  if (!nodeId(record.client)) return true;
  const uint16_t node = record.client;
  const auto &latest = reports[node];
  if (latest.seen.load() && latest.generation.load() == record.generation) {
    const uint32_t current = latest.fingerprint.load();
    if (!saveIdentity(outbox, node, record.generation, current)) return false;
    if (!reportsIdentity) record.identityTag = current;
    return true;
  }
  if (reportsIdentity) return saveIdentity(outbox, node, record.generation, record.identityTag);
  if (!loadIdentity(node)) return false;
  const auto &saved = verifiedIdentity[node];
  record.identityTag = saved.generation.load() == record.generation ? saved.fingerprint.load() : 0;
  return true;
}
void noteQuota(uint16_t node) {
  if (!nodeId(node)) return;
  Lock lock;
  ++quotaRefusals[node];
}
const char *archiveQuarantineReason(Outbox &outbox, const StoredRecord &record, uint32_t generation, uint32_t &tag) {
  tag = record.identityTag;
  SlotState state;
  if (!nodeId(record.client) || !outbox.readState(record.sequence, state) || state.retired != Retired::None)
    return nullptr;
  if (state.attachment) tag = state.attachment;
  Lock lock;
  return quarantineReason(record, state, generation,
                     bindings.generation == generation ? bindings.tags[record.client] : 0);
}

bool requestQuarantine(QuarantineAction action, uint16_t node, const char *device) {
  if (!mutex || (action != QuarantineAction::List && !nodeId(node)) ||
      (action == QuarantineAction::Attach && !fort::iot::identifier(device))) return false;
  Lock lock;
  if (quarantineJob.pending) return false;
  quarantineJob.action = action;
  quarantineJob.node = node;
  if (device) strlcpy(quarantineJob.device, device, sizeof(quarantineJob.device));
  quarantineJob.pending = true;
  wakeWebsiteStorage();
  return true;
}

void resolveQuarantine(Outbox &outbox, uint32_t generation, const QuarantineJob &job) {
  // Storage task only. Attach validates the archived bytes against this card
  // without keeping a card and event on the storage task's stack.
  Card &target = storageCard;
  fort::iot::Event &event = storageEvent;
  uint32_t tags[kLastNode + 1]{};
  uint32_t attachment = 0;
  {
    Lock lock;
    if (bindings.generation == generation) memcpy(tags, bindings.tags, sizeof(tags));
    if (job.action == QuarantineAction::Attach) {
      if (bindingLocked(generation, job.node, target) && !strcmp(target.identity.device, job.device))
        attachment = target.fingerprint;
    }
  }
  if (job.action == QuarantineAction::Attach && !attachment) {
    logEvent("website-attach refused: named card does not match verified binding");
    Serial.println("OUTPUT: website-attach refused: the named card is not the node's verified binding");
    return;
  }
  uint32_t count = 0, errors = 0, incompatible = 0;
  const uint32_t first = outbox.consumed();
  for (uint64_t seq = uint64_t(first) + 1; seq <= outbox.lastSequence(); ++seq) {
    if ((seq - first) % 64 == 0) vTaskDelay(1);
    SlotState state;
    if (!outbox.readState(uint32_t(seq), state)) { ++errors; continue; }
    if (state.retired != Retired::None) continue;
    StoredRecord record;
    if (!outbox.read(uint32_t(seq), record)) { ++errors; continue; }
    if (!nodeId(record.client) || (job.node && record.client != job.node)) continue;
    const char *reason = quarantineReason(record, state, generation, tags[record.client]);
    if (!reason) continue;
    if (job.action == QuarantineAction::List) {
      Serial.printf("OUTPUT: sequence=%lu node=%u tag=%08lx reason=%s\n", (unsigned long)seq,
                    unsigned(record.client), (unsigned long)(state.attachment ? state.attachment : record.identityTag),
                    reason);
    } else {
      const bool compatible = job.action != QuarantineAction::Attach || buildDurableEvent(record, target.identity, event);
      if (!compatible) ++incompatible;
      const Resolution result = resolveQuarantined(outbox, record, state, generation, tags[record.client],
          attachment, job.action == QuarantineAction::Discard, compatible);
      if (result == Resolution::StorageError) ++errors;
      if (result != Resolution::Applied) continue;
    }
    ++count;
  }
  const char *action = job.action == QuarantineAction::Attach ? "website-attach" :
      job.action == QuarantineAction::Discard ? "website-discard" : "website-quarantine";
  Serial.printf("OUTPUT: %s node=%u records=%lu storage_errors=%lu\n", action, unsigned(job.node),
                (unsigned long)count, (unsigned long)errors);
  if (incompatible)
    Serial.printf("OUTPUT: %lu record(s) still quarantined: record_profile_mismatch\n", (unsigned long)incompatible);
  if (job.action != QuarantineAction::List) {
    char message[112];
    if (job.action == QuarantineAction::Attach)
      snprintf(message, sizeof(message), "%s node=%u tag=%08lx records=%lu storage_errors=%lu", action,
               unsigned(job.node), (unsigned long)attachment, (unsigned long)count, (unsigned long)errors);
    else
      snprintf(message, sizeof(message), "%s node=%u records=%lu storage_errors=%lu", action, unsigned(job.node),
               (unsigned long)count, (unsigned long)errors);
    logEvent(message);
    Lock lock;
    windowDirty = true;
  }
}

void storageTick(Outbox &outbox, MakeFile makeFile) {
  {
    Lock lock;
    if (query.node && query.answered != query.ticket) {
      query.card = {};
      if (!bindingLocked(query.generation, query.node, query.card)) query.card = {};
      query.answered = query.ticket;
      xSemaphoreGive(cardDone);
    }
  }
  std::unique_ptr<SettingsUpdate> update;
  PendingCache persist;
  uint32_t cacheRevision = 0, bindRevision = 0;
  uint16_t bindNode = 0;
  HeapTurn fileTurn(heapAdmission(), HeapUser::Pairing);
  {
    Lock lock;
    update = std::move(settingsUpdate);
    // Creating the Client file needs the pairing tables. Without the turn the
    // request stays for the next tick; this task never waits for it.
    if (wantBindNode && fileTurn.enter()) {
      bindNode = wantBindNode;
      wantBindNode = 0;
    }
    bindRevision = revision;
    if (cachePending) {
      persist = std::move(pendingCache);
      cacheRevision = pendingRevision;
    }
  }
  if (update) {
    bool changed = false, ok = false;
    using Kind = SettingsUpdate::Kind;
    switch (update->kind) {
      case Kind::Psk:
        ok = writeVerified(kWifi, &update->wifi, sizeof(wifi), true, &changed);
        break;
      case Kind::Credentials:
        ok = writeVerified(kCredentials, &update->credentials, sizeof(credentials), true, &changed);
        break;
      case Kind::Enterprise:
        ok = update->enterprise ? writeVerified(kEnterprise, update->enterprise.get(), sizeof(enterprise::Profile), true, &changed) :
                                 removeSetting(kEnterprise, changed);
        break;
      case Kind::WebsiteCa:
        ok = update->websiteCa ? writeVerified(kWebsiteCa, update->websiteCa.get(), strlen(update->websiteCa.get()) + 1, false, &changed) :
                                removeSetting(kWebsiteCa, changed);
        break;
      case Kind::NtpHost:
        ok = update->ntpHost[0] ? writeVerified(kNtpHost, update->ntpHost, strlen(update->ntpHost) + 1, false, &changed) :
                                  removeSetting(kNtpHost, changed);
        break;
    }
    Lock lock;
    published.settingsPending = false;
    strlcpy(published.settingsResult, ok ? "saved" : "settings_write_or_readback_failed",
            sizeof(published.settingsResult));
    if (ok && changed) {
      if (update->kind == Kind::Psk) {
        wifi = update->wifi;
        published.wifiConfigured = wifi.ssid[0];
        ++wifiRevision;
      } else if (update->kind == Kind::Enterprise) {
        publishEnterprise(update->enterprise.get());
        nextEnterprise = std::move(update->enterprise);
        ++enterpriseRevision;
      } else if (update->kind == Kind::WebsiteCa) {
        published.websiteCaConfigured = bool(update->websiteCa);
        nextWebsiteCa = std::move(update->websiteCa);
        nextWebsiteCaInvalid = false;
        ++websiteCaRevision;
      } else if (update->kind == Kind::NtpHost) {
        memcpy(ntpHost, update->ntpHost, sizeof(ntpHost));
        ++ntpRevision;
      } else {
        const uint32_t scope = credentialScope(update->credentials);
        if (activeScope != scope) {
          bindings = {};
          candidates = {};
          for (auto &node : forwards) node = {};
        }
        credentials = update->credentials;
        activeScope = scope;
        published.credentialsConfigured = true;
        ++configRevision;
      }
      published.online = false;
      ++revision;
    }
  }
  if (cacheRevision) {
    static BindingIndex verified;
    const bool intact = loadBindingIndex(persist.changed ? kBindingTemp : kBindingFile, persist.scope, verified);
    Lock lock;
    cachePending = false;
    if (cacheRevision == revision) {
      if (intact && (!persist.changed || activateBindings())) {
        if (!persist.changed) verified.profiles = bindings.profiles;
        bindings = verified;
        candidates = std::move(persist.candidates);
        published.candidatesUnavailable = persist.candidatesUnavailable;
        published.candidatesTruncated = persist.candidatesTruncated;
        syncedLocked(cacheRevision);
      } else {
        cacheFailed = true;
        strlcpy(published.state, "sync_error", sizeof(published.state));
        strlcpy(published.error, "binding_cache_write_or_readback_failed", sizeof(published.error));
      }
    }
  }
  if (bindNode) {
    char key[10]; keyFor(key, 'i', bindNode);
    BindingJob job;
    job.node = bindNode;
    job.revision = bindRevision;
    Preferences prefs;
    if (prefs.begin(kNamespace, true, kPartition) &&
        prefs.getBytesLength(key) == sizeof(job.intent) &&
        prefs.getBytes(key, &job.intent, sizeof(job.intent)) == sizeof(job.intent) &&
        job.intent.unbind <= 1 && memchr(job.intent.device, 0, sizeof(job.intent.device)) &&
        fort::iot::identifier(job.intent.device)) {
      prefs.end();
      bool eligible = false;
      BindIntent action = BindIntent::NodeOccupied;
      NetworkStatus gateway;
      if (status(gateway)) {
        Lock lock;
        eligible = pendingLocked(bindNode, gateway.generationTag) && published.online &&
            gateway.generationTag == job.intent.generation &&
            activeScope == job.intent.scope && bindRevision == revision;
        if (eligible) {
          Card current;
          const Bound bound = boundLocked(job.intent.generation, bindNode, current);
          const bool sameDevice = bound == Bound::Yes && !strcmp(current.identity.device, job.intent.device);
          action = bindIntent(job.intent.unbind, bound, sameDevice);
        }
      }
      if (eligible && action == BindIntent::AlreadySatisfied) cancelIntent(bindNode);
      else if (eligible && action == BindIntent::Send) {
        if (!job.intent.unbind) {
          job.file.reset(new (std::nothrow) PairingReply);
          if (job.file) job.error = makeFile(bindNode, job.intent.generation, *job.file);
        }
        Lock lock;
        bindingReply = std::move(job);
      } else if (eligible && action == BindIntent::NodeOccupied) forwardState(bindNode, "bind_card_unavailable");
    }
  }
  fileTurn.leave();
  uint32_t generation = 0;
  NetworkStatus gateway;
  if (status(gateway) && gateway.configured) generation = gateway.generationTag;

  // A live report is eventually persisted even if that node has no durables.
  // Scan for one changed identity per tick to bound storage work.
  for (uint16_t n = 2; n <= kLastNode; ++n) {
    const uint16_t node = identityNext;
    identityNext = node == kLastNode ? 2 : node + 1;
    if (!reports[node].seen.load()) continue;
    const uint32_t reportedGeneration = reports[node].generation.load();
    const uint32_t tag = reports[node].fingerprint.load();
    if (verifiedIdentity[node].holds(reportedGeneration, tag)) continue;
    if (!saveIdentity(outbox, node, reportedGeneration, tag)) {
      Lock lock;
      strlcpy(published.error, outbox.online() ? "fingerprint_write_or_readback_failed" : "outbox_offline",
              sizeof(published.error));
    }
    break;
  }
  static uint64_t nextDiagnosticsRead = 0;
  if (!diagnosticsLoaded && seconds() >= nextDiagnosticsRead && !loadDiagnostics()) {
    nextDiagnosticsRead = seconds() + 5;
    Lock lock;
    strlcpy(published.error, "delivery_diagnostics_read_failed", sizeof(published.error));
  }
  QuarantineJob operation;
  Completion finished;
  {
    Lock lock;
    if (!inFlight) {
      operation = quarantineJob;
      quarantineJob = {};
      quarantineBusy = operation.pending;
    }
    finished = completion;
  }
  if (!outbox.online()) {
    if (operation.pending) {
      Serial.println("OUTPUT: quarantine action unavailable: outbox storage is offline");
      Lock lock;
      quarantineBusy = false;
    }
    return;
  }
  if (operation.pending) {
    resolveQuarantine(outbox, generation, operation);
    Lock lock;
    quarantineBusy = false;
    if (operation.action != QuarantineAction::List) windowCount = 0;
  }

  // The record was moved or released in the meantime; its copy is sent again.
  if (finished.sequence && finished.sequence <= outbox.consumed()) {
    Lock lock;
    completion = {};
    finished = {};
    windowDirty = true;
  }
  static uint64_t nextWriteTry = 0, nextScan = 0;
  const uint64_t now = seconds();
  if (const char *renewed = outbox.renew(now)) logEvent(renewed);
  if (finished.sequence && now >= nextWriteTry) {
    const bool ok = writeResult(outbox, finished.sequence, finished.kind, finished.profileMismatch, [&] {
      return finished.kind != Retired::Rejected || persistRejection(finished);
    });
    Lock lock;
    if (ok) {
      if (finished.profileMismatch) {
        // The cards can have changed while this write failed.
        if (nextWriteTry) bindings.profiles = {};
        forwards[finished.node].state = "record_profile_mismatch";
      } else if (finished.kind == Retired::Accepted) {
        published.lastForward = utc();
        forwards[finished.node].at = published.lastForward;
        forwards[finished.node].state = "forwarded";
      } else {
        published.skippedRecords = savedDiagnostics.rejected;
        published.parkedSequence = finished.sequence;
        strlcpy(published.lastRejectedEvent, finished.event, sizeof(published.lastRejectedEvent));
        strlcpy(published.lastRejectedCode, finished.code, sizeof(published.lastRejectedCode));
        forwards[finished.node].state = "rejected_by_website";
      }
      completion = {};
      windowCount = 0;
      windowDirty = true;
      nextWriteTry = 0;
    } else {
      strlcpy(published.error, "outbox_completion_readback_failed", sizeof(published.error));
      nextWriteTry = now + 5;
    }
  }

  static uint32_t examinedLast = 0, examinedGeneration = 0;
  bool refill;
  {
    Lock lock;
    refill = windowDirty;
    windowDirty = false;
  }
  if (!refill && outbox.lastSequence() == examinedLast && generation == examinedGeneration && now < nextScan)
    return;
  examinedLast = outbox.lastSequence();
  examinedGeneration = generation;
  nextScan = now + 5;

  // Read disposition before payload. The sequence-keyed marker survives
  // reboot, and cannot be mistaken for the next record at this ring position.
  const uint32_t cursor = outbox.consumed();
  uint32_t release = cursor;
  uint32_t lost = 0, contiguousLost = 0;
  // Only the storage task scans the outbox and publishes these working copies.
  static ForwardingWindow found;
  static QuarantineCount counts[kLastNode + 1];
  static uint32_t tags[kLastNode + 1];
  static bool eligible[kLastNode + 1];
  for (auto &entry : counts) entry = {};
  memset(tags, 0, sizeof(tags));
  memset(eligible, 0, sizeof(eligible));
  // Records that cannot be sent now, with only finished ones before them.
  uint32_t stuck[kWindow];
  uint8_t stuckCount = 0;
  bool leading = true, damagedState = false;
  Backlog backlog;
  uint32_t awaitingMarker = 0, pinnedSequence = 0;
  uint16_t pinnedNode = 0, awaitingNode = 0;
  const char *pinnedReason = nullptr;
  const bool crowded = outbox.unconsumed() >= outbox.capacity() / 2;
  bool recheck = false, cardTried = false, cardRead = false;
  ProfileRecheck::Pass profilePass;
  {
    Lock lock;
    recheck = generation && bindings.loaded && bindings.generation == generation;
    found.begin(holds.round());
    awaitingMarker = completion.sequence;
    awaitingNode = completion.node;
    for (uint16_t id = 2; id <= kLastNode; ++id) {
      if (!bindings.tags[id] || bindings.generation != generation) continue;
      tags[id] = bindings.tags[id];
      eligible[id] = !holds.nodeHeld(id) && !pendingLocked(id, generation);
    }
  }
  for (uint64_t seq = uint64_t(cursor) + 1; seq <= examinedLast; ++seq) {
    if ((seq - cursor) % 64 == 0) vTaskDelay(1);
    const bool head = seq == uint64_t(release) + 1;
    if (seq == awaitingMarker) {
      leading = false;
      if (head && crowded) {
        pinnedSequence = uint32_t(seq);
        pinnedNode = awaitingNode;
        pinnedReason = "completion_pending";
      }
      continue;
    }
    SlotState recordState;
    const SlotRead disposition = outbox.inspectState(uint32_t(seq), recordState);
    if (disposition != SlotRead::Valid) {
      if (disposition == SlotRead::IoError) profilePass.failed = true;
      if (disposition == SlotRead::Damaged && !damagedState) {
        damagedState = true;
        // After a failed read LittleFS can give wrong bytes from its cache as
        // good ones. Read again from the flash before the row is written.
        suspectOutboxFiles();
        if (outbox.noteDamagedState(uint32_t(seq)))
          Serial.printf("[Outbox] state row of record %lu was damaged and is written again\n", (unsigned long)seq);
      }
      leading = false;
      if (head) {
        pinnedSequence = uint32_t(seq);
        pinnedReason = "disposition_unreadable";
        StoredRecord record;
        if (outbox.inspect(uint32_t(seq), record) == SlotRead::Valid) pinnedNode = record.client;
      }
      continue;
    }
    if (recordState.retired == Retired::None) {
      StoredRecord record;
      const SlotRead result = outbox.inspect(uint32_t(seq), record);
      if (result != SlotRead::Valid) leading = false;
      if (result == SlotRead::IoError) profilePass.failed = true;
      if (head && result != SlotRead::Valid) {
        pinnedSequence = uint32_t(seq);
        pinnedReason = result == SlotRead::Damaged ? "slot_damaged" : "slot_read_error";
      }
      if (result == SlotRead::Damaged) {
        if (recordState.failedReads < 3) suspectOutboxFiles();  // as above; each opening writes to the flash
        outbox.noteDamaged(uint32_t(seq), recordState, now);
      } else if (result == SlotRead::Valid && nodeId(record.client)) {
        if (recordState.failedReads) {
          recordState.failedReads = 0;
          recordState.failedOnTwoBoots = false;
          if (!outbox.updateState(uint32_t(seq), recordState)) continue;
        }
        const auto node = record.client;
        fort::lora_app::Record content;
        if (fort::lora_app::decode(record.bytes, record.length, content)) backlog.waiting(node, content.captured);
        // Only this task changes `bindings`, so it reads them without the lock.
        if (recheck && recordState.profileMismatch && bindings.profiles.checks(node, profilePass)) {
          const Resolution result = recheckProfile(outbox, record, recordState, generation, tags[node], [&] {
            if (!cardTried) {  // one Client in each scan, so one card
              cardTried = true;
              Lock lock;
              cardRead = bindingLocked(generation, node, storageCard);
              if (!cardRead) profilePass.failed = true;
            }
            return cardRead && buildDurableEvent(record, storageCard.identity, storageEvent);
          });
          if (result == Resolution::Applied) ++profilePass.released;
          else if (result == Resolution::StorageError) profilePass.failed = true;
        }
        const char *reason = quarantineReason(record, recordState, generation, tags[node]);
        if (leading) {
          Lock lock;
          leading = stuckCount < kWindow && (reason || !eligible[node] || holds.waits(record, now));
          if (leading) stuck[stuckCount++] = uint32_t(seq);
        }
        if (head && (reason || crowded)) {
          pinnedSequence = uint32_t(seq);
          pinnedNode = node;
          pinnedReason = reason ? reason : !tags[node] ? "binding_unavailable" :
              !eligible[node] ? "node_held" : "awaiting_delivery";
        }
        if (reason) {
          ++backlog.quarantined;
          ++counts[node].count;
          counts[node].tag = recordState.attachment ? recordState.attachment : record.identityTag;
        } else if (eligible[node]) {
          Lock lock;
          const uint32_t deadline = holds.until(uint32_t(seq));
          if (now < deadline) {
            ++backlog.delayed;
            nextScan = std::min(nextScan, uint64_t(deadline));
          } else if (seq != completion.sequence) {
            if (recordState.attachment) {
              record.identityTag = recordState.attachment;
              record.generation = generation;
            }
            found.offer(record);
          }
        } else if (!tags[node]) ++backlog.unbound;
        else ++backlog.nodeHeld;
      }
    }
    if (recordState.retired == Retired::Lost && seq > savedDiagnostics.lostThrough) {
      ++lost;
      if (seq == uint64_t(release) + 1) ++contiguousLost;
    }
    release = Outbox::contiguousRelease(release, uint32_t(seq), recordState.retired);
    if (pinnedSequence && pinnedSequence <= release) {
      pinnedSequence = 0;
      pinnedNode = 0;
      pinnedReason = nullptr;
    }
  }
  bool counted = true;
  uint32_t lostTotal = savedDiagnostics.retiredLost + lost;
  if (contiguousLost) {
    DeliveryDiagnostics next = savedDiagnostics;
    next.retiredLost += contiguousLost;
    next.lostThrough = release;
    counted = diagnosticsLoaded && writeVerified("delivery", &next, sizeof(next));
    if (counted) savedDiagnostics = next;
  }
  const bool released = release > cursor && counted && outbox.consume(release);
  // Make room behind records that cannot leave. A few per pass keep the
  // storage task responsive; the next pass follows at once.
  bool moving = false;
  if (stuckCount && outbox.crowdedByFinished()) {
    Lock lock;
    moving = !inFlight && !completion.sequence && !quarantineBusy;
    if (moving) quarantineBusy = true;  // The website task starts no upload meanwhile.
  }
  if (moving) {
    uint8_t moved = 0;
    Admit result = Admit::STORED;
    const int64_t started = esp_timer_get_time();
    for (; moved < stuckCount; ++moved) {
      uint32_t copy = 0;
      result = outbox.relocate(stuck[moved], &copy);
      if (result != Admit::STORED) break;
      Lock lock;
      holds.moved(stuck[moved], copy);
    }
    // A ring that is completely full cannot move anything; say so once.
    static Admit reported = Admit::STORED;
    if (moved || result != reported)
      Serial.printf("[Outbox] %u unsent record(s) from %lu moved to the end in %lu ms: %s\n", unsigned(moved),
                    (unsigned long)stuck[0], (unsigned long)((esp_timer_get_time() - started) / 1000), admitName(result));
    reported = result;
    if (moved) found.count = 0;  // rows with the old numbers; the next pass fills the window
    Lock lock;
    quarantineBusy = false;
    windowDirty = moved > 0;
  }
  if (profilePass.released) {
    char message[64];
    snprintf(message, sizeof(message), "Records released, profile fits the card: %u", unsigned(profilePass.released));
    logEvent(message);
  }
  backlog.unsent = outbox.unsent();
  backlog.used = outbox.lastSequence() - outbox.consumed();
  backlog.capacity = outbox.capacity();
  static uint64_t nextWarning = 0;
  if (backlog.filling() && now >= nextWarning) {
    nextWarning = now + 3600;
    char message[112];
    snprintf(message, sizeof(message), "Outbox filling: unsent=%lu used=%lu/%lu oldest_node=%u oldest_age_s=%lu",
             (unsigned long)backlog.unsent, (unsigned long)backlog.used, (unsigned long)backlog.capacity,
             unsigned(backlog.oldestNode), (unsigned long)backlog.oldestAge(utc()));
    logEvent(message);
  }
  Lock lock;
  if (recheck && bindings.profiles.finish(profilePass)) windowDirty = true;
  published.backlog = backlog;
  published.lostRecords = lostTotal;
  published.pinnedSequence = pinnedSequence;
  published.pinnedNode = pinnedNode;
  published.pinnedReason = pinnedReason;
  if (released) {
    holds.releasedThrough(cursor, release);
  } else if (release > cursor) {
    strlcpy(published.error, "consume_write_or_readback_failed", sizeof(published.error));
  }
  memcpy(quarantine, counts, sizeof(counts));
  published.quarantinedRecords = 0;
  for (const auto &q : counts) published.quarantinedRecords += q.count;
  for (uint8_t i = 0; i < found.count; ++i) window[i] = found.rows[i];
  windowCount = found.count;
}
}  // namespace gw::adaptive::website
#endif
