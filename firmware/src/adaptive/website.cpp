// SPDX-License-Identifier: GPL-3.0-only
#if defined(GATEWAY_STACK_ADAPTIVE)
#include "adaptive/website.h"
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
#include <esp_timer.h>
#include <nvs_flash.h>
#include <algorithm>
#include <cctype>
#include <ctime>
#include <memory>
#include <new>
#include <strings.h>
#include "adaptive/pairing_assignments.h"
#include "adaptive/runtime.h"
#include "core/bytes.h"
#include "app/runtime.h"

namespace gw::adaptive::website {
namespace {
constexpr char kNamespace[] = "gw_website", kPartition[] = "gw_nvs";
constexpr char kCredentials[] = "credentials", kWifi[] = "wifi", kCache[] = "bindings";
constexpr uint32_t kDefaultPoll = 60, kSaneUtc = 1704067200;
constexpr size_t kRequestMax = 16 * 1024;
constexpr char kBindingFile[] = "/alora/website.cache", kBindingTemp[] = "/alora/website.tmp";
constexpr uint32_t kHeapCaps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
// kHeapReserve is the floor that sync/ingest buffers leave for other tasks.
// It applies while the TLS session is open, when the v0.2.1 Gateway has
// about 13 KB free (bench, Heltec V3.4), so 20 KB blocked every sync parse.
constexpr uint32_t kTlsFree = 56000, kTlsLargest = 24000, kHeapReserve = 8000;
constexpr uint32_t kIoTimeoutMs = 3500, kExchangeMs = 10000;

uint64_t seconds() { return uint64_t(esp_timer_get_time()) / 1000000; }
uint32_t utc() {
  const auto now = time(nullptr);
  return now >= kSaneUtc && uint64_t(now) <= UINT32_MAX ? uint32_t(now) : 0;
}

struct Buffer {
  std::unique_ptr<uint8_t, decltype(&free)> data{nullptr, free};
  size_t size = 0, capacity = 0;
  bool reserve(size_t n) {
    if (n <= capacity) return true;
    if (heap_caps_get_free_size(kHeapCaps) < n + kHeapReserve) return false;
    auto *p = static_cast<uint8_t *>(realloc(data.get(), n));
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
  void *allocate(size_t size) override { return reallocate(nullptr, size); }
  void deallocate(void *ptr) override { free(ptr); }
  void *reallocate(void *ptr, size_t size) override {
    if (!size) { free(ptr); return nullptr; }
    if (heap_caps_get_free_size(kHeapCaps) < size + kHeapReserve) return nullptr;
    return realloc(ptr, size);
  }
};
GuardedJson allocator;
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
  bool isWifi = false;
  Credentials credentials;
  WifiSettings wifi;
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
Credentials credentials;
WifiSettings wifi;
uint32_t activeScope = 0;
uint32_t configRevision = 0, wifiRevision = 0, revision = 1, completedSyncRevision = 0;
std::unique_ptr<SettingsUpdate> settingsUpdate;
Buffer candidates;
struct BindingRow { uint32_t offset = 0; uint16_t length = 0; };
struct BindingIndex {
  uint32_t generation = 0;
  bool loaded = false;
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
IntentRef intents[kLastNode + 1]{};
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

struct ReportedIdentity {
  std::atomic<uint32_t> generation{0}, fingerprint{0};
  std::atomic<bool> seen{false};
};
// RTC slow, see bindings.
RTC_DATA_ATTR ReportedIdentity reports[kLastNode + 1]{};
RTC_DATA_ATTR ReportedIdentity verifiedIdentity[kLastNode + 1]{};
RTC_DATA_ATTR IdentityState identities[kLastNode + 1]{};  // Storage owner only.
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
// keeps this website-task scratch out of main DRAM. mbedTLS needs two
// separate ~16.7 KB record buffers, and main DRAM must still hold one of them.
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
    if (!staged_) return false;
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
  static Card card;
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
bool writeVerified(const char *key, const void *value, size_t size, bool secret = false) {
  if (!nvsReady) return false;
  auto back = std::unique_ptr<uint8_t[]>(new (std::nothrow) uint8_t[size]);
  if (!back) return false;
  Preferences prefs;
  const bool ok = prefs.begin(kNamespace, false, kPartition) && prefs.putBytes(key, value, size) == size &&
      prefs.getBytes(key, back.get(), size) == size && !memcmp(value, back.get(), size);
  if (secret) gw::wipe(back.get(), size);
  return ok;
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
  if (status > 0) snprintf(published.error, sizeof(published.error), "%s HTTP %d", operation, status);
  else snprintf(published.error, sizeof(published.error), "%s connection failed", operation);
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
  esp_http_client_handle_t handle = nullptr;
  ~Http() { if (handle) esp_http_client_cleanup(handle); }
};

bool hasTlsHeap() {
  return heap_caps_get_free_size(kHeapCaps) >= kTlsFree &&
      heap_caps_get_largest_free_block(kHeapCaps) >= kTlsLargest;
}

void dropCandidateCache() {
  Lock lock;
  candidates = {};
  published.candidatesUnavailable = true;
  published.candidatesTruncated = false;
}

bool ensureTlsHeap() {
  return tlsHeadroom(hasTlsHeap, dropCandidateCache);
}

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

int openPost(Http &http, const Credentials &config, const char *body, size_t length,
             int64_t deadline, int64_t &declared, ResponseHeaders &responseHeaders) {
  if (!length || length > kSyncRequestMax || !ensureTlsHeap()) return 0;
  esp_http_client_config_t options{};
  options.url = config.endpoint;
  options.method = HTTP_METHOD_POST;
  options.timeout_ms = kIoTimeoutMs;
  options.disable_auto_redirect = true;
  options.crt_bundle_attach = esp_crt_bundle_attach;
  options.buffer_size = 1024;
  options.buffer_size_tx = 1024;
  options.event_handler = ResponseHeaders::event;
  options.user_data = &responseHeaders;
  http.handle = esp_http_client_init(&options);
  if (!http.handle) return 0;
  char authorization[sizeof(config.bearer) + 7];
  snprintf(authorization, sizeof(authorization), "Bearer %s", config.bearer);
  const bool headers = esp_http_client_set_header(http.handle, "Authorization", authorization) == ESP_OK &&
      esp_http_client_set_header(http.handle, "X-Gateway-Id", config.gateway) == ESP_OK &&
      esp_http_client_set_header(http.handle, "Content-Type", "application/json") == ESP_OK;
  gw::wipe(authorization, sizeof(authorization));
  if (!headers) return 0;
  if (!ensureTlsHeap()) {
    Serial.printf("[Website] open skipped: internal free=%u largest=%u\n",
                  unsigned(heap_caps_get_free_size(kHeapCaps)), unsigned(heap_caps_get_largest_free_block(kHeapCaps)));
    return 0;
  }
  if (const esp_err_t err = esp_http_client_open(http.handle, int(length)); err != ESP_OK) {
    int tlsCode = 0, tlsFlags = 0;
    esp_http_client_get_and_clear_last_tls_error(http.handle, &tlsCode, &tlsFlags);
    Serial.printf("[Website] open failed: %s errno=%d tls=-0x%04x flags=0x%x internal free=%u min=%u\n",
                  esp_err_to_name(err), esp_http_client_get_errno(http.handle), unsigned(-tlsCode), unsigned(tlsFlags),
                  unsigned(heap_caps_get_free_size(kHeapCaps)), unsigned(heap_caps_get_minimum_free_size(kHeapCaps)));
    return 0;
  }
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

int post(const Credentials &config, const char *body, size_t length, Buffer *response = nullptr,
         size_t limit = 0, uint32_t *retryAfter = nullptr) {
  ResponseHeaders headers;
  Http http;
  const int64_t deadline = esp_timer_get_time() + int64_t(kExchangeMs) * 1000;
  int64_t declared = 0;
  const int code = openPost(http, config, body, length, deadline, declared, headers);
  if (retryAfter) *retryAfter = headers.retryAfter;
  if (!code || !response) return code;
  // Status-only node holds remain node holds even if their error body is large.
  if (code == 403 || code == 404) return code;
  if (declared > int64_t(limit)) return -1;
  auto &chunk = scratch.io;
  while (response->size < limit) {
    const int n = readHttp(http, deadline, reinterpret_cast<char *>(chunk),
                           std::min(sizeof(chunk), limit - response->size));
    if (n < 0) return 0;
    if (!n) return esp_http_client_is_complete_data_received(http.handle) ? code : 0;
    if (!response->add(chunk, size_t(n), limit)) return -1;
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

bool makeSync(const GatewayStatus &gateway, String &body) {
  JsonDocument doc(&allocator);
  doc["action"] = "sync";
  doc["firmware"] = kVersion;
  doc["network_id"] = gateway.network;
  doc["region"] = static_cast<const char *>(gateway.region);
  doc["frequency_khz"] = gateway.frequencyKhz;
  static View diagnostics;  // Website task only.
  view(diagnostics);
  auto info = doc["diagnostics"].to<JsonObject>();
  info["rejected_records"] = diagnostics.skippedRecords;
  if (diagnostics.skippedRecords) {
    info["last_rejected_event_id"] = diagnostics.lastRejectedEvent;
    info["last_rejected_code"] = diagnostics.lastRejectedCode;
  }
  info["quarantined_records"] = diagnostics.quarantinedRecords;
  info["lost_records"] = diagnostics.lostRecords;
  info["candidates_unavailable"] = diagnostics.candidatesUnavailable;
  const size_t headerSize = measureJson(doc);
  // Leave room for HTTP client setup before the last pre-handshake heap check.
  constexpr size_t httpSetupReserve = 4096;
  auto bodyBudget = [] {
    const size_t free = heap_caps_get_free_size(kHeapCaps);
    return free > kTlsFree + httpSetupReserve ? std::min<size_t>(kSyncRequestMax, free - kTlsFree - httpSetupReserve) : size_t(0);
  };
  size_t limit = bodyBudget();
  if (limit < std::min(kSyncRequestMax, gateway.population * 208u + size_t(400))) {
    dropCandidateCache();
    limit = bodyBudget();
  }
  if (doc.overflowed() || limit < headerSize + 16 ||
      !body.reserve(std::min(limit, gateway.population * 208u + size_t(400))) ||
      serializeJson(doc, body) != headerSize) return false;
  body.remove(body.length() - 1);
  if (!body.concat(",\"nodes\":[")) return false;

  const uint64_t now = uint64_t(esp_timer_get_time());
  bool comma = false;
  // Restart at the first unsent node only when this poll has a limited heap budget.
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
    if (body.length() + size_t(n) + 2 > limit) { start = pos; break; }
    if (!body.concat(row, size_t(n))) return false;
    comma = true;
  }
  return body.concat("]}");
}

void syncedLocked(uint32_t requestRevision);

bool sync(const Credentials &config, const GatewayStatus &gateway, uint32_t requestRevision, uint32_t &poll) {
  ResponseHeaders headers;
  Http http;
  int64_t declared = 0;
  const int64_t deadline = esp_timer_get_time() + int64_t(kExchangeMs) * 1000;
  int code;
  {
    String body;
    if (!makeSync(gateway, body)) { setState("sync_error", false, "sync_request_capacity"); return false; }
    code = openPost(http, config, body.c_str(), body.length(), deadline, declared, headers);
  }
  if (code != 200) {
    httpError("sync", code);
    setState("sync_error", false);
    return false;
  }
  const uint32_t scope = credentialScope(config);
  BindingStage stage;
  uint8_t header[kCacheHeader] = {'W', 'C', '0', '1'};
  put32(header + 4, scope);
  put32(header + 8, gateway.generationTag);
  if (!stage.append(header, sizeof(header))) {
    setState("sync_error", false, "binding_cache_stage_failed");
    return false;
  }
  uint32_t checksum = crc32(header, sizeof(header));
  Buffer available;
  bool unavailable = false, discardedTail = false, truncated = false, sawPoll = false;
  SyncInput input{http, deadline, {}, 0, 0, false};
  const bool parsed = readSync(input, scratch.transfer, [&](bool bound, const char *row, size_t length) {
    // Contract 10.2: a candidate problem never fails the sync. Drop the
    // list, report candidates_unavailable and keep parsing the bindings.
    const auto dropCandidates = [&] { available = {}; unavailable = true; return true; };
    if (!bound && unavailable) return true;
    JsonDocument doc(&allocator);
    const auto nesting = DeserializationOption::NestingLimit(2);
    if (unavailable && bound) available = {};
    const auto error = deserializeJson(doc, row, length, nesting);
    if (error == DeserializationError::NoMemory && bound && available.size) {
      available = {};
      unavailable = true;
      if (deserializeJson(doc, row, length, nesting)) return false;
    } else if (error) {
      return bound ? false : dropCandidates();
    }
    auto &card = scratch.card;
    card = {};
    if (!readCard(doc.as<JsonObjectConst>(), bound, card)) return bound ? false : dropCandidates();
    auto &packed = scratch.packed;
    const size_t size = encodeCard(card, packed, sizeof(packed));
    if (!size) return bound ? false : dropCandidates();
    if (!bound) {
      const size_t budget = std::min(kMaxCandidates * kPackedCardMax,
          std::max(available.size + size, available.capacity * 2));
      if ((budget > available.capacity && heap_caps_get_free_size(kHeapCaps) < kTlsFree + budget) ||
          !available.add(packed, size, kMaxCandidates * kPackedCardMax)) return dropCandidates();
      return true;
    }
    if (!stage.append(packed, size)) return false;
    checksum = crc32(packed, size, checksum);
    return true;
  }, [&](const char *key, const char *value, size_t length) {
    if (!strcmp(key, "\"poll_interval_s\"")) {
      JsonDocument doc(&allocator);
      sawPoll = !deserializeJson(doc, value, length) && doc.is<uint32_t>();
      if (sawPoll) poll = std::clamp<uint32_t>(doc.as<uint32_t>(), 5, 3600);
    }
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
      return true;  // Preserve the previous verified bindings and node holds.
    }
  }
  uint8_t footer[kCacheFooter];
  put32(footer, checksum);
  const char *failure = !parsed ? "sync_response_invalid"
      : (!input.complete && !discardedTail) ? "sync_response_incomplete"
      : !sawPoll ? "sync_poll_interval_missing"
      : !stage.append(footer, sizeof(footer)) || !stage.finish() ? "binding_cache_write_failed" : nullptr;
  if (failure) {
    Serial.printf("[Website] sync rejected: %s complete=%d discarded=%d poll=%d free=%u\n", failure,
                  int(input.complete), int(discardedTail), int(sawPoll), unsigned(heap_caps_get_free_size(kHeapCaps)));
    setState("sync_error", false, failure);
    return false;
  }
  Lock lock;
  if (revision != requestRevision || cachePending) return false;
  pendingCache.scope = scope;
  pendingCache.changed = stage.changed;
  pendingCache.candidatesUnavailable = unavailable;
  pendingCache.candidatesTruncated = truncated;
  if (!unavailable) pendingCache.candidates = std::move(available);
  pendingRevision = requestRevision;
  cachePending = true;
  wakeWebsiteStorage();
  return true;
}

bool radioClient(const GatewayStatus &gateway, uint16_t id, ClientState &out) {
  if (!nodeId(id) || id == gateway.gateway) return false;
  const uint16_t pos = uint16_t(id - 1 - (id > gateway.gateway));
  return client(pos, out) && out.id == id;
}

const char *fingerprint(const Card &card, const ClientState &c) {
  if (!c.reportsFingerprint || !c.deviceFingerprint) return "unreported";
  return card.fingerprint == c.deviceFingerprint ? "match" : "mismatch";
}

bool usableBinding(const GatewayStatus &gateway, uint16_t id, Card &card, ClientState &c) {
  if (!radioClient(gateway, id, c)) return false;
  Lock lock;
  return !pendingLocked(id, gateway.generationTag) && bindingLocked(gateway.generationTag, id, card);
}

struct Backoff {
  uint64_t until = 0;
  uint32_t delay = 0;
  void retry(uint32_t minimum = 0) { delay = retrySeconds(delay); until = seconds() + std::max(delay, minimum); }
  void reset() { until = 0; delay = 0; }
  bool ready() const { return seconds() >= until; }
};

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
  Buffer response;
  reply.status = post(config, body, size, &response, kIngestResponseMax, &reply.retryAfter);
  JsonDocument doc(&allocator);
  if (singleJsonObject(response.data.get(), response.size) && !deserializeJson(doc, response.data.get(), response.size,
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

bool forwardDurable(const Credentials &config, const GatewayStatus &gateway, Backoff &retry) {
  if (!retry.ready()) return false;
  static StoredRecord records[kWindow];  // Website task only.
  uint8_t count;
  {
    Lock lock;
    if (completion.sequence || quarantineBusy) return false;
    count = windowCount;
    for (uint8_t i = 0; i < count; ++i) records[i] = window[i];
  }
  for (uint8_t i = 0; i < count; ++i) {
    const StoredRecord &record = records[i];
    auto &card = scratch.card;
    {
      Lock lock;
      if (quarantineBusy || !holds.ready(record, seconds()) ||
          pendingLocked(record.client, gateway.generationTag) ||
          !bindingLocked(gateway.generationTag, record.client, card) ||
          record.generation != gateway.generationTag || !record.identityTag || record.identityTag != card.fingerprint)
        continue;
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
    if (reply.action != Delivery::Consume) httpError("ingest", reply.status);
    {
      Lock lock;
      inFlight = 0;
      auto &node = forwards[record.client];
      switch (reply.action) {
        case Delivery::Consume:
        case Delivery::Reject:
          completion.sequence = record.sequence;
          completion.node = record.client;
          completion.kind = reply.action == Delivery::Consume ? Retired::Accepted : Retired::Rejected;
          strlcpy(completion.event, event.id, sizeof(completion.event));
          strlcpy(completion.code, reply.code, sizeof(completion.code));
          retry.reset();
          break;
        case Delivery::HoldRecord:
          holds.holdRecord(record.sequence, seconds(), reply.retryAfter);
          node.state = "event_too_early";
          windowDirty = true;
          break;
        case Delivery::HoldNode:
          holds.holdNode(record.client);
          node.state = "held_by_website";
          windowDirty = true;
          break;
        case Delivery::Retry:
          retry.retry(reply.retryAfter == UINT32_MAX ? 0 : reply.retryAfter);
          node.state = "retrying";
          break;
      }
    }
    return true;
  }
  return false;
}

bool forwardTelemetry(const Credentials &config, const GatewayStatus &gateway, uint16_t &next, Backoff &retry) {
  if (!gateway.population || !retry.ready()) return false;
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
    if (reply.action == Delivery::Consume) forwarded(c.id);
    else {
      httpError("telemetry", reply.status);
      if (reply.action == Delivery::Retry) retry.retry(reply.retryAfter == UINT32_MAX ? 0 : reply.retryAfter);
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
    const int code = post(config, body, size_t(length));
    if (code == 200) return true;
    httpError("unbind", code);
    return false;
  }
  if (!job.file || job.error) { setState("online", true, job.error ? job.error : "bind_file_unavailable"); return false; }
  JsonDocument doc(&allocator);
  doc["action"] = "bind";
  doc["lora_node_id"] = job.node;
  doc["device_id"] = static_cast<const char *>(job.intent.device);
  doc["lora_credential"] = static_cast<const char *>(job.file->csv);
  String body;
  const size_t length = measureJson(doc);
  const bool built = !doc.overflowed() && length <= kRequestMax && body.reserve(length) &&
      serializeJson(doc, body) == length;
  const auto encodedFile = doc["lora_credential"].as<JsonString>();
  if (!encodedFile.isNull()) gw::wipe(const_cast<char *>(encodedFile.c_str()), encodedFile.size());
  if (!built) {
    if (body.length()) gw::wipe(body.begin(), body.length());
    setState("online", true, "bind_request_capacity");
    return false;
  }
  const int code = post(config, body.c_str(), body.length());
  gw::wipe(body.begin(), body.length());
  if (code == 201) return true;
  httpError("bind", code);
  return false;
}

void task(void *) {
  // Long-lived settings are private to the website task.
  static Credentials remote;
  static WifiSettings sta;
  uint32_t configSeen = 0, wifiSeen = 0, refreshSeen = 0, poll = kDefaultPoll;
  uint16_t nextLive = 0, nextBind = 2;
  uint32_t networkSeen = 0;
  uint64_t nextSync = 0, retryWifi = 0, lastHeapNotice = 0, nextBindAt = 0;
  Backoff syncRetry, durableRetry;
  uint32_t wifiDelay = 0;
  bool wasConnected = false;
  bool liveTurn = false;
  static GatewayStatus gateway;
  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(250));
    uint32_t currentRevision, syncRevision;
    bool running, pending, problem;
    BindingJob job;
    bool stationChanged = false;
    {
      Lock lock;
      if (configSeen != configRevision) {
        configSeen = configRevision; remote = credentials;
        nextSync = 0; syncRetry.reset(); durableRetry.reset();
      }
      if (wifiSeen != wifiRevision) {
        wifiSeen = wifiRevision; sta = wifi; stationChanged = true;
        retryWifi = 0; wifiDelay = 0;
      }
      currentRevision = revision;
      syncRevision = completedSyncRevision;
      running = published.online;
      pending = cachePending;
      problem = cacheFailed;
      if (bindingReply.node) { job = std::move(bindingReply); bindingReply = {}; }
    }
    if (stationChanged) {
      WiFi.setAutoReconnect(false);
      WiFi.disconnect(false, false);
      wasConnected = false;
    }
    const bool staUp = sta.ssid[0] && WiFi.status() == WL_CONNECTED && !stationChanged;
    if (!staUp && sta.ssid[0] && seconds() >= retryWifi) {
      WiFi.begin(sta.ssid, sta.password);
      wifiDelay = std::max<uint32_t>(15, retrySeconds(wifiDelay));
      retryWifi = seconds() + wifiDelay;
    }
    if (staUp && !wasConnected) {
      configTime(0, 0, "pool.ntp.org", "time.google.com");
      wifiDelay = 0; retryWifi = seconds() + 2;
      nextSync = 0;
      syncRetry.reset();
    }
    wasConnected = staUp;
    const bool timeSet = utc() != 0;
    {
      Lock lock;
      published.stackMin = uxTaskGetStackHighWaterMark(nullptr);
      published.staConnected = staUp;
      published.clockReady = timeSet;
    }
    if (!valid(remote)) { setState("unconfigured", false); continue; }
    if (!staUp) { setState("waiting_wifi", false); continue; }
    if (!timeSet) { setState("waiting_sntp", false); continue; }
    if (!status(gateway) || !gateway.configured) { setState("waiting_network", false); continue; }
    if (gateway.gateway != 1) { setState("waiting_network", false, "website_requires_gateway_id_1"); continue; }
    if (networkSeen != gateway.generationTag) {
      networkSeen = gateway.generationTag; nextSync = 0; syncRetry.reset();
    }
    if (!ensureTlsHeap()) {
      if (!lastHeapNotice || seconds() >= lastHeapNotice + 30) {
        lastHeapNotice = seconds();
        Serial.printf("[Website] cycle skipped: internal free=%u largest=%u\n",
                      unsigned(heap_caps_get_free_size(kHeapCaps)), unsigned(heap_caps_get_largest_free_block(kHeapCaps)));
        Lock lock;
        ++published.heapSkips;
      }
      setState("heap_wait", running, "website_low_heap");
      continue;
    }
    if (refreshSeen != currentRevision) {
      refreshSeen = currentRevision; nextSync = 0; syncRetry.reset();
      nextBindAt = 0;
    }
    if (pending) continue;
    if (problem) {
      Lock lock;
      cacheFailed = false;
      syncRetry.retry();
    }
    if ((!running || syncRevision != currentRevision || seconds() >= nextSync) && syncRetry.ready()) {
      if (sync(remote, gateway, currentRevision, poll)) {
        nextSync = seconds() + poll;
        syncRetry.reset();
      } else syncRetry.retry();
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

bool valid(const Credentials &c) {
  constexpr char prefix[] = "https://", path[] = "/api/iot-gateway";
  if (!memchr(c.endpoint, 0, sizeof(c.endpoint)) || !memchr(c.gateway, 0, sizeof(c.gateway)) ||
      c.bearer[43] || !fort::iot::identifier(c.gateway) || strncmp(c.endpoint, prefix, sizeof(prefix) - 1)) return false;
  const char *host = c.endpoint + sizeof(prefix) - 1;
  const char *end = strchr(host, '/');
  if (!end || end == host || strcmp(end, path) || end[-1] == '.' || end[-1] == '-') return false;
  for (const char *p = host; p < end; ++p) {
    const char ch = *p;
    if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9')) continue;
    if (p == host || p[-1] == '.' || (ch != '.' && ch != '-')) return false;
  }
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
  if (update) { update->wifi = s; update->isWifi = true; }
  return enqueueSettings(std::move(update));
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
        if (loadBindingIndex(kBindingTemp, scope, cached) && !LittleFS.rename(kBindingTemp, kBindingFile))
          cached = {};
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
  Lock lock;
  credentials = remote; wifi = sta;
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

bool unassign(uint16_t node, uint32_t generation) {
  if (!nodeId(node)) return false;
  Intent intent{};
  bool bound, pending;
  {
    Lock lock;
    Card current;
    bound = bindingLocked(generation, node, current);
    pending = pendingLocked(node, generation);
    intent.generation = generation;
    intent.scope = activeScope;
    intent.unbind = 1;
    if (bound) {
      strlcpy(intent.device, current.identity.device, sizeof(intent.device));
    }
  }
  char key[10]; keyFor(key, 'i', node);
  if (!bound) {
    if (!pending) return cancelIntent(node);
    // A bind could already be in flight while the operator unassigns. Keep an
    // unbind intent for the same device until a subsequent sync confirms it.
    Intent previous{};
    Preferences prefs;
    if (!prefs.begin(kNamespace, true, kPartition) ||
        prefs.getBytes(key, &previous, sizeof(previous)) != sizeof(previous) ||
        !memchr(previous.device, 0, sizeof(previous.device)) ||
        !fort::iot::identifier(previous.device)) return false;
    strlcpy(intent.device, previous.device, sizeof(intent.device));
  }
  if (!writeVerified(key, &intent, sizeof(intent))) return false;
  Lock lock;
  intents[node] = {intent.generation, intent.scope, true};
  ++revision;
  return true;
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

void publishVerifiedIdentity(uint16_t node, const IdentityState &state) {
  auto &entry = verifiedIdentity[node];
  entry.generation.store(state.generation);
  entry.fingerprint.store(state.fingerprint);
  entry.seen.store(true);
}

bool saveIdentity(uint16_t node, uint32_t generation, uint32_t fingerprint) {
  auto &saved = identities[node];
  if (saved.loaded && saved.generation == generation && saved.fingerprint == fingerprint) return true;
  char key[10];
  keyFor(key, 'f', node);
  if (!rememberFingerprint(saved, generation, fingerprint, [&](const void *value, size_t size) {
    return writeVerified(key, value, size);
  })) return false;
  publishVerifiedIdentity(node, saved);
  Lock lock;
  holds.retryNode(node);
  windowDirty = true;
  return true;
}

bool tagAdmission(StoredRecord &record, bool reportsIdentity) {
  if (!nodeId(record.client)) return true;
  const uint16_t node = record.client;
  const auto &latest = reports[node];
  if (latest.seen.load() && latest.generation.load() == record.generation) {
    const uint32_t current = latest.fingerprint.load();
    if (!saveIdentity(node, record.generation, current)) return false;
    if (!reportsIdentity) record.identityTag = current;
    return true;
  }
  if (reportsIdentity) return saveIdentity(node, record.generation, record.identityTag);
  auto &saved = identities[node];
  if (!saved.loaded) {
    if (!nvsReady) return false;
    char key[10];
    keyFor(key, 'f', node);
    nvs_handle_t nvs;
    if (nvs_open_from_partition(kPartition, kNamespace, NVS_READWRITE, &nvs) != ESP_OK) return false;
    uint8_t value[8];
    size_t size = sizeof(value);
    const esp_err_t result = nvs_get_blob(nvs, key, value, &size);
    nvs_close(nvs);
    if (result == ESP_OK && size == sizeof(value)) saved = {get32(value), get32(value + 4), true};
    else if (result == ESP_ERR_NVS_NOT_FOUND) saved = {0, 0, true};
    else return false;
    publishVerifiedIdentity(node, saved);
  }
  record.identityTag = saved.generation == record.generation ? saved.fingerprint : 0;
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
  static Card target;
  static fort::iot::Event event;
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
  {
    Lock lock;
    update = std::move(settingsUpdate);
    bindNode = wantBindNode;
    wantBindNode = 0;
    bindRevision = revision;
    if (cachePending) {
      persist = std::move(pendingCache);
      cacheRevision = pendingRevision;
    }
  }
  if (update) {
    const bool isWifi = update->isWifi;
    const bool ok = isWifi ? writeVerified(kWifi, &update->wifi, sizeof(wifi), true) :
                             writeVerified(kCredentials, &update->credentials, sizeof(credentials), true);
    Lock lock;
    published.settingsPending = false;
    strlcpy(published.settingsResult, ok ? "saved" : "settings_write_or_readback_failed",
            sizeof(published.settingsResult));
    if (ok) {
      if (isWifi) {
        wifi = update->wifi;
        published.wifiConfigured = wifi.ssid[0];
        ++wifiRevision;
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
      if (intact && (!persist.changed || LittleFS.rename(kBindingTemp, kBindingFile))) {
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
      GatewayStatus gateway;
      if (status(gateway)) {
        Lock lock;
        eligible = pendingLocked(bindNode, gateway.generationTag) && published.online &&
            gateway.generationTag == job.intent.generation &&
            activeScope == job.intent.scope && bindRevision == revision;
        if (eligible) {
          Card current;
          const bool bound = bindingLocked(job.intent.generation, bindNode, current);
          const bool sameDevice = bound && !strcmp(current.identity.device, job.intent.device);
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
      } else if (eligible) forwardState(bindNode, "bind_card_unavailable");
    }
  }
  uint32_t generation = 0;
  GatewayStatus gateway;
  if (status(gateway) && gateway.configured) generation = gateway.generationTag;

  // A live report is eventually persisted even if that node has no durables.
  // Scan for one changed identity per tick to bound storage work.
  for (uint16_t n = 2; n <= kLastNode; ++n) {
    const uint16_t node = identityNext;
    identityNext = node == kLastNode ? 2 : node + 1;
    if (!reports[node].seen.load()) continue;
    const uint32_t reportedGeneration = reports[node].generation.load();
    const uint32_t tag = reports[node].fingerprint.load();
    auto &saved = identities[node];
    if (saved.loaded && saved.generation == reportedGeneration && saved.fingerprint == tag) continue;
    if (!saveIdentity(node, reportedGeneration, tag)) {
      Lock lock;
      strlcpy(published.error, "fingerprint_write_or_readback_failed", sizeof(published.error));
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

  static uint64_t nextWriteTry = 0, nextScan = 0;
  const uint64_t now = seconds();
  if (finished.sequence && now >= nextWriteTry) {
    SlotState recordState;
    bool ok = outbox.readState(finished.sequence, recordState) &&
              (finished.kind != Retired::Rejected || persistRejection(finished));
    if (ok) {
      if (finished.profileMismatch) recordState.profileMismatch = true;
      else recordState.retired = finished.kind;
      ok = outbox.updateState(finished.sequence, recordState);
    }
    Lock lock;
    if (ok) {
      if (finished.profileMismatch) {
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
  static StoredRecord found[kWindow];
  static QuarantineCount counts[kLastNode + 1];
  static uint32_t tags[kLastNode + 1];
  static bool eligible[kLastNode + 1];
  for (auto &entry : counts) entry = {};
  memset(tags, 0, sizeof(tags));
  memset(eligible, 0, sizeof(eligible));
  uint8_t count = 0;
  uint32_t awaitingMarker = 0, pinnedSequence = 0;
  uint16_t pinnedNode = 0, awaitingNode = 0;
  const char *pinnedReason = nullptr;
  const bool crowded = outbox.unconsumed() >= outbox.capacity() / 2;
  {
    Lock lock;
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
      if (head && crowded) {
        pinnedSequence = uint32_t(seq);
        pinnedNode = awaitingNode;
        pinnedReason = "completion_pending";
      }
      continue;
    }
    SlotState recordState;
    if (!outbox.readState(uint32_t(seq), recordState)) {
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
      if (head && result != SlotRead::Valid) {
        pinnedSequence = uint32_t(seq);
        pinnedReason = result == SlotRead::Damaged ? "slot_damaged" : "slot_read_error";
      }
      if (result == SlotRead::Damaged) {
        if (recordState.failedReads < 3 || !recordState.failedOnTwoBoots)
          outbox.noteDamaged(uint32_t(seq), recordState);
      } else if (result == SlotRead::Valid && nodeId(record.client)) {
        if (recordState.failedReads) {
          recordState.failedReads = 0;
          recordState.failedOnTwoBoots = false;
          if (!outbox.updateState(uint32_t(seq), recordState)) continue;
        }
        const auto node = record.client;
        const char *reason = quarantineReason(record, recordState, generation, tags[node]);
        if (head && (reason || crowded)) {
          pinnedSequence = uint32_t(seq);
          pinnedNode = node;
          pinnedReason = reason ? reason : !tags[node] ? "binding_unavailable" :
              !eligible[node] ? "node_held" : "awaiting_delivery";
        }
        if (reason) {
          ++counts[node].count;
          counts[node].tag = recordState.attachment ? recordState.attachment : record.identityTag;
        } else if (count < kWindow && eligible[node]) {
          Lock lock;
          const uint32_t deadline = holds.until(uint32_t(seq));
          if (now < deadline) nextScan = std::min(nextScan, uint64_t(deadline));
          else if (seq != completion.sequence) {
            if (recordState.attachment) {
              record.identityTag = recordState.attachment;
              record.generation = generation;
            }
            found[count++] = record;
          }
        }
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
  Lock lock;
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
  for (uint8_t i = 0; i < count; ++i) window[i] = found[i];
  windowCount = count;
}
}  // namespace gw::adaptive::website
#endif
