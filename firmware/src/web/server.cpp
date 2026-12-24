// SPDX-License-Identifier: GPL-3.0-only
#include "app/runtime.h"
#include "assets.h"
#include <WiFi.h>
#include <esp_http_server.h>
#include <ArduinoJson.h>
#include <esp_system.h>
#include <Preferences.h>
#include <nvs.h>
#include "core/access_settings.h"
#include "app/oled_status.h"
#include "chunk_writer.h"
#include "code_limiter.h"
#include "serial_line.h"
#include <cstddef>
#include <lwip/sockets.h>
#include <unistd.h>
#if defined(GATEWAY_STACK_ADAPTIVE)
#include <cmath>
#include <esp_timer.h>
#include "adaptive/heap_admission.h"
#include "adaptive/heap_trace.h"
#include "adaptive/pairing_assignments.h"
#include "adaptive/runtime.h"
#include "adaptive/website.h"
#include "adaptive/website_error.h"
#include "adaptive/uplink_serial.h"
#include "board/reference.h"
#endif
namespace gw {
namespace {
httpd_handle_t server = nullptr;
char accessCode[access::kMaxLength + 1]{};
bool accessStored = false;
// A page that sent the correct code gets this value, new at every start, and
// returns it with each request. It never waits for the limit of wrong codes.
char webSession[17]{};
CodeLimiter codeLimiter;  // Only the HTTP task uses it.
uint32_t commandId = 0;
#if !defined(GATEWAY_STACK_ADAPTIVE)
View view;
#endif
bool webReady = false;

// ArduinoJson owns decoded strings even on parse failure. Track allocation
// lengths so both discarded reallocations and document destruction wipe them.
class ProvisionAllocator final : public ArduinoJson::Allocator {
  struct alignas(std::max_align_t) Header { size_t size; };
 public:
  void *allocate(size_t size) override {
    if (size > SIZE_MAX - sizeof(Header)) return nullptr;
    auto *p = static_cast<Header *>(malloc(sizeof(Header) + size));
    if (!p) return nullptr;
    p->size = size;
    return p + 1;
  }
  void deallocate(void *ptr) override {
    if (!ptr) return;
    auto *p = static_cast<Header *>(ptr) - 1;
    wipe(ptr, p->size);
    free(p);
  }
  void *reallocate(void *ptr, size_t size) override {
    if (!size) { deallocate(ptr); return nullptr; }
    if (!ptr) return allocate(size);
    void *next = allocate(size);
    if (!next) return nullptr;
    const size_t old = (static_cast<Header *>(ptr) - 1)->size;
    memcpy(next, ptr, old < size ? old : size);
    deallocate(ptr);
    return next;
  }
};

#if defined(GATEWAY_STACK_ADAPTIVE)
bool localSocket(int socket) {
  sockaddr_storage local{};
  socklen_t size = sizeof(local);
  if (getsockname(socket, reinterpret_cast<sockaddr *>(&local), &size) != 0) return false;
  uint32_t address;
  if (local.ss_family == AF_INET) address = reinterpret_cast<const sockaddr_in &>(local).sin_addr.s_addr;
#if CONFIG_LWIP_IPV6
  else if (local.ss_family == AF_INET6) {
    // ESP-IDF's dual-stack listener represents an IPv4 peer as ::ffff:a.b.c.d.
    const auto &ipv6 = reinterpret_cast<const sockaddr_in6 &>(local).sin6_addr;
    if (!IN6_IS_ADDR_V4MAPPED(&ipv6)) return false;
    memcpy(&address, ipv6.s6_addr + 12, sizeof(address));
  }
#endif
  else return false;
  if (address == uint32_t(WiFi.softAPIP())) return true;
#if defined(GATEWAY_STRESS)
  return address == htonl(INADDR_LOOPBACK);
#else
  return false;
#endif
}
bool localDashboard(httpd_req_t *req) { return localSocket(httpd_req_to_sockfd(req)); }
// The server closes a connection from the factory network before it reads from
// it. One slow request there would otherwise hold the only HTTP task.
// ESP-IDF 5.5.5 closes a refused socket twice: with the session and again after
// accept(). Between them another task can get the same number, for example for an
// upload. closeSocket() therefore leaves out the first one. HTTP task only.
int refusedSocket = -1;
esp_err_t openSocket(httpd_handle_t, int socket) {
  if (localSocket(socket)) return ESP_OK;
  refusedSocket = socket;
  return ESP_FAIL;
}
void closeSocket(httpd_handle_t, int socket) {
  if (socket == refusedSocket) refusedSocket = -1;
  else close(socket);
}
#endif
bool headerEquals(httpd_req_t *req, const char *name, const char *expected) {
  char value[access::kMaxLength + 2]{};
  const size_t size = strlen(expected);
  return size && size < sizeof(value) && httpd_req_get_hdr_value_len(req, name) == size &&
         httpd_req_get_hdr_value_str(req, name, value, sizeof(value)) == ESP_OK &&
         equal(reinterpret_cast<const uint8_t *>(value), reinterpret_cast<const uint8_t *>(expected), size);
}
// The last four bytes of the address of the client, IPv4 or IPv6.
uint32_t peerAddress(httpd_req_t *req) {
  sockaddr_storage peer{};
  socklen_t size = sizeof(peer);
  uint32_t address = 0;
  if (getpeername(httpd_req_to_sockfd(req), reinterpret_cast<sockaddr *>(&peer), &size) != 0) return 0;
  if (peer.ss_family == AF_INET) address = reinterpret_cast<const sockaddr_in &>(peer).sin_addr.s_addr;
#if CONFIG_LWIP_IPV6
  else memcpy(&address, reinterpret_cast<const sockaddr_in6 &>(peer).sin6_addr.s6_addr + 12, sizeof(address));
#endif
  return address;
}
esp_err_t text(httpd_req_t *req, int status, const char *body) {
  httpd_resp_set_status(req, status == 401   ? "401 Unauthorized"
                             : status == 429 ? "429 Too Many Requests"
                             : status == 503 ? "503 Service Unavailable"
                             : status == 202 ? "202 Accepted"
                             : status == 413 ? "413 Payload Too Large"
                             : status == 400 ? "400 Bad Request"
                             : status == 403 ? "403 Forbidden"
                                             : "200 OK");
  httpd_resp_set_type(req, "text/plain; charset=utf-8");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  httpd_resp_set_hdr(req, "X-Content-Type-Options", "nosniff");
  return httpd_resp_sendstr(req, body);
}
bool authorized(httpd_req_t *req) {
#if defined(GATEWAY_STACK_ADAPTIVE)
  if (!localDashboard(req)) { text(req, 403, "Connect to the Gateway access point"); return false; }
#endif
#if defined(GATEWAY_STACK_ADAPTIVE)
  // First setup (nothing saved yet): no access code. A page from the internet
  // that points its own name at this address must not use that.
  if (!accessStored) {
#if !defined(GATEWAY_STRESS)
    char host[32]{};
    if (httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) != ESP_OK || !access::ownHost(host)) {
      text(req, 403, "Open http://192.168.4.1");
      return false;
    }
#endif
    return true;
  }
#endif
  const bool signedIn = headerEquals(req, "X-Gateway-Session", webSession);
  const bool missing = !httpd_req_get_hdr_value_len(req, "X-Commissioning-Token");
  const uint32_t peer = peerAddress(req);
  const uint64_t waitMs = signedIn ? 0 : codeLimiter.waitMs(peer, mono());
  if (waitMs && !missing) {
    char seconds[12], message[64];
    snprintf(seconds, sizeof(seconds), "%u", unsigned((waitMs + 999) / 1000));
    snprintf(message, sizeof(message), "Wait %s s before the access code is checked", seconds);
    httpd_resp_set_hdr(req, "Retry-After", seconds);
    text(req, 429, message);
    return false;
  }
  if (!headerEquals(req, "X-Commissioning-Token", accessCode)) {
    if (!signedIn && !missing) codeLimiter.wrong(peer, mono());
    text(req, 401, "Commissioning access code required");
    return false;
  }
  if (!signedIn) httpd_resp_set_hdr(req, "X-Gateway-Session", webSession);
  return true;
}
esp_err_t json(httpd_req_t *req, JsonDocument &doc, int status = 200) {
  String out;
  serializeJson(doc, out);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  httpd_resp_set_hdr(req, "X-Content-Type-Options", "nosniff");
  if (status == 202)
    httpd_resp_set_status(req, "202 Accepted");
  return httpd_resp_send(req, out.c_str(), out.length());
}
void hex64(uint64_t n, char *out) {
  snprintf(out, 17, "%016llx", (unsigned long long)n);
}
esp_err_t index(httpd_req_t *req) {
#if defined(GATEWAY_STACK_ADAPTIVE)
  if (!localDashboard(req)) return text(req, 403, "Connect to the Gateway access point");
#endif
  codeLimiter.waitMs(peerAddress(req), mono());  // The wait passes while the operator types.
  httpd_resp_set_type(req, "text/html; charset=utf-8");
  httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
  httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
  httpd_resp_set_hdr(req, "X-Content-Type-Options", "nosniff");
  httpd_resp_set_hdr(
      req, "Content-Security-Policy",
      "default-src 'none'; script-src 'unsafe-inline'; style-src 'unsafe-inline'; connect-src "
      "'self'; img-src 'self' blob:; object-src 'none'; base-uri 'none'; frame-ancestors 'none'");
  return httpd_resp_send(req, reinterpret_cast<const char *>(DashboardGzip), DashboardSize);
}
#if !defined(GATEWAY_STACK_ADAPTIVE)
esp_err_t status(httpd_req_t *req) {
  if (!authorized(req))
    return ESP_OK;
  if (!snapshot(view))
    return text(req, 503, "Gateway starting");
  JsonDocument d;
  d["revision"] = view.revision;
  d["network"] = view.network;
  d["gateway"] = view.gateway;
  d["radioEnabled"] = view.radioEnabled;
  d["initialized"] = view.initialized;
  d["radioCode"] = view.radioCode;
  d["phase"] = view.phase;
  char hex[17];
  hex64(view.boot, hex);
  d["boot"] = hex;
  d["uptime"] = view.uptime;
  d["dutyWait"] = view.dutyWait;
  d["autoRefreshIntervalMs"] = RefreshIntervalMs;
  d["autoRefreshGraceMs"] = RefreshGraceMs;
  d["automaticPolls"] = view.automaticPolls;
  d["automaticPollErrors"] = view.automaticPollErrors;
  d["storage"] = view.storage;
  d["sequences"] = view.sequences;
  d["fsMounted"] = view.fsMounted;
  d["archiveHealthy"] = view.archiveHealthy;
  d["archiveCount"] = view.archiveCount;
  d["sessionSlots"] = view.sessionSlots;
  d["flashUsed"] = view.flashUsed;
  d["flashTotal"] = view.flashTotal;
  d["physicalCRC"] = view.physicalCRC;
  d["driverErrors"] = view.driverErrors;
  d["freeHeap"] = ESP.getFreeHeap();
  d["minimumHeap"] = ESP.getMinFreeHeap();
  d["radioStackMin"] = view.radioStackMin;
  d["storageStackMin"] = view.storageStackMin;
  d["httpStackMin"] = uxTaskGetStackHighWaterMark(nullptr);
  d["queueDrops"] = view.queueDrops;
  d["txDepth"] = view.txDepth;
  d["expired"] = view.expired;
  d["coalesced"] = view.coalesced;
  d["utc"] = nullptr;
  d["ackAirMs"] = airtimeUs(view.phy, 41) / 1000.;
  d["telemetryAirMs"] = airtimeUs(view.phy, 72) / 1000.;
  JsonObject p = d["phy"].to<JsonObject>();
  p["hz"] = view.phy.hz;
  p["bw"] = view.phy.bw;
  p["preamble"] = view.phy.preamble;
  p["sf"] = view.phy.sf;
  p["cr"] = view.phy.cr;
  p["sync"] = view.phy.sync;
  p["dbm"] = view.phy.dbm;
  JsonObject c = d["counters"].to<JsonObject>();
#define COUNT(name) c[#name] = view.counters.name
  COUNT(rx);
  COUNT(accepted);
  COUNT(tx);
  COUNT(acks);
  COUNT(duplicates);
  COUNT(auth);
  COUNT(malformed);
  COUNT(unknown);
  COUNT(disabled);
  COUNT(address);
  COUNT(replay);
  COUNT(session);
  COUNT(correlation);
  COUNT(timeouts);
  COUNT(queueDrops);
  COUNT(recordErrors);
  COUNT(validated);
  COUNT(durable);
  COUNT(lateAck);
  COUNT(storageErrors);
  c["cadBusy"] = view.cadBusy;
  c["cadClear"] = view.cadClear;
  c["cadErrors"] = view.cadErrors;
  c["cadDeferred"] = view.cadDeferred;
#undef COUNT
  JsonArray nodes = d["nodes"].to<JsonArray>();
  d["inventoryCapacity"] = InventoryCapacity;
  for (unsigned i = 0; i < 16; i++) {
    const NodeView &n = view.nodes[i];
    if (!n.occupied)
      continue;
    JsonObject o = nodes.add<JsonObject>();
    o["index"] = i;
    o["network"] = n.network;
    o["id"] = n.id;
    o["enabled"] = n.enabled;
    o["hasKey"] = n.hasKey;
    o["revision"] = n.revision;
    o["name"] = n.name;
    o["location"] = n.location;
    o["notes"] = n.notes;
    o["firmware"] = n.firmware;
    if (n.session) {
      hex64(n.session, hex);
      o["session"] = hex;
    } else
      o["session"] = nullptr;
    if (n.candidate) {
      hex64(n.candidate, hex);
      o["candidate"] = hex;
    } else
      o["candidate"] = nullptr;
    o["helloAcked"] = n.helloAcked;
    o["hasLive"] = n.hasLive;
    o["hasLastValid"] = n.hasLastValid;
    o["lastValidAge"] = n.hasLastValid ? view.uptime - n.lastValidReceived : 0;
    o["receiveAge"] = n.hasLive ? view.uptime - n.received : 0;
    o["request"] = requestName(n.request);
    o["correlation"] = n.correlation;
    o["rssi"] = n.rssi;
    o["snr"] = n.snr;
    o["accepted"] = n.accepted;
    o["duplicates"] = n.duplicates;
    o["lastSequence"] = n.lastSequence;
    o["lastType"] = n.lastType;
    if (n.accepted || n.duplicates)
      o["packetAge"] = view.uptime - n.lastPacketReceived;
    else
      o["packetAge"] = nullptr;
    JsonObject l = o["live"].to<JsonObject>();
    l["flags"] = n.live.flags;
    l["correlation"] = n.live.correlation;
    l["utc"] = n.live.utc;
    l["sampleAge"] = n.live.sampleAge;
    l["day"] = n.live.day;
    l["revision"] = n.live.revision;
    l["profile"] = n.live.profile;
    l["meterId"] = n.live.meterId;
    JsonObject last = o["lastValid"].to<JsonObject>();
    if (n.hasLastValid && std::isfinite(n.lastValid.kwh)) last["kwh"] = n.lastValid.kwh;
    else last["kwh"] = nullptr;
    last["utc"] = n.hasLastValid ? n.lastValid.utc : 0;
    last["profile"] = n.hasLastValid ? n.lastValid.profile : 0;
    last["meterId"] = n.hasLastValid ? n.lastValid.meterId : 0;
    last["sampleAge"] = n.hasLastValid ? n.lastValid.sampleAge : 0;
    if (n.hasLive && (n.live.flags & 1) && std::isfinite(n.live.kwh))
      l["kwh"] = n.live.kwh;
    else
      l["kwh"] = nullptr;
  }
  JsonArray results = d["results"].to<JsonArray>();
  for (const auto &r : view.results)
    if (r.id) {
      JsonObject o = results.add<JsonObject>();
      o["id"] = r.id;
      o["ok"] = r.ok;
      o["message"] = r.message;
    }
  return json(req, d);
}
bool number(JsonVariantConst v, uint32_t lo, uint32_t hi, uint32_t &out) {
  if (!v.is<uint32_t>())
    return false;
  uint32_t n = v.as<uint32_t>();
  if (n < lo || n > hi)
    return false;
  out = n;
  return true;
}
bool stringField(JsonVariantConst v, char *out, size_t capacity) {
  if (!v.is<const char *>())
    return false;
  const char *str = v.as<const char *>();
  size_t n = strlen(str);
  if (n >= capacity)
    return false;
  for (size_t i = 0; i < n; i++)
    if (uint8_t(str[i]) < 32)
      return false;
  memcpy(out, str, n + 1);
  return true;
}
int digit(char c) {
  return c >= '0' && c <= '9'   ? c - '0'
         : c >= 'a' && c <= 'f' ? c - 'a' + 10
         : c >= 'A' && c <= 'F' ? c - 'A' + 10
                                : -1;
}
bool parseNode(JsonVariantConst v, Node &n) {
  uint32_t a, b;
  if (!number(v["network"], 1, 65535, a) || !number(v["id"], 1, 65534, b) ||
      !v["enabled"].is<bool>())
    return false;
  n.network = uint16_t(a);
  n.id = uint16_t(b);
  n.enabled = v["enabled"];
  if (!stringField(v["name"], n.name, sizeof(n.name)) ||
      !stringField(v["location"], n.location, sizeof(n.location)) ||
      !stringField(v["notes"], n.notes, sizeof(n.notes)))
    return false;
  const char *key = v["key"] | "";
  size_t len = strlen(key);
  if (len && len != 64)
    return false;
  if (len)
    for (unsigned i = 0; i < 32; i++) {
      int h = digit(key[i * 2]), l = digit(key[i * 2 + 1]);
      if (h < 0 || l < 0)
        return false;
      n.key[i] = uint8_t(h * 16 + l);
    }
  bool testKey = true;
  for (unsigned i = 0; i < 32; i++)
    testKey &= n.key[i] == i;
  return !testKey && (!len || hasKey(n));
}
esp_err_t command(httpd_req_t *req) {
  if (!authorized(req))
    return ESP_OK;
  if (req->content_len == 0 || req->content_len > 1536)
    return text(req, 413, "Command body limit is 1536 bytes");
  char type[48]{};
  if (httpd_req_get_hdr_value_str(req, "Content-Type", type, sizeof(type)) != ESP_OK ||
      strncmp(type, "application/json", 16))
    return text(req, 400, "JSON required");
  char body[1537]{};
  size_t pos = 0;
  const uint64_t started = mono();
  while (pos < req->content_len) {
    if (mono() - started > 3000) {
      wipe(body, sizeof(body));
      return text(req, 400, "Command receive deadline exceeded");
    }
    int n = httpd_req_recv(req, body + pos, req->content_len - pos);
    if (n <= 0) {
      wipe(body, sizeof(body));
      return text(req, 400, "Incomplete command");
    }
    pos += size_t(n);
  }
  ProvisionAllocator allocator;
  JsonDocument d(&allocator);
  DeserializationError e = deserializeJson(d, body, pos, DeserializationOption::NestingLimit(4));
  wipe(body, sizeof(body));
  if (e)
    return text(req, 400, "Invalid JSON");
  Command c;
  uint32_t n = 0;
  bool ok = number(d["expected"], 0, UINT32_MAX, c.expected);
  const char *action = d["action"] | "";
  if (!strcmp(action, "saveGateway")) {
    c.type = CommandType::SaveGateway;
    ok = ok && number(d["network"], 1, 65535, n);
    c.network = uint16_t(n);
    ok = ok && number(d["gateway"], 1, 65534, n);
    c.gateway = uint16_t(n);
    ok = ok && d["enabled"].is<bool>();
    c.enabled = d["enabled"] | false;
    ok = ok && number(d["hz"], 803000000, 930000000, c.phy.hz);
    ok = ok && number(d["bw"], 125, 500, n);
    c.phy.bw = uint16_t(n);
    ok = ok && number(d["preamble"], 8, 64, n);
    c.phy.preamble = uint16_t(n);
    ok = ok && number(d["sf"], 7, 12, n);
    c.phy.sf = uint8_t(n);
    ok = ok && number(d["cr"], 5, 8, n);
    c.phy.cr = uint8_t(n);
    ok = ok && number(d["sync"], 0, 255, n);
    c.phy.sync = uint8_t(n);
    ok = ok && number(d["dbm"], 0, 22, n);
    c.phy.dbm = int8_t(n);
    ok = ok && validPhy(c.phy);
  } else {
    ok = ok && number(d["index"], 0, 15, n);
    c.index = uint8_t(n);
    if (!strcmp(action, "saveNode")) {
      c.type = CommandType::SaveNode;
      ok = ok && parseNode(d["node"], c.node);
    } else if (!strcmp(action, "deleteNode"))
      c.type = CommandType::DeleteNode;
    else if (!strcmp(action, "live"))
      c.type = CommandType::Live;
    else if (!strcmp(action, "checkpoint")) {
      c.type = CommandType::Checkpoint;
      ok = ok && number(d["day"], 0, MaxUTC / 86400, c.day) && (c.day == 0 || validDay(c.day));
    } else
      ok = false;
  }
  if (!ok) {
    wipe(&c, sizeof(c));
    d.clear();
    return text(req, 400, "Invalid command fields");
  }
  c.id = ++commandId;
  if (!c.id)
    c.id = ++commandId;
  uint32_t id = c.id;
  ok = submit(c);
  wipe(&c, sizeof(c));
  d.clear();
  if (!ok)
    return text(req, 503, "Command queue full; retry later");
  JsonDocument r;
  r["id"] = id;
  r["state"] = "queued";
  return json(req, r, 202);
}
#endif
#if defined(GATEWAY_STACK_ADAPTIVE)
// httpd runs its handlers in one task, so one buffer serves every response.
char chunkBuffer[1024];
ChunkWriter chunks(httpd_req_t *req) {
  return ChunkWriter(chunkBuffer, sizeof(chunkBuffer), [](void *context, const char *bytes, size_t size) {
    return httpd_resp_send_chunk(static_cast<httpd_req_t *>(context), bytes, size) == ESP_OK;
  }, req);
}
#endif
esp_err_t logs(httpd_req_t *req) {
  if (!authorized(req))
    return ESP_OK;
  httpd_resp_set_type(req, "text/plain; charset=utf-8");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
#if defined(GATEWAY_STACK_ADAPTIVE)
  adaptive::HeapSpan span(adaptive::HeapOp::Logs);
  ChunkWriter out = chunks(req);
  char line[kLogLine];
  for (uint32_t position = 0; out.ok() && nextLogLine(position, line);) {
    out.text(line);
    out.text("\n");
  }
  return out.flush() ? httpd_resp_send_chunk(req, nullptr, 0) : ESP_FAIL;
#else
  String s = exportLog();
  return httpd_resp_send(req, s.c_str(), s.length());
#endif
}
#if !defined(GATEWAY_STACK_ADAPTIVE)
esp_err_t archiveList(httpd_req_t *req) {
  if (!authorized(req))
    return ESP_OK;
  if (!snapshot(view))
    return text(req, 503, "Gateway starting");
  JsonDocument d;
  JsonArray a = d["archives"].to<JsonArray>();
  char hex[17];
  for (unsigned i = 0; i < 64; i++) {
    const ArchiveInfo &x = view.archives[i];
    if (!x.used)
      continue;
    JsonObject o = a.add<JsonObject>();
    o["index"] = i;
    o["network"] = x.network;
    o["node"] = x.node;
    o["day"] = x.day;
    o["revision"] = x.revision;
    hex64(x.boot, hex);
    o["boot"] = hex;
    o["received"] = x.received;
  }
  return json(req, d);
}
esp_err_t archiveRecord(httpd_req_t *req) {
  if (!authorized(req))
    return ESP_OK;
  char query[32]{}, slot[8]{};
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
      httpd_query_key_value(query, "slot", slot, sizeof(slot)) != ESP_OK)
    return text(req, 400, "Archive slot required");
  char *end = nullptr;
  unsigned long i = strtoul(slot, &end, 10);
  if (!slot[0] || *end || i >= 64)
    return text(req, 400, "Invalid archive slot");
  uint8_t bytes[ArchiveBytes];
  if (!readArchive(uint8_t(i), bytes))
    return text(req, 503, "Archive read unavailable; retry");
  Record r;
  if (!decodeRecord(bytes + 48, 446, r))
    return text(req, 503, "Archive validation failed");
  JsonDocument d;
  d["schema"] = 3;
  d["network"] = u16(bytes);
  d["node"] = u16(bytes + 2);
  d["day"] = r.day;
  d["revision"] = r.revision;
  d["generation"] = r.generation;
  char h[17];
  hex64(u64(bytes + 8), h);
  d["receiveBoot"] = h;
  d["receiveMonotonicMs"] = u64(bytes + 16);
  d["gatewayUTC"] = nullptr;
  JsonArray points = d["points"].to<JsonArray>();
  for (unsigned j = 0; j < 10; j++) {
    const Point &p = r.points[j];
    JsonObject o = points.add<JsonObject>();
    o["minuteWIB"] = CaptureMinutes[j];
    o["status"] = p.status == 1 ? "recorded" : p.status == 2 ? "missed" : "waiting";
    if (p.status != 1) {
      o["kwh"] = nullptr;
      continue;
    }
    o["kwh"] = p.energy;
    o["startedUTC"] = p.started;
    o["capturedUTC"] = p.captured;
    o["profileId"] = p.profile;
    o["savedMeterId"] = p.meterId;
    o["modbusSlaveId"] = p.slave;
    o["baud"] = p.baud;
    o["parity"] = String(p.parity);
    o["direction"] = p.direction;
    o["ptNumerator"] = p.ptNum;
    o["ptDenominator"] = p.ptDen;
    o["ct"] = p.ct;
    o["raw"] = p.raw;
    o["generation"] = p.generation;
  }
  return json(req, d);
}
#else
#include "adaptive_api.inc"
#endif
// Preferences does not tell a missing record from a failed read. NVS does.
access::Read readAccess(uint8_t (&record)[access::kRecordMax], size_t &size) {
  nvs_handle_t handle;
  esp_err_t error = nvs_open(access::kNamespace, NVS_READONLY, &handle);
  if (error == ESP_OK) {
    size = sizeof(record);
    error = nvs_get_blob(handle, access::kKey, record, &size);
    nvs_close(handle);
  }
  return error == ESP_OK ? access::Read::Found
         : error == ESP_ERR_NVS_NOT_FOUND ? access::Read::Missing : access::Read::Error;
}
} // namespace
void startWeb() {
#if defined(GATEWAY_STACK_ADAPTIVE)
  WiFi.persistent(false);  // Verified station settings are owned by the storage task.
#endif
  WiFi.mode(WIFI_AP);
  WiFi.setSleep(false);
  uint8_t entropy[12];
  esp_fill_random(entropy, sizeof(entropy));
  commandId = u32(entropy);
  hex64(u64(entropy + 4), webSession);
  // Owner-set access (dashboard > Provisioning > Gateway access). Until it is saved the Wi-Fi password
  // is random for each start and the dashboard needs no code (first setup). Holding the PRG button
  // (GPIO0) for 3 s while powering up clears it and returns to first setup.
  char password[access::kMaxLength + 1]{};
  access::Start start = access::Start::FirstSetup;
  {
    Preferences prefs;
    pinMode(0, INPUT_PULLUP);
    const uint32_t held = millis();
    while (digitalRead(0) == LOW && millis() - held < 3000) delay(10);
    const bool reset = digitalRead(0) == LOW && millis() - held >= 3000;
    if (reset && prefs.begin(access::kNamespace, false)) {
      prefs.clear();
      prefs.end();
      Serial.println("OUTPUT: PRG held at power-up: saved Wi-Fi password and access code cleared (first setup)");
    } else {
      uint8_t record[access::kRecordMax]{};
      size_t n = 0;
      access::Settings saved;
      const access::Read read = readAccess(record, n);
      start = access::startMode(read, record, n, saved);
      if (start == access::Start::Saved) {
        memcpy(password, saved.ap, sizeof(saved.ap));
        memcpy(accessCode, saved.code, sizeof(saved.code));
        accessStored = true;
      }
      wipe(record, sizeof(record));
      wipe(&saved, sizeof(saved));
    }
  }
  // Without saved values the Wi-Fi password is random for this start, so the
  // first own password never crosses an open Wi-Fi. The display and the serial
  // output show it. The wire-v1 image has no Access form and also uses a random
  // access code, and so does the Adaptive image when its record is unreadable.
#if defined(GATEWAY_STACK_ADAPTIVE)
  const bool randomAccess = start == access::Start::Unreadable;
#else
  const bool randomAccess = !accessStored;
#endif
  if (!accessStored) {
    uint8_t random[access::kSetupLength + 16];
    esp_fill_random(random, sizeof(random));
    access::setupPassword(random, password);
    if (randomAccess) {
      for (unsigned i = 0; i < 16; i++) snprintf(accessCode + 2 * i, 3, "%02x", random[access::kSetupLength + i]);
      accessStored = true;
    }
    wipe(random, sizeof(random));
  }
  char ssid[33];
  snprintf(ssid, sizeof(ssid), "Midea-Gateway-%04X", unsigned(ESP.getEfuseMac() & 0xffff));
  if (!WiFi.softAP(ssid, password, 1, false, 4)) {
    Serial.println("OUTPUT: AP startup failed");
    return;
  }
  startOledStatus(ssid, accessStored ? nullptr : password);
  if (start == access::Start::Unreadable)
    Serial.println("OUTPUT: the saved Wi-Fi password and access code cannot be read. The access point stays closed "
                   "with random values for this start. To return to first setup, press RESET, then hold PRG at once "
                   "for more than 3 s");
  if (randomAccess)
    Serial.printf("OUTPUT: AP SSID: %s\nOUTPUT: AP password (this boot): %s\nOUTPUT: Open "
                  "http://192.168.4.1\nOUTPUT: Commissioning access code (this boot): %s\n",
                  ssid, password, accessCode);
  else if (accessStored)
    Serial.printf("OUTPUT: AP SSID: %s\nOUTPUT: Wi-Fi password and access code: saved from the dashboard "
                  "(hold PRG for 3 s while powering up to clear them)\nOUTPUT: Open http://192.168.4.1\n", ssid);
  else
    Serial.printf("OUTPUT: AP SSID: %s (first setup)\nOUTPUT: AP password (this boot): %s\nOUTPUT: Open "
                  "http://192.168.4.1 and set a Wi-Fi password and access code under Provisioning, Gateway access\n",
                  ssid, password);
  wipe(password, sizeof(password));
  httpd_config_t c = HTTPD_DEFAULT_CONFIG();
  c.stack_size = 9216;
  c.task_priority = 1;
#if defined(GATEWAY_STACK_ADAPTIVE)
  // Keep dashboard serialization off the Adaptive radio core.
  c.core_id = 0;
  c.open_fn = openSocket;
  c.close_fn = closeSocket;
#else
  c.core_id = tskNO_AFFINITY;
#endif
  // A browser keeps several keep-alive connections (status, pairing, records,
  // downloads). With only two, LRU purging reset requests that were still in
  // flight ("Failed to fetch"). Seven fit lwIP's socket pool (three are httpd's
  // own); handlers stay single-threaded, so RAM use per request is unchanged.
  c.max_open_sockets = 7;
  c.max_uri_handlers = 8;
  c.lru_purge_enable = true;
  // Phones on a busy 2.4 GHz channel stall for seconds; 2 s aborted them.
  c.recv_wait_timeout = 8;
  c.send_wait_timeout = 8;
  if (httpd_start(&server, &c) != ESP_OK) {
    Serial.println("OUTPUT: HTTP startup failed");
    return;
  }
#if defined(GATEWAY_STACK_ADAPTIVE)
  httpd_uri_t routes[] = {{"/", HTTP_GET, index, nullptr},
                          {"/api/status", HTTP_GET, adaptiveStatus, nullptr},
                          {"/api/command", HTTP_POST, adaptiveCommand, nullptr},
                          {"/api/pairing", HTTP_GET, adaptivePairing, nullptr},
                          {"/api/website/candidates", HTTP_GET, websiteCandidates, nullptr},
                          {"/api/logs", HTTP_GET, logs, nullptr},
                          {"/api/records", HTTP_GET, adaptiveRecords, nullptr}};
#else
  httpd_uri_t routes[] = {{"/", HTTP_GET, index, nullptr},
                          {"/api/status", HTTP_GET, status, nullptr},
                          {"/api/command", HTTP_POST, command, nullptr},
                          {"/api/logs", HTTP_GET, logs, nullptr},
                          {"/api/archives", HTTP_GET, archiveList, nullptr},
                          {"/api/archive", HTTP_GET, archiveRecord, nullptr}};
#endif
  for (auto &route : routes)
    httpd_register_uri_handler(server, &route);
  webReady = true;
}
void serviceWeb() {
  // Long enough for a website credentials file on one line.
  static SerialLine<512> input;
#if defined(GATEWAY_STACK_ADAPTIVE)
  adaptive::website::expireUplinkSerial();
#endif
  while (Serial.available()) {
    const char byte = char(Serial.read());
#if defined(GATEWAY_STACK_ADAPTIVE)
    if (adaptive::website::uplinkSerialByte(byte)) continue;
#endif
    const auto result = input.push(byte);
    if (result == SerialLineResult::Rejected) {
      Serial.println("OUTPUT: command rejected: line too long or contains a NUL byte");
      continue;
    }
    if (result == SerialLineResult::Ready) {
      char *line = input.data();
      if (!strcmp(line, "help"))
        Serial.println("OUTPUT: Serial Monitor INPUT + Enter: status | help"
#if defined(GATEWAY_STACK_ADAPTIVE)
                       " | heap | website-credentials {json} | website-wifi {json} | website-sync | website-bind <node> <device_id>"
                       " | website-quarantine | website-attach <node> <device_id> | website-discard <node>"
                       " | wifi-enterprise | wifi-enterprise-status | wifi-enterprise-clear | wifi-enterprise-learn [ssid] | wifi-time <unix-seconds> | wifi-ntp <host|clear>"
                       " | website-ca | website-ca-clear"
#endif
                       ". Other settings use the authorized local dashboard.");
      else if (!strcmp(line, "status")) {
#if defined(GATEWAY_STACK_ADAPTIVE)
        adaptiveSerialStatus();
#else
        StatusSummary v;
        if (snapshotSummary(v))
          Serial.printf("OUTPUT: phase=%s initialized=%d driver=%d accepted=%lu auth=%lu "
                        "replay=%lu archive=%u UTC=unavailable\n",
                        v.phase, v.initialized, v.radioCode, (unsigned long)v.counters.accepted,
                        (unsigned long)v.counters.auth, (unsigned long)v.counters.replay,
                        unsigned(v.archiveCount));
#endif
      }
#if defined(GATEWAY_STACK_ADAPTIVE)
      else if (!strcmp(line, "heap")) adaptive::printHeapTrace();
      else if (!adaptive::website::uplinkSerialCommand(line, byte) && !strncmp(line, "website-", 8))
        adaptiveSerialWebsite(line);
#endif
      input.clear();
    }
  }
  if (!webReady)
    delay(10);
}
} // namespace gw
