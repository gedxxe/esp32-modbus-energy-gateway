// SPDX-License-Identifier: GPL-3.0-only
#if defined(GATEWAY_STACK_ADAPTIVE)
#include "adaptive/website.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <WiFi.h>
#include <esp_crt_bundle.h>
#include <esp_heap_caps.h>
#include <esp_http_client.h>
#include <esp_timer.h>
#include <nvs_flash.h>
#include <algorithm>
#include <cctype>
#include <memory>
#include <new>
#include "adaptive/pairing_assignments.h"
#include "adaptive/runtime.h"
#include "core/bytes.h"

namespace gw::adaptive::website {
namespace {
constexpr char kNamespace[] = "gw_website", kPartition[] = "gw_nvs";
constexpr char kCredentials[] = "credentials", kWifi[] = "wifi", kCache[] = "bindings";
constexpr uint32_t kDefaultPoll = 60, kSaneUtc = 1704067200;
constexpr size_t kRequestMax = 16 * 1024, kResponseMax = 32 * 1024;
constexpr uint32_t kHeapCaps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
constexpr uint32_t kTlsFree = 56000, kTlsLargest = 24000, kHeapReserve = 20000;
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
struct Pin {
  uint32_t generation = 0;
  uint8_t identity[32]{};
};
struct SettingsUpdate {
  bool isWifi = false;
  Credentials credentials;
  WifiSettings wifi;
  ~SettingsUpdate() { gw::wipe(&credentials, sizeof(credentials)); gw::wipe(&wifi, sizeof(wifi)); }
};

SemaphoreHandle_t mutex = nullptr;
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
Buffer bindings, candidates, pendingCache;
bool cachePending = false, cacheFailed = false;
uint32_t pendingRevision = 0;
Forward forwards[kLastNode + 1]{};
IntentRef intents[kLastNode + 1]{};
uint16_t wantBindNode = 0;
BindingJob bindingReply;
uint32_t pinSeq = 0, pinnedSeq = 0;
uint16_t pinNode = 0;
Pin wantPin;
bool pinFailed = false;
// Forwarding window, filled by the storage owner (the only outbox reader).
StoredRecord window[kWindow];
uint8_t windowCount = 0;
bool windowDirty = true, consumeWanted = false;
// Finished sequences above the outbox cursor (forwarded or skipped). If the
// set is full the newest entry is dropped; that record is sent again later
// and the website answers 200 duplicate.
uint32_t doneSeqs[kDoneCapacity]{};
uint8_t doneCount = 0;
// Records held after 403/404, retried after a pause.
struct Held { uint32_t sequence = 0; uint64_t until = 0; };
Held held[kWindow]{};
// Clients whose records cannot be sent until the next sync (no binding,
// fingerprint mismatch). The window skips them so other Clients continue.
bool blockedNode[kLastNode + 1]{};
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

bool same(const Buffer &a, const Buffer &b) {
  return a.size == b.size && (!a.size || !memcmp(a.data.get(), b.data.get(), a.size));
}
bool bindingLocked(uint32_t generation, uint16_t node, Card &card) {
  if (!bindings.size || get32(bindings.data.get() + 8) != generation) return false;
  const size_t end = bindings.size - kCacheFooter;
  for (size_t pos = kCacheHeader; pos < end;) {
    const bool match = get16(bindings.data.get() + pos) == node;
    const size_t n = decodeCard(bindings.data.get() + pos, end - pos, card);
    if (!n) return false;
    if (match) return true;
    pos += n;
  }
  return false;
}
bool candidateLocked(unsigned index, Card &out, const char *device) {
  if (!published.online) return false;
  for (size_t pos = 0; pos < candidates.size;) {
    const size_t n = decodeCard(candidates.data.get() + pos, candidates.size - pos, out);
    if (!n) break;
    if (device ? !strcmp(out.identity.device, device) : index-- == 0) return true;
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

int post(const Credentials &config, const char *body, size_t length, Buffer *response = nullptr) {
  if (!length || length > kRequestMax) return 0;
  const int64_t deadline = esp_timer_get_time() + int64_t(kExchangeMs) * 1000;
  esp_http_client_config_t options{};
  options.url = config.endpoint;
  options.method = HTTP_METHOD_POST;
  options.timeout_ms = kIoTimeoutMs;
  options.disable_auto_redirect = true;
  options.crt_bundle_attach = esp_crt_bundle_attach;
  options.buffer_size = 1024;
  options.buffer_size_tx = 1024;
  Http http{esp_http_client_init(&options)};
  if (!http.handle) return 0;
  char authorization[sizeof(config.bearer) + 7];
  snprintf(authorization, sizeof(authorization), "Bearer %s", config.bearer);
  const bool headers = esp_http_client_set_header(http.handle, "Authorization", authorization) == ESP_OK &&
      esp_http_client_set_header(http.handle, "X-Gateway-Id", config.gateway) == ESP_OK &&
      esp_http_client_set_header(http.handle, "Content-Type", "application/json") == ESP_OK;
  gw::wipe(authorization, sizeof(authorization));
  if (!headers || esp_http_client_open(http.handle, int(length)) != ESP_OK) return 0;
  for (size_t pos = 0; pos < length;) {
    if (esp_timer_get_time() >= deadline) return 0;
    const int n = esp_http_client_write(http.handle, body + pos, int(length - pos));
    if (n <= 0) return 0;
    pos += size_t(n);
  }
  const int64_t declared = esp_http_client_fetch_headers(http.handle);
  if (declared < 0 || esp_timer_get_time() >= deadline) return 0;
  const int code = esp_http_client_get_status_code(http.handle);
  if (code != 200 || !response) return code;
  if (declared > int64_t(kResponseMax)) return -1;
  uint8_t chunk[1024];
  for (;;) {
    const int64_t remainingMs = (deadline - esp_timer_get_time()) / 1000;
    if (remainingMs <= 0) return 0;
    esp_http_client_set_timeout_ms(http.handle, int(std::min<int64_t>(kIoTimeoutMs, remainingMs)));
    // fetch_headers can cache all or part of the body from the same packet.
    // Drain that buffer even if the parser already reports a complete body.
    const int n = esp_http_client_read(http.handle, reinterpret_cast<char *>(chunk), sizeof(chunk));
    if (n < 0) return 0;
    if (!n) return esp_http_client_is_complete_data_received(http.handle) ? code : 0;
    if (!response->add(chunk, size_t(n), kResponseMax)) return -1;
  }
}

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

bool packCards(JsonArrayConst items, bool bound, Buffer &out) {
  if (items.isNull()) return false;
  uint8_t row[6 + 4 * 65 + 2 * 321];
  for (JsonObjectConst item : items) {
    Card c;
    if (!readCard(item, bound, c)) return false;
    const size_t n = encodeCard(c, row, sizeof(row));
    if (!n || !out.add(row, n, kMaxCache - (bound ? kCacheFooter : 0))) return false;
  }
  return true;
}

bool makeSync(const GatewayStatus &gateway, String &body) {
  JsonDocument doc(&allocator);
  doc["action"] = "sync";
  doc["firmware"] = kVersion;
  doc["network_id"] = gateway.network;
  doc["region"] = static_cast<const char *>(gateway.region);
  doc["frequency_khz"] = gateway.frequencyKhz;
  JsonArray nodes = doc["nodes"].to<JsonArray>();
  const uint64_t now = uint64_t(esp_timer_get_time());
  for (uint16_t i = 0; i < gateway.population; ++i) {
    ClientState c;
    if (!client(i, c) || !c.contact || !nodeId(c.id) || !c.metrics ||
        !std::isfinite(c.rssi) || !std::isfinite(c.snr)) continue;
    auto item = nodes.add<JsonObject>();
    item["lora_node_id"] = c.id;
    item["seen_age_s"] = now > c.contactUs ? (now - c.contactUs) / 1000000 : 0;
    item["rssi"] = c.rssi;
    item["snr"] = c.snr;
    item["status_flags"] = c.statusFlags;
    if (c.reportsFingerprint) {
      char hex[9];
      fingerprintText(c.deviceFingerprint, hex);
      item["device_fingerprint"] = hex;
    } else item["device_fingerprint"] = nullptr;
  }
  const size_t n = measureJson(doc);
  return !doc.overflowed() && n <= kRequestMax && body.reserve(n) && serializeJson(doc, body) == n;
}

bool sync(const Credentials &config, const GatewayStatus &gateway, uint32_t requestRevision, uint32_t &poll) {
  Buffer response;
  int code;
  {
    String body;
    if (!makeSync(gateway, body)) { setState("sync_error", false, "sync_request_capacity"); return false; }
    code = post(config, body.c_str(), body.length(), &response);
  }
  if (code != 200) {
    httpError("sync", code);
    setState("sync_error", false);
    return false;
  }
  Buffer incoming, available;
  {
    JsonDocument doc(&allocator);
    if (deserializeJson(doc, response.data.get(), response.size, DeserializationOption::NestingLimit(4)) ||
        !doc["poll_interval_s"].is<uint32_t>()) {
      setState("sync_error", false, "sync_response_invalid_or_too_large");
      return false;
    }
    const uint8_t zero[kCacheHeader]{};
    const uint8_t trailer[kCacheFooter]{};
    if (!incoming.add(zero, sizeof(zero), kMaxCache) ||
        !packCards(doc["bindings"].as<JsonArrayConst>(), true, incoming) ||
        !incoming.add(trailer, sizeof(trailer), kMaxCache) ||
        !packCards(doc["candidates"].as<JsonArrayConst>(), false, available)) {
      setState("sync_error", false, "sync_card_invalid_or_cache_full");
      return false;
    }
    poll = std::clamp<uint32_t>(doc["poll_interval_s"].as<uint32_t>(), 5, 3600);
  }
  const uint32_t scope = credentialScope(config);
  sealCache(incoming.data.get(), incoming.size, scope, gateway.generationTag);
  if (!validCache(incoming.data.get(), incoming.size, scope)) {
    setState("sync_error", false, "sync_duplicate_node");
    return false;
  }
  {
    Lock lock;
    if (revision != requestRevision || cachePending) return false;
    candidates = std::move(available);
    if (!same(incoming, bindings)) {
      pendingCache = std::move(incoming);
      pendingRevision = requestRevision;
      cachePending = true;
      published.online = false;
      strlcpy(published.state, "saving_bindings", sizeof(published.state));
    } else {
      completedSyncRevision = requestRevision;
      published.lastSync = utc();
      published.online = true;
      strlcpy(published.state, "online", sizeof(published.state));
    }
  }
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
  void retry() { delay = retrySeconds(delay); until = seconds() + delay; }
  void reset() { until = 0; delay = 0; }
  bool ready() const { return seconds() >= until; }
};

bool doneLocked(uint32_t sequence) {
  for (uint8_t i = 0; i < doneCount; ++i) if (doneSeqs[i] == sequence) return true;
  return false;
}
bool heldLocked(uint32_t sequence, uint64_t now) {
  for (const auto &h : held) if (h.sequence == sequence && now < h.until) return true;
  return false;
}
void hold(uint32_t sequence, uint32_t pauseSeconds) {
  Lock lock;
  Held *slot = &held[0];
  for (auto &h : held) {
    if (h.sequence == sequence || !h.sequence) { slot = &h; break; }
    if (h.until < slot->until) slot = &h;
  }
  *slot = {sequence, seconds() + pauseSeconds};
}
void blockNode(uint16_t node, const char *state) {
  forwardState(node, state);
  if (!nodeId(node)) return;
  Lock lock;
  if (!blockedNode[node]) { blockedNode[node] = true; windowDirty = true; }
}
// A record is finished: forwarded (website stored it or already had it) or
// skipped (the website can never accept it). Either way it may be released.
void finish(const StoredRecord &record, bool forwardedOk, const char *state) {
  if (forwardedOk) forwarded(record.client);
  else forwardState(record.client, state);
  Lock lock;
  if (!doneLocked(record.sequence)) {
    if (doneCount < kDoneCapacity) doneSeqs[doneCount++] = record.sequence;
    else {
      uint8_t newest = 0;
      for (uint8_t i = 1; i < doneCount; ++i) if (doneSeqs[i] > doneSeqs[newest]) newest = i;
      if (record.sequence < doneSeqs[newest]) doneSeqs[newest] = record.sequence;
    }
  }
  if (!forwardedOk) {
    ++published.skippedRecords;
    published.parkedSequence = record.sequence;
  }
  consumeWanted = true;
  windowDirty = true;
}

bool forwardDurable(const Credentials &config, const GatewayStatus &gateway, Backoff &retry) {
  if (!retry.ready()) return false;
  StoredRecord records[kWindow];
  uint8_t count;
  {
    Lock lock;
    count = windowCount;
    for (uint8_t i = 0; i < count; ++i) records[i] = window[i];
  }
  const uint64_t now = seconds();
  for (uint8_t i = 0; i < count; ++i) {
    const StoredRecord &record = records[i];
    {
      Lock lock;
      if (doneLocked(record.sequence) || heldLocked(record.sequence, now)) continue;
    }
    if (record.generation != gateway.generationTag) {
      // The binding of an older network is unknown: never guess the card.
      finish(record, false, "record_from_previous_network");
      continue;
    }
    Card card;
    ClientState c;
    if (!usableBinding(gateway, record.client, card, c)) { blockNode(record.client, "waiting_for_binding"); continue; }
    if (!strcmp(fingerprint(card, c), "mismatch")) { blockNode(record.client, "fingerprint_mismatch"); continue; }
    fort::lora_app::Record app;
    fort::iot::Event event;
    char body[sizeof(event.json) + 64];
    size_t n = 0;
    if (fort::lora_app::decode(record.bytes, record.length, app) &&
        fort::lora_app::toWebsiteEvent(app, card.identity, event))
      n = ingestRequest(record.client, event, body, sizeof(body));
    if (!n) { finish(record, false, "record_identity_invalid"); continue; }
    // A generation/node retains its first forwarded identity. A website-side
    // reassignment must never retag older records acknowledged by the radio.
    Pin pin{};
    pin.generation = record.generation;
    if (mbedtls_sha256(reinterpret_cast<const uint8_t *>(&card.identity), sizeof(card.identity), pin.identity, 0))
      return false;
    {
      Lock lock;
      if (pinnedSeq != record.sequence || memcmp(&wantPin, &pin, sizeof(pin))) {
        if (!pinSeq) { wantPin = pin; pinSeq = record.sequence; pinNode = record.client; }
        return false;  // the storage owner verifies the pin first
      }
    }
    bool pinBad;
    {
      Lock lock;
      pinBad = pinFailed;
      if (pinBad) strlcpy(published.error, "binding_pin_mismatch_or_write_failed", sizeof(published.error));
    }
    if (pinBad) { finish(record, false, "record_identity_changed"); continue; }
    const int code = post(config, body, n);
    switch (delivery(code)) {
      case Delivery::Consume:
        finish(record, true, "forwarded");
        retry.reset();
        break;
      case Delivery::Skip:
        httpError("ingest", code);
        finish(record, false, "rejected_by_website");
        break;
      case Delivery::Hold:
        httpError("ingest", code);
        hold(record.sequence, 60);
        forwardState(record.client, "held_by_website");
        break;
      case Delivery::Retry:
        httpError("ingest", code);
        retry.retry();
        forwardState(record.client, "retrying");
        break;
    }
    return true;
  }
  return false;
}

bool forwardTelemetry(const Credentials &config, const GatewayStatus &gateway, uint16_t &next) {
  if (!gateway.population) return false;
  for (uint16_t examined = 0; examined < gateway.population; ++examined) {
    const uint16_t pos = next++ % gateway.population;
    ClientState c;
    if (!client(pos, c) || !c.hasTelemetry || !nodeId(c.id)) continue;
    const auto &live = c.live;
    Card card;
    {
      Lock lock;
      if (pendingLocked(c.id, gateway.generationTag) || forwards[c.id].telemetryUs == live.receivedUs ||
          !bindingLocked(gateway.generationTag, c.id, card))
        continue;
    }
    if (!strcmp(fingerprint(card, c), "mismatch")) continue;
    fort::lora_app::Record app{};
    app.kind = fort::lora_app::POWER_TELEMETRY;
    app.profile = live.profile; app.key = live.key; app.sequence = live.sequence;
    app.captured = live.captured; app.energy = live.energy;
    app.currentPresent = live.currentPresent; app.currentA = live.current;
    fort::iot::Event event;
    char body[sizeof(event.json) + 64];
    const size_t n = fort::lora_app::toWebsiteEvent(app, card.identity, event) ?
        ingestRequest(c.id, event, body, sizeof(body)) : 0;
    {
      Lock lock;
      forwards[c.id].telemetryUs = live.receivedUs;
    }
    if (!n) continue;
    const int code = post(config, body, n);
    if (delivery(code) == Delivery::Consume) forwarded(c.id);
    else httpError("telemetry", code);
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
  Credentials remote;
  WifiSettings sta;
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
    if (heap_caps_get_free_size(kHeapCaps) < kTlsFree || heap_caps_get_largest_free_block(kHeapCaps) < kTlsLargest) {
      if (!lastHeapNotice || seconds() >= lastHeapNotice + 30) {
        lastHeapNotice = seconds();
        Serial.printf("[Website] cycle skipped: internal free=%u largest=%u\n",
                      unsigned(heap_caps_get_free_size(kHeapCaps)), unsigned(heap_caps_get_largest_free_block(kHeapCaps)));
        Lock lock;
        ++published.heapSkips;
      }
      setState("heap_wait", false, "website_low_heap");
      nextSync = 0;
      continue;
    }
    if (refreshSeen != currentRevision) {
      refreshSeen = currentRevision; nextSync = 0; syncRetry.reset();
      durableRetry.reset(); nextBindAt = 0;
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
    if (liveTurn && forwardTelemetry(remote, gateway, nextLive)) { liveTurn = false; continue; }
    if (forwardDurable(remote, gateway, durableRetry)) { liveTurn = true; continue; }
    forwardTelemetry(remote, gateway, nextLive);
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
bool init() { mutex = xSemaphoreCreateMutex(); return mutex; }
bool start() {
  return mutex && xTaskCreatePinnedToCore(task, "gw-website", 12288, nullptr, 1, nullptr, 0) == pdPASS;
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
void nodeView(uint32_t generation, const ClientState &c, NodeView &out) {
  if (!mutex || !nodeId(c.id)) return;
  Lock lock;
  if (!bindingLocked(generation, c.id, out.card)) {
    out.card = {};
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
  return candidateLocked(index, out, nullptr);
}
bool candidateAvailable(const char *device) {
  if (!mutex) return false;
  Lock lock;
  Card entry;
  return candidateLocked(0, entry, device);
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
  const size_t n = prefs.getBytesLength(kCache);
  Buffer cached;
  if (n && n <= kMaxCache && valid(remote) && cached.reserve(n) &&
      prefs.getBytes(kCache, cached.data.get(), n) == n && validCache(cached.data.get(), n, credentialScope(remote)))
    cached.size = n;
  IntentRef storedIntents[kLastNode + 1]{};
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
  bindings = std::move(cached);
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

void storageTick(Outbox &outbox, MakeFile makeFile) {
  std::unique_ptr<SettingsUpdate> update;
  Buffer persist;
  uint32_t cacheRevision = 0, bindRevision = 0, pinning = 0;
  bool wantConsume = false;
  uint16_t bindNode = 0;
  {
    Lock lock;
    update = std::move(settingsUpdate);
    bindNode = wantBindNode;
    wantBindNode = 0;
    bindRevision = revision;
    wantConsume = consumeWanted;
    pinning = pinSeq;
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
  if (persist.size) {
    bool current;
    {
      Lock lock;
      current = cacheRevision == revision;
    }
    const bool ok = current && writeVerified(kCache, persist.data.get(), persist.size);
    Lock lock;
    cachePending = false;
    if (cacheRevision == revision && ok) {
      bindings = std::move(persist);
      for (auto &blocked : blockedNode) blocked = false;
      windowDirty = true;
      published.lastSync = utc();
      published.online = true;
      completedSyncRevision = cacheRevision;
      strlcpy(published.state, "online", sizeof(published.state));
    } else if (cacheRevision == revision) {
      cacheFailed = true;
      strlcpy(published.state, "sync_error", sizeof(published.state));
      strlcpy(published.error, "binding_cache_write_or_readback_failed", sizeof(published.error));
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
      bool already = false, eligible = false, candidateFound = false;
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
          already = job.intent.unbind ? !sameDevice : sameDevice;
          candidateFound = job.intent.unbind ? sameDevice :
              !bound && candidateLocked(0, current, job.intent.device);
        }
      }
      if (already) cancelIntent(bindNode);
      else if (eligible && candidateFound) {
        if (!job.intent.unbind) {
          job.file.reset(new (std::nothrow) PairingReply);
          if (job.file) job.error = makeFile(bindNode, job.intent.generation, *job.file);
        }
        Lock lock;
        bindingReply = std::move(job);
      } else if (eligible) forwardState(bindNode, "bind_card_unavailable");
    }
  }
  if (pinning) {
    Pin requested;
    uint16_t node;
    {
      Lock lock;
      requested = wantPin;
      node = pinNode;
    }
    bool ready = false;
    if (nodeId(node)) {
      char key[10]; keyFor(key, 'p', node);
      Preferences prefs;
      Pin old;
      bool exists = false, readable = true;
      if (prefs.begin(kNamespace, true, kPartition) && prefs.isKey(key)) {
        exists = true;
        readable = prefs.getBytes(key, &old, sizeof(old)) == sizeof(old);
      }
      prefs.end();
      ready = readable && ((!exists || old.generation != requested.generation) ?
          writeVerified(key, &requested, sizeof(requested)) : !memcmp(&old, &requested, sizeof(old)));
    }
    Lock lock;
    pinFailed = !ready;
    pinnedSeq = pinning;
    pinSeq = 0;
  }
  if (wantConsume) {
    static uint64_t nextConsumeTry = 0;
    uint32_t target;
    {
      Lock lock;
      target = releasable(outbox.consumed(), doneSeqs, doneCount);
    }
    if (target <= outbox.consumed()) {
      Lock lock;
      consumeWanted = false;
    } else if (seconds() >= nextConsumeTry) {
      const bool ok = outbox.consume(target);
      Lock lock;
      if (ok) {
        uint8_t kept = 0;
        for (uint8_t i = 0; i < doneCount; ++i) if (doneSeqs[i] > target) doneSeqs[kept++] = doneSeqs[i];
        doneCount = kept;
        windowDirty = true;
        nextConsumeTry = 0;
      } else {
        strlcpy(published.error, "consume_write_or_readback_failed", sizeof(published.error));
        nextConsumeTry = seconds() + 5;
      }
    }
  }
  // Cache the next unfinished records so HTTPS never reads flash and the
  // dashboard's independent page requests cannot race the website cursor.
  static uint32_t examinedLast = 0, examinedCursor = 0;
  bool refill;
  {
    Lock lock;
    refill = windowDirty;
    windowDirty = false;
  }
  if (outbox.online() && (refill || outbox.lastSequence() != examinedLast || outbox.consumed() != examinedCursor)) {
    examinedLast = outbox.lastSequence();
    examinedCursor = outbox.consumed();
    StoredRecord found[kWindow];
    uint8_t count = 0;
    const uint64_t first = std::max(uint64_t(examinedCursor) + 1, uint64_t(outbox.oldestRetained()));
    const uint64_t last = std::min(uint64_t(examinedLast), first + kScanLimit - 1);
    for (uint64_t n = first; n <= last && count < kWindow; ++n) {
      StoredRecord record{};
      if (!outbox.read(uint32_t(n), record)) continue;
      Lock lock;
      if (doneLocked(record.sequence)) continue;
      if (nodeId(record.client) && blockedNode[record.client]) continue;
      found[count++] = record;
    }
    Lock lock;
    for (uint8_t i = 0; i < count; ++i) window[i] = found[i];
    windowCount = count;
  }
}
}  // namespace gw::adaptive::website
#endif
