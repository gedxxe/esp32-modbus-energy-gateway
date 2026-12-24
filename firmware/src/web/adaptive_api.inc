// SPDX-License-Identifier: GPL-3.0-only
// Adaptive-LoRa Gateway HTTP API. Included by server.cpp inside gw::{anon}.
// Handlers copy published snapshots and enqueue bounded commands only. Large
// responses are streamed one Client or record at a time in small chunks.

void setNumber(JsonObject o, const char *key, double value) {
  if (std::isfinite(value)) o[key] = value;
  else o[key] = nullptr;  // A missing measurement is never a numeric zero.
}
uint64_t ageMs(uint64_t nowUs, uint64_t atUs) { return nowUs >= atUs ? (nowUs - atUs) / 1000 : 0; }

esp_err_t sendDoc(httpd_req_t *req, JsonDocument &doc, bool comma) {
  if (doc.overflowed()) return ESP_FAIL;  // Memory was short: never send an incomplete object.
  ChunkWriter out = chunks(req);
  if (comma) out.text(",");
  serializeJson(doc, out);
  return out.flush() ? ESP_OK : ESP_FAIL;
}
esp_err_t sendRaw(httpd_req_t *req, const char *text) { return httpd_resp_send_chunk(req, text, strlen(text)); }
void streamHeaders(httpd_req_t *req) {
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  httpd_resp_set_hdr(req, "X-Content-Type-Options", "nosniff");
}

const char *kindName(uint8_t kind) {
  switch (kind) {
    case fort::lora_app::POWER_CHECKPOINT: return "power_checkpoint";
    case fort::lora_app::POWER_TELEMETRY: return "power_telemetry";
    case fort::lora_app::GAS_HOURLY: return "gas_hourly";
    case fort::lora_app::STATION_STATUS: return "station_status";
  }
  return "none";
}
void profileFields(JsonObject o, uint8_t profile) {
  o["profile"] = profile;
  if (profile == fort::lora_app::GAS_PROFILE) { o["profileKey"] = "gas-turbine"; o["profileName"] = "Gas flow meter"; }
  else if (fort::profiles::valid(profile)) {
    o["profileKey"] = fort::profiles::get(profile).key;
    o["profileName"] = fort::profiles::get(profile).name;
  }
}

void clientJson(JsonObject o, uint16_t position, const adaptive::ClientState &c, uint64_t nowUs,
                uint32_t generation) {
  o["position"] = position;
  o["id"] = c.id;
  o["contact"] = c.contact;
  if (c.contact) {
    o["contactAgeMs"] = ageMs(nowUs, c.contactUs);
    if (c.metrics) { setNumber(o, "rssi", c.rssi); setNumber(o, "snr", c.snr); }
  }
  if (c.dataSf) o["dataSf"] = c.dataSf;
  if (c.offers) o["dataAgeMs"] = ageMs(nowUs, c.dataUs);
  o["lastKind"] = kindName(c.lastKind);
  o["lastReason"] = adaptive::sinkReasonName(c.lastReason);
  adaptive::website::NodeView website;
  adaptive::website::nodeView(generation, c, website);
  JsonObject web = o["website"].to<JsonObject>();
  if (website.card.node) {
    web["displayName"] = website.card.name;
    web["location"] = website.card.location;
    web["deviceId"] = website.card.identity.device;
  }
  web["fingerprint"] = website.fingerprint;
  web["forwarding"] = website.forwarding;
  web["quotaNotAdmitted"] = website.quotaNotAdmitted;
  if (website.quarantinedRecords) {
    char hex[9];
    adaptive::website::fingerprintText(website.quarantineTag, hex);
    web["quarantinedRecords"] = website.quarantinedRecords;
    web["quarantineTag"] = hex;
  }
  if (website.lastForward) web["lastForward"] = website.lastForward;
  if (c.reportsFingerprint) {
    char hex[9];
    adaptive::website::fingerprintText(c.deviceFingerprint, hex);
    web["reportedFingerprint"] = hex;
  }
  JsonObject n = o["counts"].to<JsonObject>();
  n["offers"] = c.offers; n["acknowledged"] = c.acknowledged; n["refused"] = c.refused;
  n["durableStored"] = c.durableStored; n["duplicates"] = c.duplicates; n["conflicts"] = c.conflicts;
  n["invalid"] = c.invalid; n["telemetry"] = c.telemetry; n["stale"] = c.stale;
  if (c.hasStatus) {
    JsonObject h = o["status"].to<JsonObject>();
    const uint8_t f = c.statusFlags;
    h["meterOnline"] = (f & fort::lora_app::STATUS_METER_ONLINE) != 0;
    h["readingFresh"] = (f & fort::lora_app::STATUS_READING_FRESH) != 0;
    h["clockValid"] = (f & fort::lora_app::STATUS_CLOCK_VALID) != 0;
    h["httpsOnline"] = (f & fort::lora_app::STATUS_HTTPS_ONLINE) != 0;
    h["source"] = !c.statusProfile ? "none" : c.statusProfile == fort::lora_app::GAS_PROFILE ? "gas" : "power";
    h["count"] = c.statuses;
    h["ageMs"] = ageMs(nowUs, c.statusUs);
  }
  if (c.hasTelemetry) {
    JsonObject t = o["telemetry"].to<JsonObject>();
    profileFields(t, c.live.profile);
    t["boot"] = c.live.key; t["sequence"] = c.live.sequence; t["captured"] = c.live.captured;
    setNumber(t, "energyKwh", c.live.energy);
    if (c.live.currentPresent) setNumber(t, "currentA", c.live.current);
    else t["currentA"] = nullptr;
    t["ageMs"] = ageMs(nowUs, c.live.receivedUs);
  }
  if (c.hasCheckpoint) {
    JsonObject k = o["checkpoint"].to<JsonObject>();
    profileFields(k, c.checkpoint.profile);
    k["day"] = c.checkpoint.day; k["index"] = c.checkpoint.index;
    k["target"] = fort::captureTarget(c.checkpoint.day, c.checkpoint.index);
    k["started"] = c.checkpoint.started; k["captured"] = c.checkpoint.captured;
    setNumber(k, "energyKwh", c.checkpoint.energy);
    k["ageMs"] = ageMs(nowUs, c.checkpoint.receivedUs);
  }
  if (c.hasGas) {
    JsonObject g = o["gas"].to<JsonObject>();
    g["day"] = c.gas.day; g["hour"] = c.gas.hour; g["hourStart"] = fort::flow_meter::hourAt(c.gas.day, c.gas.hour);
    g["started"] = c.gas.started; g["captured"] = c.gas.captured;
    setNumber(g, "totalNm3", c.gas.total); setNumber(g, "temperatureC", c.gas.temperature);
    setNumber(g, "pressureKpa", c.gas.pressure); setNumber(g, "actualM3h", c.gas.actual);
    setNumber(g, "standardNm3h", c.gas.standard);
    g["ageMs"] = ageMs(nowUs, c.gas.receivedUs);
  }
}

esp_err_t adaptiveStatus(httpd_req_t *req) {
  if (!authorized(req)) return ESP_OK;
  static adaptive::GatewayStatus s;  // Large; the single httpd task owns it.
  if (!adaptive::status(s)) return text(req, 503, "Gateway starting");
  adaptive::CommandResult r;
  adaptive::lastResult(r);
  const uint64_t now = uint64_t(esp_timer_get_time());
  streamHeaders(req);
  adaptive::HeapSpan span(adaptive::HeapOp::Status);
  // One section at a time: the document never holds the whole status.
  ChunkWriter out = chunks(req);
  bool first = true;
  const auto emit = [&](JsonDocument &section) {
    if (section.overflowed()) return false;
    out.text(first ? "{" : ",");
    first = false;
    out.beginSection();
    serializeJson(section, out);
    out.endSection();
    section.clear();
    return out.ok();
  };
  JsonDocument d;
  d["stack"] = "adaptive";
  d["board"] = board::name;
  d["firmware"] = adaptive::website::kVersion;
  d["adaptiveLoRa"] = adaptive_lora::kFirmwareVersion;
  d["upstreamCommit"] = adaptive::upstreamCommit();
  d["clientCommit"] = adaptive::clientCommit();
  d["wire"] = adaptive_lora::multiclient::kWireVersion;
  d["schedule"] = adaptive_lora::multiclient::kScheduleVersion;
  d["scheduler"] = s.scheduler;
  d["state"] = adaptive::stateName(s.state);
  d["error"] = s.error;
  d["radioCode"] = s.radioCode;
  d["radioRestarts"] = s.radioRestarts;
  d["radioInitAttempts"] = s.radioInitAttempts;
  d["rebootRequired"] = s.rebootRequired;
  d["accessConfigured"] = accessStored;  // false: first setup, no access code
  d["uptimeMs"] = now / 1000;
  d["gaugeMaxDefault"] = fort::flow_meter::DEFAULT_GAUGE_MAX;
  if (!emit(d)) return ESP_FAIL;
  adaptive::website::View site;
  adaptive::website::view(site);
  JsonObject web = d["website"].to<JsonObject>();
  web["credentialsConfigured"] = site.credentialsConfigured;
  web["wifiConfigured"] = site.wifiConfigured;
  web["staConnected"] = site.staConnected;
  web["clockReady"] = site.clockReady;
  web["clockSource"] = site.clockSource;
  web["online"] = site.online;
  web["lastSync"] = site.lastSync;
  web["lastForward"] = site.lastForward;
  web["state"] = site.state;
  web["lastError"] = site.error;
  web["heapSkips"] = site.heapSkips;
  web["syncRescues"] = site.syncRescues;
  web["skippedBindings"] = site.skippedBindings;
  web["stackMin"] = site.stackMin;
  JsonObject tls = web["tls"].to<JsonObject>();
  if (site.tls.freeBefore != adaptive::website::kHeapUnmeasured) {
    tls["freeBeforeBytes"] = site.tls.freeBefore;
    tls["largestBeforeBytes"] = site.tls.largestBefore;
  }
  if (site.tls.exchangeMin != adaptive::website::kHeapUnmeasured) tls["exchangeMinBytes"] = site.tls.exchangeMin;
  tls["openAllocFailures"] = site.tls.openAlloc;
  tls["openConnectFailures"] = site.tls.openConnect;
  tls["openCertificateFailures"] = site.tls.openCertificate;
  tls["openTimeoutFailures"] = site.tls.openTimeout;
  tls["lastMbedTlsCode"] = site.tls.lastMbedTlsCode;
  web["parkedSequence"] = site.parkedSequence;
  web["skippedRecords"] = site.skippedRecords;
  web["lastRejectedEvent"] = site.lastRejectedEvent;
  web["lastRejectedCode"] = site.lastRejectedCode;
  web["quarantinedRecords"] = site.quarantinedRecords;
  web["lostRecords"] = site.lostRecords;
  if (site.pinnedSequence) {
    web["pinnedSequence"] = site.pinnedSequence;
    web["pinnedNode"] = site.pinnedNode;
    web["pinnedReason"] = site.pinnedReason;
  }
  JsonObject backlog = web["backlog"].to<JsonObject>();
  backlog["unsent"] = site.backlog.unsent;
  backlog["used"] = site.backlog.used;
  backlog["capacity"] = site.backlog.capacity;
  backlog["ready"] = site.backlog.ready();
  backlog["quarantined"] = site.backlog.quarantined;
  backlog["unbound"] = site.backlog.unbound;
  backlog["nodeHeld"] = site.backlog.nodeHeld;
  backlog["delayed"] = site.backlog.delayed;
  backlog["filling"] = site.backlog.filling();
  if (const uint32_t age = site.backlog.oldestAge(adaptive::website::trustedUtc())) {
    backlog["oldestNode"] = site.backlog.oldestNode;
    backlog["oldestAgeS"] = age;
  }
  web["candidatesUnavailable"] = site.candidatesUnavailable;
  web["candidatesTruncated"] = site.candidatesTruncated;
  web["settingsPending"] = site.settingsPending;
  web["settingsResult"] = site.settingsResult;
  if (!emit(d)) return ESP_FAIL;
  JsonObject c = d["config"].to<JsonObject>();
  c["configured"] = s.configured; c["profileBound"] = s.profileBound; c["network"] = s.network;
  c["gateway"] = s.gateway; c["population"] = s.population;
  char tag[9];
  snprintf(tag, sizeof(tag), "%08lx", (unsigned long)s.generationTag);
  c["generation"] = s.configured ? tag : "";
  c["frequencyKhz"] = s.frequencyKhz; c["txPowerDbm"] = s.txPowerDbm; c["payloadCeiling"] = s.payloadCeiling;
  c["region"] = s.region;
  c["bandwidthKhz"] = adaptive_lora::phy::bandwidthKhz; c["controlSf"] = adaptive_lora::multiclient::kControlSf;
  c["syncWord"] = adaptive_lora::phy::privateSyncWord; c["preamble"] = adaptive_lora::phy::preambleSymbols;
  c["dataSfMin"] = adaptive_lora::phy::dataSf; c["dataSfMax"] = adaptive_lora::phy::maxDataSf;
  c["codingRate"] = adaptive_lora::phy::codingRateDenominator;
  if (!emit(d)) return ESP_FAIL;
  JsonObject l = d["link"].to<JsonObject>();
  const auto &k = s.link;
  l["frame"] = k.frame; l["session"] = k.session; l["rxPackets"] = k.rxPackets; l["authenticated"] = k.authenticated;
  l["data"] = k.data; l["applicationAccepted"] = k.accepted; l["applicationRefused"] = k.refused;
  l["duplicates"] = k.duplicates; l["retries"] = k.retries; l["authDrops"] = k.authDrops; l["cryptoLate"] = k.cryptoLate;
  l["rxFiltered"] = k.rxFiltered; l["rxOlderFrame"] = k.rxOlderFrame; l["rxCrcErrors"] = k.rxCrcErrors;
  l["rxLengthErrors"] = k.rxLengthErrors;
  l["authenticatedRequests"] = k.authenticatedRequests; l["sessionFloorMissing"] = s.sessionFloorMissing;
  l["worstLoopGapUs"] = k.worstLoopGapUs; l["worstIrqPollUs"] = k.worstIrqPollUs;
  l["worstLedgerWriteUs"] = k.worstLedgerWriteUs;
  l["radioErrors"] = k.radioErrors; l["airtimeDeferrals"] = k.airtimeDeferrals; l["airtimeWaiting"] = k.airtimeWaiting;
  l["recordDuplicates"] = k.recordDuplicates; l["worstSinkUs"] = k.worstSinkUs; l["worstCryptoTxUs"] = k.worstCryptoTxUs;
  l["worstCryptoRxUs"] = k.worstCryptoRxUs; l["retunes"] = k.retunes; l["unreachable"] = k.unreachable;
  l["firstUnreachable"] = k.firstUnreachable; l["lastDataSf"] = k.lastDataSf; l["logDropped"] = k.logDropped;
  if (k.bitmapSeen) { l["bitmapFrame"] = k.bitmapFrame; l["bitmapAccepted"] = k.bitmapAccepted; l["bitmapRound"] = k.bitmapRound; }
  if (!emit(d)) return ESP_FAIL;
  JsonObject a = d["sink"].to<JsonObject>();
  const auto &q = s.sink;
  a["offers"] = q.offers; a["acknowledged"] = q.acknowledged; a["refused"] = q.refused; a["queued"] = q.queued;
  a["durableStored"] = q.durableStored; a["durableDuplicates"] = q.durableDuplicates; a["conflicts"] = q.conflicts;
  a["invalid"] = q.invalid; a["queueFull"] = q.queueFull; a["indexBusy"] = q.indexBusy; a["storeFailed"] = q.storeFailed;
  a["storageOffline"] = q.storageOffline;
  a["telemetry"] = q.telemetry; a["unregistered"] = q.unregistered; a["pendingExpired"] = q.pendingExpired; a["pendingWrites"] = s.pendingWrites;
  JsonObject o = d["storage"].to<JsonObject>();
  const auto &st = s.storage;
  o["mounted"] = st.mounted; o["online"] = st.online; o["error"] = st.error; o["capacity"] = st.capacity;
  o["stored"] = st.stored; o["unconsumed"] = st.unconsumed; o["lastSequence"] = st.lastSequence;
  o["consumed"] = st.consumed; o["corrupt"] = st.corrupt; o["ioErrors"] = st.ioErrors; o["writes"] = st.writes;
  o["writeFailures"] = st.writeFailures; o["worstWriteUs"] = st.worstWriteUs; o["fsUsed"] = st.fsUsed;
  o["fsTotal"] = st.fsTotal; o["stackMin"] = st.stackMin;
  o["pairingStackMin"] = st.pairingStackMin; o["pairingHeapBefore"] = st.pairingHeapBefore;
  o["pairingHeapMin"] = st.pairingHeapMin; o["pairingKeygenMs"] = st.pairingKeygenMs;
  if (!emit(d)) return ESP_FAIL;
  JsonObject m = d["resources"].to<JsonObject>();
  m["freeInternal"] = s.freeInternal; m["largestInternal"] = s.largestInternal; m["minimumInternal"] = s.minimumInternal;
  m["radioStackMin"] = s.radioStackMin; m["httpStackMin"] = uxTaskGetStackHighWaterMark(nullptr);
  m["psram"] = s.psram; m["resetReason"] = s.resetReason; m["bootCount"] = s.bootCount;
  JsonObject air = d["airtime"].to<JsonObject>();
  air["limited"] = s.airtime.limited;
  air["ledgerReason"] = s.airtime.ledgerReason;
  air["ledgerState"] = !s.airtime.limited ? "unlimited" :
      !strcmp(s.airtime.ledgerReason, "restored") ? "restored" : "fallback";
  air["persistedLeaseMs"] = s.airtime.persistedLeaseUs / 1000;
  air["ledgerWrites"] = s.airtime.ledgerWrites;
  air["checkpoints"] = s.airtime.checkpoints;
  air["waived"] = s.airtime.waived;
  if (s.airtime.limited) {
    air["windowS"] = s.airtime.windowUs / 1000000ULL;
    air["limitMs"] = s.airtime.limitUs / 1000ULL;
    air["usedMs"] = s.airtime.usedUs / 1000ULL;
    air["availableMs"] = s.airtime.availableUs / 1000ULL;
    // Time until the next frame fits the duty budget (first-boot charge or restored history).
    air["bootChargeClearsInMs"] = s.airtime.bootChargeClearsUs == UINT64_MAX ? UINT32_MAX :
        s.airtime.bootChargeClearsUs > now ? (s.airtime.bootChargeClearsUs - now) / 1000ULL : 0;
  }
  air["txMs"] = s.airtime.txUs / 1000ULL; air["transmissions"] = s.airtime.transmissions;
  air["refused"] = s.airtime.refused; air["framesDeferred"] = s.airtime.framesDeferred;
  JsonObject res = d["result"].to<JsonObject>();
  res["id"] = r.id; res["done"] = r.done; res["ok"] = r.ok; res["message"] = r.message;
  if (!emit(d)) return ESP_FAIL;
  out.text(",\"clients\":[");
  if (!out.flush()) return ESP_FAIL;
  adaptive::ClientState client;
  for (uint16_t i = 0; i < s.population && i < adaptive::kRegistryLimit; ++i) {
    if (!adaptive::client(i, client)) break;
    JsonDocument one;
    clientJson(one.to<JsonObject>(), i, client, now, s.generationTag);
    if (sendDoc(req, one, i != 0) != ESP_OK) return ESP_FAIL;
  }
  if (sendRaw(req, "]}") != ESP_OK) return ESP_FAIL;
  return httpd_resp_send_chunk(req, nullptr, 0);
}

esp_err_t adaptiveRecords(httpd_req_t *req) {
  if (!authorized(req)) return ESP_OK;
  char query[48]{}, value[16]{};
  uint32_t after = 0;
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
      httpd_query_key_value(query, "after", value, sizeof(value)) == ESP_OK)
    after = strtoul(value, nullptr, 10);
  const adaptive::RecordPage *found = adaptive::records(after);
  if (!found) return text(req, 503, "Gateway storage is busy; wait a few seconds and try again");
  const adaptive::RecordPage &page = *found;
  streamHeaders(req);
  adaptive::HeapSpan span(adaptive::HeapOp::Records);
  char head[160];
  snprintf(head, sizeof(head), "{\"online\":%s,\"lastSequence\":%lu,\"consumed\":%lu,\"oldest\":%lu,\"records\":[",
           page.ok ? "true" : "false", (unsigned long)page.lastSequence, (unsigned long)page.consumed,
           (unsigned long)page.oldest);
  if (sendRaw(req, head) != ESP_OK) return ESP_FAIL;
  for (size_t i = 0; i < page.count; ++i) {
    const auto &r = page.records[i];
    JsonDocument one;
    JsonObject o = one.to<JsonObject>();
    if (!r.length) {
      o["sequence"] = r.sequence; o["unread"] = true;
      if (sendDoc(req, one, i != 0) != ESP_OK) return ESP_FAIL;
      continue;
    }
    o["sequence"] = r.sequence; o["client"] = r.client; o["session"] = r.session; o["uptimeS"] = r.uptimeS;
    char identity[9];
    adaptive::website::fingerprintText(page.identityTags[i], identity);
    o["identityTag"] = identity;
    o["quarantined"] = page.quarantineReasons[i] != nullptr;
    if (page.quarantineReasons[i]) o["quarantineReason"] = page.quarantineReasons[i];
    char hex[2 * adaptive::kRecordBytes + 1];
    for (size_t b = 0; b < r.length; ++b) snprintf(hex + 2 * b, 3, "%02x", r.bytes[b]);
    hex[2 * r.length] = 0;
    o["bytes"] = hex;
    fort::lora_app::Record app;
    if (fort::lora_app::decode(r.bytes, r.length, app)) {
      o["kind"] = kindName(app.kind);
      o["day"] = app.key; o["index"] = app.index; o["started"] = app.started; o["captured"] = app.captured;
      if (app.kind == fort::lora_app::GAS_HOURLY) {
        o["hourStart"] = fort::flow_meter::hourAt(app.key, app.index);
        setNumber(o, "totalNm3", app.gas.total); setNumber(o, "temperatureC", app.gas.temperature);
        setNumber(o, "pressureKpa", app.gas.pressure); setNumber(o, "actualM3h", app.gas.actual);
        setNumber(o, "standardNm3h", app.gas.standard);
      } else {
        profileFields(o, app.profile);
        o["target"] = fort::captureTarget(app.key, app.index);
        setNumber(o, "energyKwh", app.energy);
      }
    } else o["kind"] = "undecodable";
    if (sendDoc(req, one, i != 0) != ESP_OK) return ESP_FAIL;
  }
  if (sendRaw(req, "]}") != ESP_OK) return ESP_FAIL;
  return httpd_resp_send_chunk(req, nullptr, 0);
}

void restartLater(void *) { esp_restart(); }

esp_err_t websiteCandidates(httpd_req_t *req) {
  if (!authorized(req)) return ESP_OK;
  streamHeaders(req);
  if (sendRaw(req, "{\"candidates\":[") != ESP_OK) return ESP_FAIL;
  for (unsigned i = 0;; ++i) {
    adaptive::website::Card c;
    if (!adaptive::website::candidate(i, c)) break;
    JsonDocument d;
    d["device_id"] = c.identity.device; d["plant"] = c.plant;
    d["meter_id"] = c.identity.meter; d["meter_profile"] = c.identity.profile;
    d["display_name"] = c.name; d["location"] = c.location;
    if (sendDoc(req, d, i != 0) != ESP_OK) return ESP_FAIL;
  }
  if (sendRaw(req, "]}") != ESP_OK) return ESP_FAIL;
  return httpd_resp_send_chunk(req, nullptr, 0);
}

esp_err_t adaptivePairing(httpd_req_t *req) {
  using namespace adaptive_lora;
  if (!authorized(req)) return ESP_OK;
  std::unique_ptr<adaptive::PairingReply> reply(
      adaptive::pairingRequest(adaptive::PairingAction::INVENTORY, 0, nullptr));
  if (!reply) return text(req, 503, "Gateway storage is busy; wait a few seconds and try again");
  if (reply->error) return text(req, 503, reply->error);
  streamHeaders(req);
  if (sendRaw(req, "{\"profiles\":[") != ESP_OK) return ESP_FAIL;
  bool comma = false;
  for (const auto &p : regulatory::kProfiles) {
    JsonDocument d;
    d["id"] = uint8_t(p.id); d["name"] = p.name; d["filter"] = p.gatewayBandFilter;
    d["dutyPpm"] = p.gatewayDutyPpm; d["windowS"] = p.dutyWindowS;
    d["allowance"] = adaptive_lora::board::txPowerAllowanceDdb;
    d["eirp"] = std::min(p.gatewayEirpDdbm, p.clientEirpDdbm);
    d["conducted"] = std::min(p.gatewayConductedDdbm, p.clientConductedDdbm);
    d["minPower"] = adaptive_lora::board::minTxPowerDbm;
    d["maxPower"] = adaptive_lora::board::maxTxPowerDbm;
    const uint32_t lo = std::max(p.bandLowKhz + adaptive_lora::board::halfChannelKhz,
                                 adaptive_lora::board::minFrequencyKhz);
    const uint32_t hi = std::min(p.bandHighKhz - adaptive_lora::board::halfChannelKhz,
                                 adaptive_lora::board::maxFrequencyKhz);
    d["low"] = lo; d["high"] = hi;
    DeviceConfig c;
    c.role = DeviceRole::GATEWAY; c.nodeId = c.gatewayId;
    c.site = {p.id, p.revision, regulatory::kMinAntennaGainDdbi, regulatory::kMaxFeederLossDdb, true};
    c.rf.frequencyKhz = lo;
    c.rf.txPowerDbm = adaptive_lora::board::minTxPowerDbm;
    if (const char *error = validateConfig(c)) d["unavailable"] = error;
    uint16_t max = 0;
    const char *reason = nullptr;
    for (uint16_t n = 1; n <= multiclient::kPopulationLimit; ++n) {
      if ((reason = adaptive::capacityError(p, n))) break;
      max = n;
    }
    d["capacity"] = max;
    d["capacityReason"] = reason ? reason : "registry_limit";
    if (sendDoc(req, d, comma) != ESP_OK) return ESP_FAIL;
    comma = true;
  }
  if (sendRaw(req, "],\"positions\":[") != ESP_OK) return ESP_FAIL;
  if (reply->inventory) {
    const auto &t = *reply->inventory;
    for (uint16_t i = 0; i < t.capacity(); ++i) {
      JsonDocument d;
      d["position"] = i; d["id"] = adaptive::kWizardGateway + 1 + i; d["assigned"] = t.assigned(i);
      if (t.assigned(i)) {
        d["label"] = t.label(i);
        d["downloadedUtc"] = t.downloadedUtc(i);
        d["downloadedUptime"] = t.downloadedUptime(i);
        d["downloadedBoot"] = t.downloadedBoot(i);
      }
      if (sendDoc(req, d, i != 0) != ESP_OK) return ESP_FAIL;
    }
  }
  char tail[66];
  snprintf(tail, sizeof(tail), "],\"generation\":%lu,\"replacement\":%s}",
           reply->inventory ? (unsigned long)reply->inventory->generationTag() : 0ul,
           reply->replacement ? "true" : "false");
  if (sendRaw(req, tail) != ESP_OK) return ESP_FAIL;
  return httpd_resp_send_chunk(req, nullptr, 0);
}

esp_err_t pairingCommand(httpd_req_t *req, adaptive::PairingAction action, JsonDocument &d) {
  const char *label = d["label"] | "";
  if (strlen(label) >= adaptive::PairingAssignments::kLabel || strpbrk(label, "\r\n\t"))
    return text(req, 400, "Client label must fit in 24 bytes on one line");
  if (!d["generation"].is<uint32_t>() || !d["position"].is<uint16_t>())
    return text(req, 400, "Client position required");
  const char *device = d["device_id"] | "";
  if ((device[0] || action == adaptive::PairingAction::BIND) &&
      (!fort::iot::identifier(device) ||
       d["position"].as<uint16_t>() > adaptive::website::kLastNode - 2))
    return text(req, 400, "Select an available website card and a node ID from 2 to 128");
  std::unique_ptr<adaptive::PairingReply> reply(
      adaptive::pairingRequest(action, d["position"].as<uint16_t>(), label, d["generation"].as<uint32_t>(), device));
  if (!reply) return text(req, 503, "Gateway storage is busy; wait a few seconds and try again");
  if (reply->error) return text(req, 400, reply->error);
  if (action == adaptive::PairingAction::DOWNLOAD) {
    char filename[64];
    snprintf(filename, sizeof(filename), "attachment; filename=\"client-%u.csv\"",
             unsigned(adaptive::kWizardGateway + 1 + reply->position));
    httpd_resp_set_type(req, "text/csv");
    httpd_resp_set_hdr(req, "Content-Disposition", filename);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "X-Content-Type-Options", "nosniff");
    return httpd_resp_send(req, reply->csv, reply->csvSize);
  }
  JsonDocument result;
  result["position"] = reply->position;
  return json(req, result);
}

template <size_t N>
bool readSetting(JsonVariant value, char (&out)[N]) {
  const auto s = value.as<JsonString>();
  if (s.isNull()) return false;
  const bool ok = s.size() < N && strlen(s.c_str()) == s.size();
  if (ok) memcpy(out, s.c_str(), s.size() + 1);
  return ok;
}

// Shared by the dashboard and the USB serial console. `kind` is
// website_credentials, website_wifi or website_sync. Returns nullptr when
// queued, else a short reason. Secrets are wiped from the document.
const char *applyWebsiteSettings(const char *kind, JsonDocument &d) {
  if (!strcmp(kind, "website_credentials")) {
    adaptive::website::Credentials s;
    adaptive::SecretGuard guard{&s, sizeof(s)};
    const bool bearer = readSetting(d["bearer"], s.bearer);
    if (!bearer || d.size() != 5 || !d["schema"].is<unsigned>() || d["schema"].as<unsigned>() != 1 ||
        !readSetting(d["endpoint"], s.endpoint) || !readSetting(d["gateway_id"], s.gateway) ||
        !adaptive::website::valid(s)) return "Invalid gateway credentials file";
    return adaptive::website::save(s) ? nullptr : "Website settings queue busy";
  }
  if (!strcmp(kind, "website_wifi")) {
    adaptive::website::WifiSettings s;
    adaptive::SecretGuard guard{&s, sizeof(s)};
    const bool password = readSetting(d["password"], s.password);
    if (!password || !readSetting(d["ssid"], s.ssid) || !adaptive::website::valid(s))
      return "Invalid station Wi-Fi settings";
    return adaptive::website::save(s) ? nullptr : "Website settings queue busy";
  }
  adaptive::website::refresh();
  return nullptr;
}

esp_err_t adaptiveCommand(httpd_req_t *req) {
  if (!authorized(req)) return ESP_OK;
  constexpr size_t limit = adaptive::kMaxProvisioningCsv + 512;
  if (req->content_len == 0 || req->content_len > limit) return text(req, 413, "Command body limit is 8704 bytes");
  char type[48]{};
  if (httpd_req_get_hdr_value_str(req, "Content-Type", type, sizeof(type)) != ESP_OK ||
      strncmp(type, "application/json", 16))
    return text(req, 400, "JSON required");
  // A provisioning file exists three times for a moment: body, parsed document
  // and the copy for the storage task. Other commands stay below this size.
  constexpr size_t kSmallCommand = 1024;
  adaptive::HeapTurn turn(adaptive::heapAdmission(), adaptive::HeapUser::Provisioning);
  if (req->content_len > kSmallCommand && !adaptive::waitForTurn(turn, adaptive::kTurnWaitMs))
    return text(req, 503, "Gateway is busy; wait a few seconds and try again");
  char *body = static_cast<char *>(malloc(req->content_len + 1));
  if (!body) return text(req, 503, "Insufficient memory");
  size_t pos = 0;
  const uint64_t started = mono();
  while (pos < req->content_len) {
    int n = httpd_req_recv(req, body + pos, req->content_len - pos);
    if (n <= 0 || mono() - started > 4000) { wipe(body, req->content_len); free(body); return text(req, 400, "Incomplete command"); }
    pos += size_t(n);
  }
  ProvisionAllocator allocator;
  JsonDocument d(&allocator);
  const DeserializationError e = deserializeJson(d, body, pos, DeserializationOption::NestingLimit(2));
  // The body may hold a private Gateway key: wipe it on every exit path.
  struct Wipe {
    char *p; size_t n;
    ~Wipe() { wipe(p, n); free(p); }
  } guard{body, req->content_len + 1};
  if (e) return text(req, 400, "Invalid JSON");
  const char *kind = d["type"] | "";
  const char *error = nullptr;
  uint32_t id = 0;
  if (strcmp(kind, "provision")) turn.leave();
  if (!strcmp(kind, "provision")) {
    if (!adaptive::waitForTurn(turn, adaptive::kTurnWaitMs))
      return text(req, 503, "Gateway is busy; wait a few seconds and try again");
    const char *csv = d["csv"] | "";
    id = adaptive::provision(csv, strlen(csv), error);
    if (id) turn.handOver();
  } else if (!strcmp(kind, "create_network")) {
    if (!d["profile"].is<uint8_t>() || !d["frequency"].is<uint32_t>() || !d["power"].is<int8_t>() ||
        !d["antenna"].is<int16_t>() || !d["feeder"].is<uint16_t>() || !d["filter"].is<bool>() ||
        !d["capacity"].is<uint16_t>() || (!d["network"].isNull() && !d["network"].is<uint16_t>()) ||
        (!d["network"].isNull() && d["network"].as<uint16_t>() == 0))
      return text(req, 400, "Invalid network settings");
    adaptive::PairingSettings s;
    s.profile = static_cast<adaptive_lora::regulatory::ProfileId>(d["profile"].as<uint8_t>());
    s.frequency = d["frequency"]; s.power = d["power"]; s.antenna = d["antenna"];
    s.feeder = d["feeder"]; s.filter = d["filter"]; s.capacity = d["capacity"];
    s.network = d["network"] | uint16_t(0);
    const bool confirmed = !strcmp(d["confirmation"] | "", "CONFIRM");
    id = adaptive::createNetwork(s, confirmed, error);
    if (!id) return text(req, error && strstr(error, "busy") ? 503 : 400, error ? error : "Command rejected");
  } else if (!strcmp(kind, "add_client")) {
    return pairingCommand(req, adaptive::PairingAction::ADD, d);
  } else if (!strcmp(kind, "unassign_client")) {
    return pairingCommand(req, adaptive::PairingAction::UNASSIGN, d);
  } else if (!strcmp(kind, "bind_client")) {
    return pairingCommand(req, adaptive::PairingAction::BIND, d);
  } else if (!strcmp(kind, "download_client")) {
    return pairingCommand(req, adaptive::PairingAction::DOWNLOAD, d);
  } else if (!strcmp(kind, "website_credentials") || !strcmp(kind, "website_wifi") ||
             !strcmp(kind, "website_sync")) {
    if (const char *error = applyWebsiteSettings(kind, d))
      return text(req, strstr(error, "busy") ? 503 : 400, error);
    JsonDocument r;
    r["queued"] = true;
    return json(req, r, 202);
  } else if (!strcmp(kind, "access")) {
    id = adaptive::saveAccess(d["password"] | "", d["code"] | "", error);
  } else if (!strcmp(kind, "waive_airtime")) {
    if (strcmp(d["attestation"] | "", "SILENT_ONE_WINDOW")) return text(req, 400, "Attestation required");
    id = adaptive::waiveAirtime(error);
  } else if (!strcmp(kind, "consume")) {
    if (adaptive::website::ownsOutbox()) return text(req, 400, "The website manages durable record release");
    id = adaptive::consume(d["upTo"] | 0u, error);
  } else if (!strcmp(kind, "reboot")) {
    logEvent("Operator reboot requested from the dashboard");
    static esp_timer_handle_t timer = nullptr;
    esp_timer_create_args_t args{};
    args.callback = restartLater;
    args.name = "reboot";
    if (!timer && esp_timer_create(&args, &timer) != ESP_OK) return text(req, 503, "Reboot timer unavailable");
    esp_timer_start_once(timer, 800000);
    JsonDocument r;
    r["id"] = 0; r["message"] = "Rebooting in 0.8 s";
    return json(req, r, 202);
  } else {
    return text(req, 400, "Unknown command type");
  }
  if (!id) return text(req, 503, error ? error : "Command rejected");
  JsonDocument r;
  r["id"] = id;
  return json(req, r, 202);
}

// USB serial provisioning (physical access): one line per command,
//   website-credentials {"schema":1,"endpoint":...,"gateway_id":...,"bearer":...}
//   website-wifi {"ssid":"...","password":"..."}
//   website-sync
// The line buffer is wiped by the caller; secrets are never echoed.
void adaptiveSerialWebsite(char *line) {
  // website-bind <node 2..128> <device_id>: bind an assigned Client to a
  // website card, the same request as the dashboard's Bind button.
  if (!strncmp(line, "website-bind ", 13)) {
    unsigned node = 0;
    char device[65]{};
    char trailing;
    if (sscanf(line + 13, "%u %64s %c", &node, device, &trailing) != 2 || !adaptive::website::nodeId(node) ||
        !fort::iot::identifier(device)) {
      Serial.println("OUTPUT: website-bind <node 2..128> <device_id>");
      return;
    }
    std::unique_ptr<adaptive::PairingReply> inventory(
        adaptive::pairingRequest(adaptive::PairingAction::INVENTORY, 0, nullptr));
    if (!inventory || inventory->error || !inventory->inventory) {
      Serial.println("OUTPUT: website-bind failed: pairing inventory unavailable");
      return;
    }
    std::unique_ptr<adaptive::PairingReply> reply(adaptive::pairingRequest(
        adaptive::PairingAction::BIND, uint16_t(node - adaptive::kWizardGateway - 1), "",
        inventory->inventory->generationTag(), device));
    Serial.printf("OUTPUT: website-bind node %u -> %s: %s\n", node, device,
                  !reply ? "storage busy, retry" : reply->error ? reply->error : "queued; the next sync confirms it");
    return;
  }
  using adaptive::website::QuarantineAction;
  if (!strcmp(line, "website-quarantine")) {
    Serial.println(adaptive::website::requestQuarantine(QuarantineAction::List) ?
        "OUTPUT: website-quarantine queued" : "OUTPUT: website-quarantine busy, retry");
    return;
  }
  const bool attach = !strncmp(line, "website-attach ", 15);
  if (attach || !strncmp(line, "website-discard ", 16)) {
    unsigned node = 0;
    char device[65]{}, trailing;
    const int count = attach ? sscanf(line + 15, "%u %64s %c", &node, device, &trailing) :
                              sscanf(line + 16, "%u %c", &node, &trailing);
    if (count != (attach ? 2 : 1) || !adaptive::website::nodeId(node) ||
        (attach && !fort::iot::identifier(device))) {
      Serial.println("OUTPUT: website-attach <node> <device_id> | website-discard <node>");
      return;
    }
    const bool queued = adaptive::website::requestQuarantine(
        attach ? QuarantineAction::Attach : QuarantineAction::Discard, node, attach ? device : nullptr);
    Serial.println(queued ? "OUTPUT: quarantine action queued" : "OUTPUT: quarantine action busy, retry");
    return;
  }
  const char *kinds[][2] = {{"website-credentials", "website_credentials"},
                            {"website-wifi", "website_wifi"}, {"website-sync", "website_sync"}};
  for (const auto &k : kinds) {
    const size_t n = strlen(k[0]);
    if (strncmp(line, k[0], n) || (line[n] && line[n] != ' ')) continue;
    ProvisionAllocator allocator;
    JsonDocument d(&allocator);
    const char *json = line[n] ? line + n + 1 : "{}";
    if (deserializeJson(d, json, DeserializationOption::NestingLimit(2))) {
      Serial.printf("OUTPUT: %s rejected: invalid JSON\n", k[0]);
      return;
    }
    if (!strcmp(k[1], "website_credentials")) d["type"] = k[1];  // the file has four fields plus type
    const char *error = applyWebsiteSettings(k[1], d);
    Serial.printf("OUTPUT: %s %s\n", k[0], error ? error : "queued; see `status` and the Website tab");
    return;
  }
  Serial.println("OUTPUT: unknown command. Commands: status | help | website-credentials {json} | "
                 "website-wifi {json} | website-sync | website-bind <node> <device_id> | website-quarantine | "
                 "website-attach <node> <device_id> | website-discard <node>");
}

void adaptiveSerialStatus() {
  static adaptive::GatewayStatus s;
  if (!adaptive::status(s)) { Serial.println("OUTPUT: runtime starting"); return; }
  Serial.printf("OUTPUT: stack=adaptive scheduler=%s state=%s error=%s population=%u frame=%lu session=%lu "
                "rx=%lu crc=%lu length=%lu pre_auth_drop=%lu older_frame=%lu auth_drop=%lu auth_request=%lu "
                "data=%lu app_ack=%lu app_refused=%lu stored=%lu storage_online=%d\n",
                s.scheduler, adaptive::stateName(s.state), s.error, unsigned(s.population),
                (unsigned long)s.link.frame, (unsigned long)s.link.session, (unsigned long)s.link.rxPackets,
                (unsigned long)s.link.rxCrcErrors, (unsigned long)s.link.rxLengthErrors,
                (unsigned long)s.link.rxFiltered, (unsigned long)s.link.rxOlderFrame,
                (unsigned long)s.link.authDrops, (unsigned long)s.link.authenticatedRequests,
                (unsigned long)s.link.data, (unsigned long)s.sink.acknowledged, (unsigned long)s.sink.refused,
                (unsigned long)s.storage.stored, int(s.storage.online));
  Serial.printf("OUTPUT: session_floor_missing_at_boot=%d poll_gap_max_us=%lu irq_to_poll_max_us=%lu "
                "ledger_write_max_us=%lu outbox_write_max_us=%lu free=%lu min=%lu\n",
                int(s.sessionFloorMissing), (unsigned long)s.link.worstLoopGapUs, (unsigned long)s.link.worstIrqPollUs,
                (unsigned long)s.link.worstLedgerWriteUs, (unsigned long)s.storage.worstWriteUs,
                (unsigned long)s.freeInternal, (unsigned long)s.minimumInternal);
  adaptive::website::View site;
  adaptive::website::view(site);
  char websiteError[sizeof(site.error)];
  adaptive::website::serialErrorText(websiteError, site.error);
  const auto httpTask = xTaskGetHandle("httpd");
  Serial.printf("OUTPUT: uptime_s=%lu boots=%lu largest=%lu station=%d psk_configured=%d clock=%d website=%s "
                "site_sync=%lu site_forward=%lu radio_rx=%lu radio_frames=%lu "
                "radio_stack_min=%u storage_stack_min=%u website_stack_min=%u http_stack_min=%u loop_stack_min=%u "
                "website_error=\"%s\"\n",
                static_cast<unsigned long>(millis() / 1000), static_cast<unsigned long>(s.bootCount),
                static_cast<unsigned long>(s.largestInternal), int(site.staConnected), int(site.wifiConfigured),
                int(site.clockReady), site.state,
                static_cast<unsigned long>(site.lastSync), static_cast<unsigned long>(site.lastForward),
                static_cast<unsigned long>(s.link.rxPackets), static_cast<unsigned long>(s.link.frame),
                unsigned(s.radioStackMin), unsigned(s.storage.stackMin), unsigned(site.stackMin),
                httpTask ? unsigned(uxTaskGetStackHighWaterMark(httpTask)) : 0, unsigned(uxTaskGetStackHighWaterMark(nullptr)),
                websiteError);
  const auto measured = [](uint32_t bytes) {
    return bytes == adaptive::website::kHeapUnmeasured ? -1L : long(bytes);
  };
  const auto &backlog = site.backlog;
  Serial.printf("OUTPUT: outbox_unsent=%lu outbox_used=%lu/%lu ready=%lu quarantined=%lu unbound=%lu node_held=%lu "
                "delayed=%lu oldest_node=%u oldest_age_s=%lu filling=%d\n",
                (unsigned long)backlog.unsent, (unsigned long)backlog.used, (unsigned long)backlog.capacity,
                (unsigned long)backlog.ready(), (unsigned long)backlog.quarantined, (unsigned long)backlog.unbound,
                (unsigned long)backlog.nodeHeld, (unsigned long)backlog.delayed, unsigned(backlog.oldestNode),
                (unsigned long)backlog.oldestAge(adaptive::website::trustedUtc()), int(backlog.filling()));
  Serial.printf("OUTPUT: clock_source=%s clock_refusals=%lu\n", site.clockSource, (unsigned long)site.clockRefusals);
  Serial.printf("OUTPUT: firmware=\"%s\" website_tls_free_before_bytes=%ld website_tls_largest_before_bytes=%ld "
                "website_tls_exchange_min_bytes=%ld website_tls_open_alloc=%lu website_tls_open_connect_dns=%lu "
                "website_tls_open_certificate=%lu website_tls_open_timeout=%lu website_tls_last_mbedtls=%ld\n",
                adaptive::website::kVersion, measured(site.tls.freeBefore), measured(site.tls.largestBefore),
                measured(site.tls.exchangeMin), (unsigned long)site.tls.openAlloc, (unsigned long)site.tls.openConnect,
                (unsigned long)site.tls.openCertificate, (unsigned long)site.tls.openTimeout, long(site.tls.lastMbedTlsCode));
}
