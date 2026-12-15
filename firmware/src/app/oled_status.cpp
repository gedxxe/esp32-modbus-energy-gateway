// SPDX-License-Identifier: GPL-3.0-only
#include "app/oled_status.h"
#include <Adafruit_SSD1306.h>
#include <Arduino.h>
#include <WiFi.h>
#include <Wire.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include "board/reference.h"
#if defined(GATEWAY_STACK_ADAPTIVE)
#include "adaptive/runtime.h"
#endif

namespace gw {
namespace {
constexpr uint8_t kAddress = 0x3C;
constexpr uint32_t kPeriodMs = 1000;
constexpr uint64_t kOnlineUs = 300000000ULL;  // Same 5 min window as the dashboard.
char apName[33] = {};
Adafruit_SSD1306 *display = nullptr;

void line(uint8_t row, const char *text) {
  display->setCursor(0, row * 8);
  display->print(text);
}

#if defined(GATEWAY_STACK_ADAPTIVE)
void drawAdaptive() {
  static adaptive::GatewayStatus s;  // Large; this task is the only user.
  char t[24];
  if (!adaptive::status(s)) {
    line(2, "Starting...");
    return;
  }
  line(1, adaptive::stateName(s.state));
  if (!s.configured) {
    line(3, "No network yet:");
    line(4, "open the dashboard,");
    line(5, "Provisioning tab");
    return;
  }
  snprintf(t, sizeof(t), "%lu.%03lu MHz %.8s", (unsigned long)(s.frequencyKhz / 1000),
           (unsigned long)(s.frequencyKhz % 1000), s.region);
  line(2, t);
  const uint64_t now = uint64_t(esp_timer_get_time());
  uint16_t online = 0;
  uint64_t lastData = 0;
  adaptive::ClientState c;
  for (uint16_t i = 0; i < s.population; ++i) {
    if (!adaptive::client(i, c)) break;
    if (c.contact && now >= c.contactUs && now - c.contactUs <= kOnlineUs) ++online;
    if (c.offers && c.dataUs > lastData) lastData = c.dataUs;
  }
  snprintf(t, sizeof(t), "Net %u  Online %u/%u", s.network, online, s.population);
  line(3, t);
  snprintf(t, sizeof(t), "Frame %lu  RX %lu", (unsigned long)s.link.frame, (unsigned long)s.link.data);
  line(4, t);
  if (lastData && now >= lastData) {
    const uint32_t age = uint32_t((now - lastData) / 1000000ULL);
    if (age < 120) snprintf(t, sizeof(t), "Last data %lus ago", (unsigned long)age);
    else snprintf(t, sizeof(t), "Last data %lum ago", (unsigned long)(age / 60));
  } else {
    snprintf(t, sizeof(t), "No data yet");
  }
  line(5, t);
}
#endif

void task(void *) {
  for (;;) {
    display->clearDisplay();
    display->setTextColor(SSD1306_WHITE);
    display->setTextSize(1);
    display->setTextWrap(false);
    line(0, "MIDEA LoRa GATEWAY");
#if defined(GATEWAY_STACK_ADAPTIVE)
    drawAdaptive();
#else
    line(1, "Wire v1 gateway");
#endif
    line(6, apName);
    char ip[24];
    snprintf(ip, sizeof(ip), "%s  up %lum", WiFi.softAPIP().toString().c_str(), (unsigned long)(millis() / 60000));
    line(7, ip);
    display->display();
    vTaskDelay(pdMS_TO_TICKS(kPeriodMs));
  }
}
} // namespace

void startOledStatus(const char *ssid) {
  if (display) return;
  snprintf(apName, sizeof(apName), "%s", ssid ? ssid : "");
  // Vext powers the OLED; the panel needs a reset pulse after power-up.
  pinMode(board::vext, OUTPUT);
  digitalWrite(board::vext, LOW);
  delay(20);
  pinMode(board::oledReset, OUTPUT);
  digitalWrite(board::oledReset, LOW);
  delay(10);
  digitalWrite(board::oledReset, HIGH);
  delay(10);
  if (!Wire1.begin(board::oledSda, board::oledScl, 400000)) {
    Serial.println("[OLED] I2C start failed; display off");
    return;
  }
  Wire1.setTimeOut(40);
  Wire1.beginTransmission(kAddress);
  if (Wire1.endTransmission() != 0) {
    Serial.println("[OLED] no SSD1306 at 0x3C; display off");
    return;
  }
  display = new (std::nothrow) Adafruit_SSD1306(128, 64, &Wire1, -1);
  if (!display || !display->begin(SSD1306_SWITCHCAPVCC, kAddress, false, false)) {
    Serial.println("[OLED] SSD1306 init failed; display off");
    delete display;
    display = nullptr;
    return;
  }
  // Core 0 at the lowest application priority: the radio worker runs on core 1.
  if (xTaskCreatePinnedToCore(task, "oled", 4096, nullptr, 1, nullptr, 0) != pdPASS) {
    Serial.println("[OLED] task allocation failed; display off");
    return;
  }
  Serial.println("[OLED] status display on");
}
} // namespace gw
