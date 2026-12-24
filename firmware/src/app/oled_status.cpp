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
#include "adaptive/website.h"
#endif

namespace gw {
namespace {
constexpr uint8_t kAddress = 0x3C;
constexpr uint32_t kPeriodMs = 1000;
constexpr uint64_t kOnlineUs = 300000000ULL;  // Same 5 min window as the dashboard.
char apName[33] = {};
char setupPassword[13] = {};  // Empty when the owner has saved a password.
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
  adaptive::website::View website;
  adaptive::website::view(website);
  snprintf(t, sizeof(t), "Web: %.16s", website.state);
  line(5, t);
  line(1, adaptive::stateName(s.state));
  if (!s.configured) {
    line(3, "No network yet:");
    line(4, "open the dashboard,");
    return;
  }
  snprintf(t, sizeof(t), "%lu.%03lu MHz %.8s", (unsigned long)(s.frequencyKhz / 1000),
           (unsigned long)(s.frequencyKhz % 1000), s.region);
  line(2, t);
  const uint64_t now = uint64_t(esp_timer_get_time());
  uint16_t online = 0;
  uint16_t named = 0;
  const uint16_t start = s.population ? (millis() / 10000) % s.population : 0;
  adaptive::ClientState c;
  for (uint16_t offset = 0; offset < s.population; ++offset) {
    const uint16_t i = (start + offset) % s.population;
    if (!adaptive::client(i, c)) continue;
    if (c.contact && now >= c.contactUs && now - c.contactUs <= kOnlineUs) ++online;
    if (!named) {
      adaptive::website::NodeView node;
      adaptive::website::nodeView(s.generationTag, c, node);
      if (node.card.node) {
        named = c.id;
        const char *name = node.card.name[0] ? node.card.name : node.card.identity.device;
        switch ((millis() / 2000) % 5) {
          case 1: if (node.card.location[0]) name = node.card.location; break;
          case 2: name = node.card.identity.device; break;
          case 3: name = node.forwarding; break;
          case 4:
            if (c.contact && now >= c.contactUs)
              snprintf(t, sizeof(t), "#%u LoRa %lus", c.id, (unsigned long)((now - c.contactUs) / 1000000));
            else snprintf(t, sizeof(t), "#%u No LoRa contact", c.id);
            name = nullptr;
            break;
        }
        if (name)
          snprintf(t, sizeof(t), "#%u %.14s%s", c.id, name, !strcmp(node.fingerprint, "mismatch") ? " !" : "");
        line(4, t);
      }
    }
  }
  snprintf(t, sizeof(t), "Net %u  Online %u/%u", s.network, online, s.population);
  line(3, t);
  if (!named) {
    snprintf(t, sizeof(t), "Frame %lu  RX %lu", (unsigned long)s.link.frame, (unsigned long)s.link.data);
    line(4, t);
  }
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
    if (setupPassword[0]) {
      // 21 characters, the full width. It replaces the website state.
      display->fillRect(0, 5 * 8, 128, 8, SSD1306_BLACK);
      line(5, "Wi-Fi pw ");
      display->print(setupPassword);
    }
    line(6, apName);
    char ip[24];
    snprintf(ip, sizeof(ip), "%s  up %lum", WiFi.softAPIP().toString().c_str(), (unsigned long)(millis() / 60000));
    line(7, ip);
    display->display();
    vTaskDelay(pdMS_TO_TICKS(kPeriodMs));
  }
}
} // namespace

void startOledStatus(const char *ssid, const char *password) {
  if (display) return;
  snprintf(apName, sizeof(apName), "%s", ssid ? ssid : "");
  snprintf(setupPassword, sizeof(setupPassword), "%s", password ? password : "");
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
