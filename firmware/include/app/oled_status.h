// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Onboard 128x64 SSD1306 of the Heltec V3.4 (I2C on GPIO17/18, reset GPIO21,
// powered through Vext GPIO36 held LOW). A low-priority core-0 task redraws a
// read-only status page once a second from the published snapshot. It never
// touches the radio, SPI or flash. A missing display is reported once and the
// gateway keeps running.
namespace gw {
// Copies the access-point name; call after the access point is up. `password`
// is the random Wi-Fi password of a first setup, else null. The display shows it.
void startOledStatus(const char *ssid, const char *password);
} // namespace gw
