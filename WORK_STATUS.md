# Gateway development status

This file records the source baseline and available verification evidence.

## Adaptive gateway baseline

- The Heltec WiFi LoRa 32 V3.4 builds run either Energy Station wire v1 (`heltec_v3`) or Adaptive-LoRa wire v7 (`heltec_v3_adaptive` and `heltec_v3_adaptive_rotation`).
- Adaptive builds keep the local AP and dashboard active while the station joins a 2.4 GHz WPA2-Personal network or a WPA2-Enterprise PEAP/MSCHAPv2 network. Set the Personal SSID under **Website → Factory Wi-Fi** or enter the Enterprise SSID at the `wifi-enterprise` prompt.
- The Adaptive durable outbox forwards to the compatible HTTPS Gateway API endpoint in the downloaded Gateway credential. The Gateway uses its public CA bundle by default. For private HTTPS, install the long-lived root CA with `website-ca` and leave the short-lived leaf on the server. Follow the [uplink commissioning guide](docs/COMMISSIONING.md#adaptive-gateway-uplink).

## Gateway stability rework, v0.3.1 (2026-12-23, branch `LoraExperimentalv0.3.1`)

- Heap use, retry rules, outbox recovery, 802.1X failure counting and the network clock were reworked. The rules are in [the Adaptive Gateway notes](docs/engineering/LORA_GATEWAY_EXPERIMENTAL_V0_2_0.md#forwarding-rules-audit-fix-2026-12-16).
- Evidence: host tests, and in CI the linked images with their stack, flash layout and memory checks. The final image ran for four minutes on one bench board without a Client ([values](docs/VERIFICATION.md)). `main` publishes the Adaptive image in the browser flasher.
- Open: records of a Client over LoRa to the website, the time a storage pass takes while records are moved, the DHCP time server on the site network, power cuts and 24 hours of operation. See the [board checks](docs/BOARD_CHECKS.md).

## Earlier versions

The ESP32-C3 gateway with wire v1 is preserved on `backup-main`. The choices behind each version are in the [architecture decisions](docs/DECISIONS.md).

## Adaptive-LoRa Gateway experiment (2026-12-14, branch `LoraExperimentalv0.1.0`)

Board retargeted to the Heltec WiFi LoRa 32 V3.4 (ESP32-S3, onboard SX1262); `backup-main` = `main` = `01a9c9a` keeps the ESP32-C3 baseline. New images `heltec_v3_adaptive` (FRESHNESS) and `heltec_v3_adaptive_rotation` (ROTATION) implement the wire-v7 Gateway for Client `LoraExperimentalv0.1.0` (6a9ad29) with Adaptive-LoRa c95ee94, a verified durable outbox and a dashboard of connected Clients, received records and flow gauges. Software evidence: native 93/93, Client-Gateway host state machine 495/495 per scheduler, all three firmware builds. Hardware, RF and heap measurements are open. Details: [engineering record](docs/engineering/LORA_GATEWAY_EXPERIMENTAL_V0_1_0.md).
