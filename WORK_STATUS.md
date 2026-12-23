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

## Historical wire-v1 baseline (2026-11-10)

- Gateway `main`: `8f95c0e542bb4a198256cf235ce86c9bb8824efd` (merged PR #6, 2026-11-07).
- PlatformIO target: ESP32-C3 + Ra-01SH, preserved on `backup-main` after the Heltec retarget.
- LoRa: Energy Station v1, per-node HMAC keys, session/replay checks, ACK scheduling, CAD before POLL, and bounded queues.
- Storage: local config/sequence banks, up to 64 immutable checkpoint records, and 64 retained node/session sequence entries.
- Dashboard: local ESP32 Wi-Fi AP and HTTP server. Station Wi-Fi and the website uplink arrived in later Adaptive firmware.

## Client reference

Gateway CI checks node source at `a0e48ba9c1756e655318168d01ffaed10c151ec7` and the historical v1 baseline at `737cfff590c0cbea33895df17c3e3ffc06449e15`.

The ESP32-S3 client `main` has advanced to `ade92292bf945a92c297b1542b944b7ed3cd7ee2` as inspected on 2026-11-10. Its current LoRa framing header still defines Energy Station v1 and the same wire sizes; full gateway regression against that exact commit has **not** been run by the pinned gateway CI. Do not describe the CI-pinned revision as today's client HEAD.

Client PR #5 and gateway PR #2 are merged; they are not outstanding draft PRs.

## Tests and outstanding work

GitHub Actions for gateway commit `8f95c0e` completed successfully on 2026-11-07:
https://github.com/gedxxe/esp32-modbus-energy-gateway/actions/runs/42379551625

This confirms the configured software checks for that commit, not a physical gateway test.

Open work for this baseline:
1. Test compatibility against the newest client source without changing LoRa v1 wire semantics.
2. Measure ACK backlog with the configured client intervals and actual number of nodes.
3. Validate gateway/node communication, restart handling, archive storage, and radio behavior with physical devices.
4. Plan capacity/recovery for 64 archive records and 64 sequence ledger entries before long-term use.

Documentation cleanup is separate from firmware fixes. Do not merge a wording-only change with radio, storage, or board modifications.

## Adaptive-LoRa Gateway experiment (2026-12-14, branch `LoraExperimentalv0.1.0`)

Board retargeted to the Heltec WiFi LoRa 32 V3.4 (ESP32-S3, onboard SX1262); `backup-main` = `main` = `01a9c9a` keeps the ESP32-C3 baseline. New images `heltec_v3_adaptive` (FRESHNESS) and `heltec_v3_adaptive_rotation` (ROTATION) implement the wire-v7 Gateway for Client `LoraExperimentalv0.1.0` (6a9ad29) with Adaptive-LoRa c95ee94, a verified durable outbox and a dashboard of connected Clients, received records and flow gauges. Software evidence: native 93/93, Client-Gateway host state machine 495/495 per scheduler, all three firmware builds. Hardware, RF and heap measurements are open. Details: [engineering record](docs/engineering/LORA_GATEWAY_EXPERIMENTAL_V0_1_0.md).
