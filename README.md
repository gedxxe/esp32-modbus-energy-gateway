# ESP32 Modbus Energy — LoRa Gateway

Firmware for a **Heltec WiFi LoRa 32 V3.4** (ESP32-S3, onboard SX1262, 902–928 MHz) gateway that receives power-meter and gas flow-meter data from the separate [Energy Station Client firmware](https://github.com/gedxxe/esp32-modbus-energy), which runs on the same Heltec board.

The gateway serves a **local Wi-Fi access point and dashboard**. It does **not** implement a Wi-Fi station connection, database upload or an uplink to the Midea website; received records are kept in a durable local outbox and exported from the dashboard as CSV.

## Two radio stacks, one owner per image

| Build environment | Radio protocol | Status |
| --- | --- | --- |
| `heltec_v3` (default) | Energy Station wire v1 (HMAC, POLL/TELEMETRY, checkpoints) | Previous gateway behaviour, retargeted from ESP32-C3 to Heltec V3.4 |
| `heltec_v3_adaptive` | Adaptive-LoRa 0.3.0-alpha.1 wire v7, schedule 4, **FRESHNESS** scheduler | Experimental branch `LoraExperimentalv0.1.0`, matches Client `LoraExperimentalv0.1.0` |
| `heltec_v3_adaptive_rotation` | Same wire v7 stack, **ROTATION** scheduler | Control build for scheduler comparison |

The Adaptive Gateway authenticates every Beacon/Request/Grant/DATA/ACK exchange (AES-CCM, P-256 signatures, AL08 profile-bound credentials), supports one Client (point-to-point) or up to 128 registered Clients (point-to-multipoint), decodes the Client's own 17/25/29/32-byte application records, and only acknowledges a durable power checkpoint or gas hourly record after it was written and read back from flash. The dashboard shows which Clients are connected, the data received with Client capture time (WIB) and gateway reception age, and a flow-meter gauge with the same geometry as the Client firmware.

```text
Power meter / gas flow meter → Modbus RTU → Heltec V3.4 Client (Energy Station)
      → encrypted Adaptive-LoRa wire v7 (or wire v1) → Heltec V3.4 Gateway
      → durable outbox + local dashboard (AP 192.168.4.1) → CSV export
```

[Adaptive engineering record](docs/engineering/LORA_GATEWAY_EXPERIMENTAL_V0_1_0.md) · [Hardware](docs/HARDWARE.md) · [Wire v1 protocol](docs/NODE_COMPATIBILITY.md) · [Firmware design](docs/ARCHITECTURE.md)

## Build and test

Open **`firmware/`** in VS Code with PlatformIO. Do not open the repository root as the PlatformIO project. Run one PlatformIO build at a time.

| Setting | Value |
| --- | --- |
| Board | `heltec_wifi_lora_32_V3` (ESP32-S3FN8, 8 MB flash, no PSRAM) |
| Radio | Onboard SX1262, TCXO 1.8 V on DIO3, RF switch on DIO2 |
| Platform | pioarduino `55.03.311` (Arduino 3.3.11, ESP-IDF 5.5) |
| RadioLib / ArduinoJson | `7.8.1` / `7.3.1` |
| Adaptive-LoRa | `c95ee94` (0.3.0-alpha.1), vendored byte-for-byte |

From the repository root (computer terminal):

```powershell
cd dashboard; npm ci; npm run build; npm test; cd ..
python -m platformio run --project-dir firmware -e heltec_v3
python -m platformio run --project-dir firmware -e heltec_v3_adaptive
python -m platformio run --project-dir firmware -e heltec_v3_adaptive_rotation
python tools/check_vendor.py --self-test
python tools/check_wiring.py
python tools/check_flash_layout.py
```

Native C++ tests need a POSIX g++ 9+ (WSL on Windows) and the Mbed TLS 3.6.6 sources:

```bash
python3 tools/test_native.py
python3 tools/test_adaptive_gateway.py --mbedtls <mbedtls-3.6.6>
python3 tools/test_client_gateway_compatibility.py --client-repo <esp32-modbus-energy> \
    --upstream-repo <Adaptive-LoRa> --mbedtls <mbedtls-3.6.6>
```

## Using the Adaptive Gateway

1. Generate matching Gateway and Client credentials with upstream `tools/secure_provision.py` (schema 3, AL08, workload `application`, payload ceiling 32, the reviewed frequency/power/regional profile).
2. Flash `heltec_v3_adaptive`, connect to the gateway AP (password and access code are printed on the Serial Monitor at 115200 baud), open **Provisioning**, paste `gateway-<id>.csv`, select **Verify and save**, then **Reboot gateway**.
3. Install `client-<id>.csv` through the Client dashboard and select the Adaptive-LoRa stack there; reboot the Client.
4. Watch **Connected clients** and **Received data**. Export with **Download CSV** and mark the records as exported so the outbox can reuse their slots.

## Limits that matter

- One shared half-duplex LoRa channel. The Adaptive scheduler coordinates the Clients it hears, but it is not proof of physical capacity; multi-Client RF performance is unmeasured.
- A new durable record is acknowledged on the Client's next turn (refuse-until-verified, then DUPLICATE). The first attempt is reported to the Client as MISSING by design.
- The outbox holds 2048 durable records. Records that were never exported are not overwritten; new durable records are refused until you export, and the Client keeps them.
- The 915 MHz default is a software setting, **not** permission to transmit at the installation site.
- Firmware builds and host simulations are software evidence only. See [the engineering record](docs/engineering/LORA_GATEWAY_EXPERIMENTAL_V0_1_0.md) for the bench commissioning procedure.

[README Bahasa Indonesia](README.id.md) · [License](LICENSE)
