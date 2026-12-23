// SPDX-License-Identifier: GPL-3.0-only
#if defined(GATEWAY_WIFI_SCAN)
#include <Arduino.h>
#include <WiFi.h>
#include <esp_wifi.h>

// Bench diagnostic only. Scan another SSID with
// build_flags = ... -D GATEWAY_SCAN_SSID=\"Name\"
#ifndef GATEWAY_SCAN_SSID
#define GATEWAY_SCAN_SSID "Midea"
#endif
namespace {
constexpr char kSsid[] = GATEWAY_SCAN_SSID;
constexpr unsigned kScanCount = 3;
constexpr int kUnknownPmf = -1;
constexpr size_t kInformationElements = 36;  // MAC header and beacon fixed fields
constexpr size_t kFcsBytes = 4;
portMUX_TYPE observationLock = portMUX_INITIALIZER_UNLOCKED;
uint8_t observedBssid[6]{};
int pmf = kUnknownPmf;

uint16_t readLe16(const uint8_t* p) {
  return p[0] | uint16_t(p[1]) << 8;
}

int pmfFlags(const uint8_t* rsn, size_t size) {
  // RSN version and group suite, followed by two counted suite lists.
  if (size < 6 || readLe16(rsn) != 1) return kUnknownPmf;
  size_t pos = 6;
  for (unsigned list = 0; list < 2; ++list) {
    if (size - pos < 2) return kUnknownPmf;
    const size_t count = readLe16(rsn + pos);
    pos += 2;
    if (count == 0 || count > (size - pos) / 4) return kUnknownPmf;
    pos += count * 4;
  }
  if (pos == size) return 0;  // Optional capabilities default to zero.
  if (size - pos < 2) return kUnknownPmf;
  return readLe16(rsn + pos) & 0xc0;  // MFPC bit 7, MFPR bit 6
}

void observeBeacon(void* buffer, wifi_promiscuous_pkt_type_t type) {
  if (type != WIFI_PKT_MGMT) return;
  const auto* packet = static_cast<wifi_promiscuous_pkt_t*>(buffer);
  if (packet->rx_ctrl.sig_len < kInformationElements + kFcsBytes) return;
  const auto* frame = packet->payload;
  if (frame[0] != 0x80 && frame[0] != 0x50) return;  // Beacon or probe response
  const size_t end = packet->rx_ctrl.sig_len - kFcsBytes;
  int flags = 0;  // A complete beacon without an RSN element has no PMF flags.
  for (size_t pos = kInformationElements; pos < end;) {
    if (end - pos < 2 || frame[pos + 1] > end - pos - 2) return;
    const size_t len = frame[pos + 1];
    if (frame[pos] == 48) {
      flags = pmfFlags(frame + pos + 2, len);
      break;
    }
    pos += len + 2;
  }
  if (flags == kUnknownPmf) return;
  portENTER_CRITICAL(&observationLock);
  if (memcmp(frame + 16, observedBssid, sizeof(observedBssid)) == 0) pmf = flags;
  portEXIT_CRITICAL(&observationLock);
}

int readPmf(const wifi_ap_record_t& ap) {
  if (esp_wifi_set_channel(ap.primary, WIFI_SECOND_CHAN_NONE) != ESP_OK) return kUnknownPmf;
  portENTER_CRITICAL(&observationLock);
  memcpy(observedBssid, ap.bssid, sizeof(observedBssid));
  pmf = kUnknownPmf;
  portEXIT_CRITICAL(&observationLock);
  if (esp_wifi_set_promiscuous(true) != ESP_OK) return kUnknownPmf;
  delay(450);
  esp_wifi_set_promiscuous(false);
  portENTER_CRITICAL(&observationLock);
  const int flags = pmf;
  portEXIT_CRITICAL(&observationLock);
  return flags;
}

void scan(unsigned attempt, bool canReadPmf) {
  wifi_scan_config_t config{};
  config.scan_type = WIFI_SCAN_TYPE_PASSIVE;
  config.scan_time.passive = 360;
  uint16_t results = 0;
  esp_err_t error = esp_wifi_scan_start(&config, true);
  if (error == ESP_OK) error = esp_wifi_scan_get_ap_num(&results);
  unsigned matches = 0;
  for (uint16_t i = 0; error == ESP_OK && i < results; ++i) {
    wifi_ap_record_t ap{};
    error = esp_wifi_scan_get_ap_record(&ap);
    if (error != ESP_OK || strcmp(reinterpret_cast<const char*>(ap.ssid), kSsid) != 0) continue;
    ++matches;
    const int flags = canReadPmf ? readPmf(ap) : kUnknownPmf;
    Serial.printf("[WiFi scan] %u/%u Midea bssid=%02x:%02x:%02x:%02x:%02x:%02x channel=%u rssi=%d authmode=%d pairwise=%d ",
                  attempt, kScanCount, ap.bssid[0], ap.bssid[1], ap.bssid[2], ap.bssid[3], ap.bssid[4], ap.bssid[5],
                  ap.primary, ap.rssi, ap.authmode, ap.pairwise_cipher);
    if (flags == kUnknownPmf) Serial.println("pmf=unknown");
    else Serial.printf("pmf_capable=%u pmf_required=%u\n", unsigned((flags >> 7) & 1), unsigned((flags >> 6) & 1));
  }
  if (error != ESP_OK) esp_wifi_clear_ap_list();
  Serial.printf("[WiFi scan] %u/%u total=%u matches=%u status=%s\n", attempt, kScanCount, results, matches,
                esp_err_to_name(error));
}
}  // namespace

void setup() {
  Serial.begin(115200);
  WiFi.persistent(false);
  if (!WiFi.mode(WIFI_STA)) {
    Serial.println("[WiFi scan] station initialization failed");
    return;
  }
  const wifi_promiscuous_filter_t managementOnly{WIFI_PROMIS_FILTER_MASK_MGMT};
  const bool canReadPmf = esp_wifi_set_promiscuous_filter(&managementOnly) == ESP_OK &&
                          esp_wifi_set_promiscuous_rx_cb(observeBeacon) == ESP_OK;
  delay(1500);
  for (unsigned attempt = 1; attempt <= kScanCount; ++attempt) scan(attempt, canReadPmf);
  WiFi.mode(WIFI_OFF);
  Serial.println("[WiFi scan] complete");
}

void loop() { delay(1000); }
#endif
