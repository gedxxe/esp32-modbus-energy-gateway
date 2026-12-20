![Board](assets/badges/board.svg) ![LoRa](assets/badges/protocol.svg) ![RadioLib](assets/badges/radiolib.svg)

# Gateway hardware: Heltec WiFi LoRa 32 V3.4

The gateway runs on the same board as the Energy Station Client: a **Heltec WiFi LoRa 32 V3.4** with an ESP32-S3FN8 (dual-core Xtensa LX7 at 240 MHz, 8 MB QIO flash, no PSRAM) and an onboard high-band SX1262 for 902–928 MHz. The owner confirmed on 2026-12-14 that V3.4 uses the V3.2 wiring, so the pin map is the V3.2 schematic and the pinned Arduino `heltec_wifi_lora_32_V3` variant. The earlier ESP32-C3-DevKitM-1 + Ra-01SH reference target has been retired from this repository; its history remains in Git (`backup-main`).

Board choice and pin map are compile-time facts in two places that `python tools/check_wiring.py` keeps identical: `firmware/include/board/reference.h` (Energy Station wire-v1 radio path) and the vendored `firmware/lib/AdaptiveLoRa/include/board_profile.h` (Adaptive-LoRa path, unmodified upstream file shared byte-for-byte with the Client).

## Radio nets (onboard, no user wiring)

The SX1262 is soldered on the Heltec board. There are no wires to make between the ESP32-S3 and the radio; the table documents the traces so that a firmware or board-revision change can be reviewed against it. GPIO numbers are not header pin ordinals.

| ESP32-S3 | SX1262 | Use |
|---|---|---|
| GPIO8 | NSS | SPI chip select (FSPI) |
| GPIO9 | SCK | SPI clock |
| GPIO10 | MOSI | SPI data to the radio |
| GPIO11 | MISO | SPI data from the radio |
| GPIO12 | NRESET | Radio reset |
| GPIO13 | BUSY | Busy input; RadioLib waits are bounded |
| GPIO14 | DIO1 | IRQ; the ISR only latches a timestamp |
| — | DIO2 | Onboard RF switch, `setDio2AsRfSwitch(true)` |
| — | DIO3 | Onboard 1.8 V TCXO supply |
| — | RF out | IPEX/U.FL antenna connector |

![Heltec V3.4 onboard radio nets](assets/wiring-heltec-v3.svg)

Machine-readable companion: [wiring-heltec-v3.csv](wiring-heltec-v3.csv). Not used by either radio path: GPIO0 (PRG button, strapping pin, keep released during reset), GPIO35 (white LED) and GPIO36 (Vext for the OLED rail). USB programming goes through the onboard CP2102 on UART0; `ARDUINO_USB_CDC_ON_BOOT=0`.

## Precautions

- **Never transmit without an antenna.** Fit a 902–928 MHz antenna (or a suitable 50-ohm load/attenuator for bench work) on the IPEX connector before power-up. The SX1262 can be damaged by full-power TX into an open port.
- **Use the 915 MHz hardware variant only.** The 863–870 MHz V3 variant has a different matching network. The vendored board profile rejects frequencies outside 902–928 MHz.
- **Radio settings must be identical on both ends.** Frequency, TX power, regional profile and the 32-byte payload ceiling are part of the AL08 profile digest. A one-sided change makes SecureLink refuse the credentials (`security_profile_mismatch`); this is intentional.
- **Regional authorization is the operator's responsibility.** The software default carrier is 915.000 MHz. Confirm the Indonesian frequency plan, EIRP, antenna gain and feeder loss (see [RF_COMPLIANCE_ID.md](RF_COMPLIANCE_ID.md)) before provisioning; a profile without a valid regional record keeps the radio off.
- **Power.** Use a stable 5 V USB supply or the Heltec battery input. Wi-Fi bursts plus LoRa TX at high power draw several hundred mA; weak USB hubs cause brownouts that look like radio faults.
- **Do not flash the filesystem image on an active gateway.** It replaces the LittleFS partition (legacy archives and the Adaptive durable outbox).

## Adaptive Wi-Fi

The ESP32-S3 shares one 2.4 GHz Wi-Fi radio between the local AP and station connection. The AP channel may follow the station's channel after it joins a WPA2-Personal or WPA2-Enterprise PEAP/MSCHAPv2 network. Check local dashboard connectivity after association with the intended SSID. See [uplink commissioning](COMMISSIONING.md#adaptive-gateway-uplink).

## Flash layout (8 MB)

| Partition | Offset | Bytes | Purpose |
|---|---|---|---|
| nvs | 0x9000 | 0x5000 | Framework/Wi-Fi NVS |
| gw_nvs | 0xE000 | 0xB000 | Wire-v1 configuration and sequence banks; never auto-erased |
| phy_init | 0x19000 | 0x1000 | PHY calibration |
| alora_nvs | 0x1A000 | 0x5000 | Adaptive-LoRa role record, AL08 credential and Gateway session number (upstream layout) |
| factory | 0x20000 | 0x300000 | Single application; no OTA |
| archives | 0x320000 | 0x4E0000 | LittleFS: wire-v1 checkpoint archives and `/alora/outbox.bin` |

`tools/pio_flash_guard.py` removes the platform's `boot_app0` image (it would land on `gw_nvs`) and `python tools/check_flash_layout.py` verifies the built partition table and images.

## Hardware evidence status

Pin map, TCXO and RF switch: SOURCE REVIEW against the vendored upstream board profile and the Client's verified Heltec map; the same mapping runs on the owner's V3.4 Client. Gateway-side SX1262 initialization, BUSY release, DIO1, RSSI/SNR, conducted power and range: **NOT MEASURED** until the commissioning procedure in [COMMISSIONING.md](COMMISSIONING.md) and [the Adaptive engineering record](engineering/LORA_GATEWAY_EXPERIMENTAL_V0_1_0.md) is run on the bench.
