#pragma once
// Gateway board: Heltec WiFi LoRa 32 V3.4 (ESP32-S3FN8, 8 MB flash, no PSRAM),
// onboard high-band SX1262, 863-928 MHz variant. The owner confirmed that V3.4
// uses the V3.2 wiring, so the map below is the V3.2 schematic / Arduino
// heltec_wifi_lora_32_V3 variant, the same map the Energy Station Client and
// the vendored Adaptive-LoRa board_profile.h use. The radio is soldered on the
// board: there are no user wires between the ESP32-S3 and the SX1262.
// GPIO numbers, not header pin ordinals.
namespace gw {
namespace board {
constexpr int sck = 9, miso = 11, mosi = 10, cs = 8, reset = 12, busy = 13, dio1 = 14;
constexpr bool dio2RfSwitch = true;   // DIO2 drives the onboard RF switch.
constexpr float tcxoVoltage = 1.8f;   // DIO3 supplies the onboard 1.8 V TCXO.
constexpr int userButton = 0, whiteLed = 35, vext = 36;  // Not used by the radio path.
// Onboard SSD1306 (0x3C), powered through Vext (LOW = on).
constexpr int oledSda = 17, oledScl = 18, oledReset = 21;
constexpr const char *name = "Heltec WiFi LoRa 32 V3.4 (ESP32-S3, SX1262 863-928 MHz)";
} // namespace board
} // namespace gw
