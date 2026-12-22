// SPDX-License-Identifier: GPL-3.0-only
#if defined(GATEWAY_STACK_ADAPTIVE)
#include "adaptive/uplink.h"
#include "adaptive/eap_capture.h"
#include <Arduino.h>
#include <WiFi.h>
#include <mbedtls/base64.h>
#include <esp_eap_client.h>
#include <esp_event.h>
#include <esp_heap_caps.h>
#include <esp_netif.h>
#include <esp_random.h>
#include <esp_wifi.h>
#include <esp_wifi_default.h>
#include <sdkconfig.h>
#include <algorithm>

#if !defined(CONFIG_MBEDTLS_HAVE_TIME_DATE) || !defined(CONFIG_ESP_WIFI_MBEDTLS_TLS_CLIENT)
#error "The enterprise uplink requires certificate validity checks in the ESP-IDF supplicant"
#endif

namespace gw::adaptive::website {
namespace {
constexpr uint32_t kHeapCaps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
constexpr uint64_t kConnectSeconds = 40, kLearnSeconds = 25;

void printHex(const uint8_t *bytes, size_t length) {
  for (size_t i = 0; i < length; ++i) Serial.printf("%02X", bytes[i]);
}

// Prints a DER certificate as PEM in 64-character lines, one small buffer.
void printPem(const uint8_t *der, size_t length) {
  Serial.println("-----BEGIN CERTIFICATE-----");
  char line[65];
  for (size_t at = 0; at < length; at += 48) {
    size_t written = 0;
    mbedtls_base64_encode(reinterpret_cast<unsigned char *>(line), sizeof(line), &written, der + at,
                          std::min<size_t>(48, length - at));
    line[written] = '\0';
    Serial.println(line);
  }
  Serial.println("-----END CERTIFICATE-----");
}

void logHeap(const char *stage, long minimum) {
  Serial.printf("[EAP] heap %s free=%u min=%ld largest=%u\n", stage,
                unsigned(heap_caps_get_free_size(kHeapCaps)), minimum,
                unsigned(heap_caps_get_largest_free_block(kHeapCaps)));
}

const char *reasonName(unsigned reason) {
  switch (reason) {
    case WIFI_REASON_NO_AP_FOUND: return "NO_AP_FOUND";
    case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY: return "NO_AP_FOUND_COMPATIBLE_SECURITY";
    case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD: return "NO_AP_FOUND_AUTH_THRESHOLD";
    case WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD: return "NO_AP_FOUND_RSSI_THRESHOLD";
    case WIFI_REASON_AUTH_FAIL: return "AUTH_FAIL";
    case WIFI_REASON_802_1X_AUTH_FAILED: return "802_1X_AUTH_FAILED";
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT: return "HANDSHAKE_TIMEOUT";
    case WIFI_REASON_ASSOC_FAIL: return "ASSOC_FAIL";
    default: return "DISCONNECTED";
  }
}

esp_err_t stationConfig(const char *ssid, const char *psk, wifi_auth_mode_t mode) {
  wifi_config_t config{};
  memcpy(config.sta.ssid, ssid, strlen(ssid));
  if (psk) memcpy(config.sta.password, psk, strlen(psk));
  config.sta.threshold.rssi = -127;
  config.sta.threshold.authmode = mode;
  config.sta.pmf_cfg.capable = true;
  const auto result = esp_wifi_set_config(WIFI_IF_STA, &config);
  wipe(config.sta.password, sizeof(config.sta.password));
  return result;
}
}  // namespace

bool Uplink::start() {
  const auto onLink = [](void *context, esp_event_base_t, int32_t, void *) {
    static_cast<Uplink *>(context)->linkUp_.store(true);
  };
  if (esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_CONNECTED, onLink, this) != ESP_OK) return false;
  // Arduino's STA event handler retries its first failure even with
  // auto-reconnect disabled. Use IDF's netif and own all connection attempts.
  // The setup SoftAP brings Arduino WiFi up first, which already created the
  // default STA netif; a second one with the same key is rejected.
  auto *existing = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
  if (existing) {
    WiFi.setAutoReconnect(false);
    const auto onLost = [](void *context, esp_event_base_t, int32_t, void *data) {
      const auto &event = *static_cast<const wifi_event_sta_disconnected_t *>(data);
      auto &uplink = *static_cast<Uplink *>(context);
      if (event.reason != WIFI_REASON_ASSOC_LEAVE)
        uplink.disconnectReason_.store(event.reason ? unsigned(event.reason) : unsigned(WIFI_REASON_UNSPECIFIED));
    };
    if (esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, onLost, this) != ESP_OK ||
        esp_wifi_set_storage(WIFI_STORAGE_RAM) != ESP_OK)
      return false;
    wifi_mode_t mode = WIFI_MODE_NULL;
    if (esp_wifi_get_mode(&mode) != ESP_OK || (mode != WIFI_MODE_APSTA && esp_wifi_set_mode(WIFI_MODE_APSTA) != ESP_OK))
      return false;
    esp_wifi_set_ps(WIFI_PS_NONE);
    station_ = existing;
    return true;
  }
  esp_netif_config_t config = ESP_NETIF_DEFAULT_WIFI_STA();
  auto *station = esp_netif_new(&config);
  if (!station) return false;
  const auto onDisconnect = [](void *context, esp_event_base_t, int32_t, void *data) {
    const auto &event = *static_cast<const wifi_event_sta_disconnected_t *>(data);
    auto &uplink = *static_cast<Uplink *>(context);
    if (event.reason != WIFI_REASON_ASSOC_LEAVE)
      uplink.disconnectReason_.store(event.reason ? unsigned(event.reason) : unsigned(WIFI_REASON_UNSPECIFIED));
  };
  const bool attached = esp_netif_attach_wifi_station(station) == ESP_OK;
  const bool handler = attached && esp_wifi_set_default_wifi_sta_handlers() == ESP_OK &&
      esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, onDisconnect, this) == ESP_OK;
  if (!handler || esp_wifi_set_storage(WIFI_STORAGE_RAM) != ESP_OK || esp_wifi_set_mode(WIFI_MODE_APSTA) != ESP_OK) {
    if (handler) esp_event_handler_unregister(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, onDisconnect);
    if (attached) esp_netif_destroy_default_wifi(station);
    else esp_netif_destroy(station);
    return false;
  }
  esp_wifi_set_ps(WIFI_PS_NONE);
  station_ = station;
  return true;
}

void Uplink::requestLearn(const char *ssid) {
  const char *chosen = ssid && ssid[0] ? ssid : ssid_;
  if (!enterprise::ssidText(chosen, enterprise::kSsidCapacity)) {
    Serial.println("[EAP-LEARN] refused: give an SSID (wifi-enterprise-learn <ssid>) or save a profile first");
    return;
  }
  memcpy(learnSsid_, chosen, sizeof(learnSsid_));
  learnRequested_ = true;
}

void Uplink::setEnterprise(std::unique_ptr<enterprise::Profile> profile) {
  pending_ = std::move(profile);
  replace_ = true;
}

void Uplink::setPsk(const WifiSettings &profile) {
  psk_ = profile;
  pskChanged_ = true;
  pskDelay_ = 0;
  pskAt_ = 0;
}

bool Uplink::hasIp(uint64_t now) {
  esp_netif_ip_info_t info{};
  const bool up = esp_netif_is_netif_up(station_);
  const bool address = up && esp_netif_get_ip_info(station_, &info) == ESP_OK && info.ip.addr;
  if (stationLink(up, address, driverAnswer_, now - askedAt_) == StationLink::Ask) {
    wifi_ap_record_t ap{};
    const esp_err_t result = esp_wifi_sta_get_ap_info(&ap);
    const DriverAnswer answer = result == ESP_OK ? DriverAnswer::Connected
        : result == ESP_ERR_WIFI_NOT_CONNECT ? DriverAnswer::NotConnected : DriverAnswer::Unknown;
    if (answer == DriverAnswer::NotConnected && driverAnswer_ != answer)
      Serial.println("[WLAN] station has an address but no access point");
    driverAnswer_ = answer;
    askedAt_ = now;
  }
  return stationLink(up, address, driverAnswer_, now - askedAt_) == StationLink::Up;
}

bool Uplink::connectEnterprise() {
  const auto &p = *login_;
  eap::resetTunnel();
  linkUp_.store(false);
  const auto *identity = reinterpret_cast<const unsigned char *>(p.anonymous[0] ? p.anonymous : p.identity);
  const auto *username = reinterpret_cast<const unsigned char *>(p.username);
  const auto *password = reinterpret_cast<const unsigned char *>(p.password);
  const bool common = stationConfig(ssid_, nullptr, WIFI_AUTH_WPA2_ENTERPRISE) == ESP_OK &&
      esp_eap_client_set_eap_methods(ESP_EAP_TYPE_PEAP) == ESP_OK &&
      // In IDF 5.5 this setter fills the phase-2 setting shared by PEAP and TTLS.
      esp_eap_client_set_ttls_phase2_method(ESP_EAP_TTLS_PHASE2_MSCHAPV2) == ESP_OK &&
      esp_eap_client_set_identity(identity, strlen(reinterpret_cast<const char *>(identity))) == ESP_OK &&
      esp_eap_client_set_username(username, strlen(p.username)) == ESP_OK &&
      esp_eap_client_set_password(password, strlen(p.password)) == ESP_OK &&
      esp_eap_client_use_default_cert_bundle(false) == ESP_OK;
  if (!common) return false;
  if (leafPin_) {
    // Pinned server certificate: checked in eap_capture.cpp before the inner method.
    eap::armPin(pin_);
  } else if (esp_eap_client_set_ca_cert(reinterpret_cast<const unsigned char *>(radiusCa_.get()),
                                        strlen(radiusCa_.get()) + 1) != ESP_OK ||
             (p.domain[0] && esp_eap_client_set_domain_name(p.domain) != ESP_OK) ||
             esp_eap_client_set_disable_time_check(false) != ESP_OK) {
    return false;
  }
  return esp_wifi_sta_enterprise_enable() == ESP_OK && esp_wifi_connect() == ESP_OK;
}

// A random identity that cannot match a directory account, so a probe can
// never count against a real login. The handshake stops at the server
// certificate anyway (eap_capture.cpp), before the inner method.
bool Uplink::connectLearn() {
  char user[24], secret[24];
  snprintf(user, sizeof(user), "probe-%08lx", static_cast<unsigned long>(esp_random()));
  snprintf(secret, sizeof(secret), "%08lx%08lx", static_cast<unsigned long>(esp_random()),
           static_cast<unsigned long>(esp_random()));
  const auto *name = reinterpret_cast<const unsigned char *>(user);
  const bool ok = stationConfig(learnSsid_, nullptr, WIFI_AUTH_WPA2_ENTERPRISE) == ESP_OK &&
      esp_eap_client_set_eap_methods(ESP_EAP_TYPE_PEAP) == ESP_OK &&
      esp_eap_client_set_ttls_phase2_method(ESP_EAP_TTLS_PHASE2_MSCHAPV2) == ESP_OK &&
      esp_eap_client_set_identity(name, strlen(user)) == ESP_OK &&
      esp_eap_client_set_username(name, strlen(user)) == ESP_OK &&
      esp_eap_client_set_password(reinterpret_cast<const unsigned char *>(secret), strlen(secret)) == ESP_OK &&
      esp_eap_client_use_default_cert_bundle(false) == ESP_OK &&
      esp_wifi_sta_enterprise_enable() == ESP_OK && esp_wifi_connect() == ESP_OK;
  wipe(secret, sizeof(secret));
  return ok;
}

void Uplink::reportLearn(unsigned reason) {
  const auto *capture = eap::result();
  if (!capture || !capture->count) {
    Serial.printf("[EAP-LEARN] no certificate captured reason=%u (%s)\n", reason, reasonName(reason));
    return;
  }
  Serial.printf("[EAP-LEARN] certificates=%u truncated=%u\n", unsigned(capture->count), unsigned(capture->truncated));
  for (uint8_t i = 0; i < capture->count; ++i) {
    const auto &cert = capture->certs[i];
    Serial.printf("[EAP-LEARN] #%u subject=%s\n[EAP-LEARN] #%u issuer=%s\n[EAP-LEARN] #%u der=%u sha1=", unsigned(i),
                  cert.subject, unsigned(i), cert.issuer, unsigned(i), unsigned(cert.derLength));
    printHex(cert.sha1, sizeof(cert.sha1));
    Serial.print(" sha256=");
    printHex(cert.sha256, sizeof(cert.sha256));
    Serial.println();
  }
  Serial.println("[EAP-LEARN] compare these fingerprints with a trusted client before using the PEM");
  if (capture->derIndex >= 0) {
    Serial.printf("[EAP-LEARN] pem index=%d\n", int(capture->derIndex));
    printPem(capture->der, capture->derLength);
  }
}

void Uplink::finishHeap() {
  turn_.leave();
  if (!heapActive_) return;
  const auto minimum = heap_.finish();
  Serial.printf("[EAP] heap during sampled_free_min=%u min=%ld sampled_largest_min=%u\n", unsigned(lowestFree_),
                minimum == kHeapUnmeasured ? -1L : long(minimum), unsigned(smallestBlock_));
  heapActive_ = false;
  noteHeap(HeapOp::RadiusLogin, heapBefore_, minimum);
}

bool Uplink::cleanup(uint64_t now) {
  if (now < cleanupAt_) return false;
  esp_wifi_disconnect();
  const auto error = esp_wifi_sta_enterprise_disable();
  if (error != ESP_OK) {
    status_.state = "cleanup_failed";
    Serial.printf("[EAP] teardown failed: %s\n", esp_err_to_name(error));
    cleanupAt_ = now + enterprise::Retry::kFirstDelay;
    return false;
  }
  // The disable API also clears the SDK options and deinitializes PEAP.
  esp_eap_client_clear_identity();
  esp_eap_client_clear_username();
  esp_eap_client_clear_password();
  esp_eap_client_clear_ca_cert();
  eap::disarm();
  finishHeap();
  logHeap("after", heap_caps_get_minimum_free_size(kHeapCaps));
  disconnectReason_.store(0);
  cleanupAt_ = 0;
  phase_ = Phase::Fallback;
  pskAt_ = 0;
  return true;
}

void Uplink::failed(uint64_t now, unsigned reason, const char *label, bool auth) {
  const auto wait = retry_.fail(now, auth, esp_random());
  status_.reason = reason;
  status_.reasonLabel = label;
  status_.authFailures = retry_.authFailures();
  Serial.printf("[EAP] %s reason=%u auth_failures=%u retry_s=%lu locked=%u\n", label, reason,
                unsigned(status_.authFailures), static_cast<unsigned long>(wait), unsigned(retry_.locked()));
  finishHeap();
  phase_ = Phase::Cleanup;
}

bool Uplink::countsAgainstAccount(unsigned reason) const {
  enterprise::LoginResult result;
  result.tunnelOpened = eap::tunnelOpened();
  result.linkUp = linkUp_.load();
  result.rejected = reason == WIFI_REASON_AUTH_FAIL || reason == WIFI_REASON_802_1X_AUTH_FAILED;
  result.keyExchange = reason == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT || reason == WIFI_REASON_HANDSHAKE_TIMEOUT;
  return enterprise::countsAgainstAccount(result);
}

// The login cannot start now. The fallback network stays connected; if the
// station has left it already, the teardown returns to it.
bool Uplink::stay(uint64_t now, unsigned reason, bool turn) {
  if (turn) {
    turn_.leave();
    logHeap("admission", heap_caps_get_minimum_free_size(kHeapCaps));
    status_.reason = 0;
    status_.reasonLabel = "LOW_HEAP";
    Serial.printf("[EAP] login not started: LOW_HEAP retry_s=%lu\n", static_cast<unsigned long>(retry_.defer(now)));
  }
  if (phase_ == Phase::Prepare) {
    if (turn) phase_ = Phase::Cleanup;
    return false;
  }
  phase_ = Phase::Fallback;
  status_.state = "backoff";
  return fallback(now, reason);
}

bool Uplink::fallback(uint64_t now, unsigned reason) {
  if (pskChanged_) {
    esp_wifi_disconnect();
    pskChanged_ = false;
    return false;
  }
  if (!psk_.ssid[0]) return false;
  const bool up = !reason && hasIp(now);
  if (up) pskDelay_ = 0;
  else if (now >= pskAt_) {
    if (stationConfig(psk_.ssid, psk_.password, psk_.password[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN) == ESP_OK)
      esp_wifi_connect();
    pskDelay_ = pskDelay_ ? std::min<uint32_t>(300, pskDelay_ * 2) : 15;
    pskAt_ = now + pskDelay_;
  }
  return up;
}

bool Uplink::tick(uint64_t now, bool clockReady, HeapVerdict (*heap)()) {
  if (!station_) { status_.state = "station_unavailable"; return false; }
  if (replace_) {
    if (needsTeardown(phase_)) {
      // The turn ends here even if the teardown has to be repeated. The pin
      // stays armed until the supplicant has stopped.
      finishHeap();
      phase_ = Phase::Cleanup;
      if (!cleanup(now)) return false;
    }
    phase_ = Phase::Fallback;
    // The failure count follows one account on one SSID: re-saving the same
    // login cannot clear it, a different network or login starts fresh.
    const bool sameLogin = login_ && pending_ && login_->sameAccount(pending_->login) &&
                           !strcmp(ssid_, pending_->ssid);
    login_.reset();
    radiusCa_.reset();
    trusted_ = false;
    memset(ssid_, 0, sizeof(ssid_));
    if (pending_) memcpy(ssid_, pending_->ssid, sizeof(ssid_));
    configured_ = bool(pending_);
    profileMemoryError_ = false;
    if (pending_ && pending_->ca[0]) {
      login_.reset(new (std::nothrow) enterprise::Login(pending_->login));
      bool isCa = false;
      if (login_ && eap::fingerprintPem(pending_->ca, pin_, isCa)) {
        leafPin_ = !isCa;
        trusted_ = leafPin_;
        if (isCa) {
          const size_t length = strlen(pending_->ca) + 1;
          radiusCa_.reset(new (std::nothrow) char[length]);
          if (radiusCa_) memcpy(radiusCa_.get(), pending_->ca, length);
          trusted_ = bool(radiusCa_);
        }
      }
      if (trusted_) {
        Serial.printf("[EAP] trust=%s\n", leafPin_ ? "server-certificate-pin" : "ca-chain");
      } else {
        login_.reset();
        profileMemoryError_ = true;
      }
    }
    pending_.reset();
    replace_ = false;
    if (!sameLogin) { retry_.reset(); blockWait_.completed(); }
    status_ = {};
    status_.authFailures = retry_.authFailures();
  }
  // Finish teardown before allowing fallback or starting another TLS operation.
  if (phase_ == Phase::Cleanup) { cleanup(now); return false; }
  if (phase_ == Phase::Learning) {
    const auto reason = disconnectReason_.exchange(0);
    if (heapActive_) {
      lowestFree_ = std::min(lowestFree_, heap_caps_get_free_size(kHeapCaps));
      smallestBlock_ = std::min(smallestBlock_, heap_caps_get_largest_free_block(kHeapCaps));
    }
    if (!eap::captured() && !reason && now < deadline_) { status_.state = "learning"; return false; }
    finishHeap();
    reportLearn(reason);
    eap::disarm();
    cleanupAt_ = 0;
    phase_ = Phase::Cleanup;
    return false;
  }
  if (learnRequested_) {
    if (phase_ == Phase::Connecting || phase_ == Phase::Online) {
      learnRequested_ = false;
      Serial.println("[EAP-LEARN] refused: enterprise login active; run wifi-enterprise-clear first");
    } else if (!turn_.enter()) {
      // Another operation is using the memory; try on the next tick.
      return phase_ == Phase::Prepare ? false : fallback(now, disconnectReason_.exchange(0));
    } else if (heap() == HeapVerdict::Short) {
      learnRequested_ = false;
      logHeap("learn-admission", heap_caps_get_minimum_free_size(kHeapCaps));
      Serial.println("[EAP-LEARN] refused: LOW_HEAP");
      turn_.leave();
      phase_ = Phase::Fallback;
      pskAt_ = 0;
      return false;
    } else if (phase_ != Phase::Prepare) {
      // Leave any fallback network first; connect on the next tick.
      turn_.leave();
      esp_wifi_disconnect();
      phase_ = Phase::Prepare;
      return false;
    } else {
      learnRequested_ = false;
      if (!eap::arm()) {
        Serial.println("[EAP-LEARN] refused: no memory for the capture");
        turn_.leave();
        phase_ = Phase::Fallback;
        return false;
      }
      logHeap("learn-before", heap_caps_get_minimum_free_size(kHeapCaps));
      heapBefore_ = sampleHeap();
      lowestFree_ = heap_caps_get_free_size(kHeapCaps);
      smallestBlock_ = heap_caps_get_largest_free_block(kHeapCaps);
      heap_.start();
      heapActive_ = true;
      disconnectReason_.store(0);
      if (!connectLearn()) {
        Serial.println("[EAP-LEARN] setup failed");
        eap::disarm();
        finishHeap();
        cleanupAt_ = 0;
        phase_ = Phase::Cleanup;
        return false;
      }
      Serial.println("[EAP-LEARN] probing Midea with a throwaway identity");
      deadline_ = now + kLearnSeconds;
      phase_ = Phase::Learning;
      status_.state = "learning";
      return false;
    }
  }
  const auto reason = disconnectReason_.exchange(0);
  if (heapActive_) {
    lowestFree_ = std::min(lowestFree_, heap_caps_get_free_size(kHeapCaps));
    smallestBlock_ = std::min(smallestBlock_, heap_caps_get_largest_free_block(kHeapCaps));
  }
  if (phase_ == Phase::Connecting || phase_ == Phase::Online) {
    const auto verdict = eap::pinState();
    if (verdict == eap::PinState::Mismatch || verdict == eap::PinState::Expired) {
      failed(now, reason, eap::pinLabel(verdict), false);
      return false;
    }
    if (reason) {
      failed(now, reason, reasonName(reason), countsAgainstAccount(reason));
      return false;
    }
    // An address can remain from the previous network. It counts only after the
    // station has associated for this login.
    if (linkUp_.load() && hasIp(now)) {
      // Fail closed: with a pinned server certificate the link counts only
      // after the handshake hook has actually matched the pin.
      if (leafPin_ && verdict != eap::PinState::Ok) {
        failed(now, 0, "CERT_PIN_NOT_CHECKED", false);
        return false;
      }
      if (phase_ == Phase::Connecting) {
        phase_ = Phase::Online;
        finishHeap();
        logHeap("associated", heap_caps_get_minimum_free_size(kHeapCaps));
        Serial.printf("[EAP] connected, server verified by %s\n", leafPin_ ? "pinned certificate" : "CA chain");
        retry_.reset();
        blockWait_.completed();
        status_ = {};
        eap::resetTunnel();  // From here on only a re-authentication opens one.
      }
      status_.state = "connected";
      return true;
    }
    if (phase_ == Phase::Online) {
      phase_ = Phase::Connecting;
      deadline_ = now + kConnectSeconds;
    }
    if (now >= deadline_) {
      failed(now, 0, "CONNECT_TIMEOUT", countsAgainstAccount(0));
      return false;
    }
    status_.state = "connecting";
    return false;
  }
  if (!enterprise::ready(trusted_, clockReady) || !retry_.due(now)) {
    phase_ = Phase::Fallback;
    status_.state = !configured_ ? "unset" : profileMemoryError_ ? "profile_no_memory" : !trusted_ ? "needs_ca" :
                    !clockReady ? "needs_time" : retry_.locked() ? "locked" : "backoff";
    return fallback(now, reason);
  }
  const bool turn = turn_.enter();
  const HeapVerdict verdict = turn ? heap() : HeapVerdict::Short;
  switch (loginStep(phase_ != Phase::Prepare, turn, blockWait_.admits(verdict, now))) {
    case LoginStep::Stay: return stay(now, reason, turn);
    case LoginStep::Prepare:
      turn_.leave();
      esp_wifi_disconnect();
      phase_ = Phase::Prepare;
      status_.state = "preparing";
      return false;
    case LoginStep::Start: break;
  }
  if (verdict == HeapVerdict::BlockTooSmall) {
    Serial.println("[EAP] login with a small largest block");
    blockWait_.started(now);
  }
  logHeap("before", heap_caps_get_minimum_free_size(kHeapCaps));
  heapBefore_ = sampleHeap();
  lowestFree_ = heap_caps_get_free_size(kHeapCaps);
  smallestBlock_ = heap_caps_get_largest_free_block(kHeapCaps);
  heap_.start();
  heapActive_ = true;
  if (!connectEnterprise()) {
    failed(now, 0, "EAP_SETUP_FAILED", false);
    return false;
  }
  status_.state = "connecting";
  deadline_ = now + kConnectSeconds;
  phase_ = Phase::Connecting;
  return false;
}
}  // namespace gw::adaptive::website
#endif
