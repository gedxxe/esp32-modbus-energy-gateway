# ESP32 Modbus Energy — LoRa Gateway

<a id="fig-system-overview"></a>

![Fig. 1. From the meter to the website](docs/assets/system-overview.svg)

Firmware for a **Heltec WiFi LoRa 32 V3.4** (ESP32-S3, onboard SX1262, 902–928 MHz) gateway that receives power-meter and gas flow-meter data from the separate [Energy Station Client firmware](https://github.com/gedxxe/esp32-modbus-energy), which runs on the same Heltec board.

The Gateway serves its dashboard on a **local Wi-Fi access point**. Adaptive builds can join a 2.4 GHz Wi-Fi network as a station and forward authorized Client records to the HTTPS Gateway API endpoint in the downloaded Gateway credential. The durable outbox and CSV download remain available offline.

## Two radio stacks, one owner per image

| Build environment | Radio protocol | Status |
| --- | --- | --- |
| `heltec_v3` (default) | Energy Station wire v1 (HMAC, POLL/TELEMETRY, checkpoints) | Previous gateway behaviour, retargeted from ESP32-C3 to Heltec V3.4 |
| `heltec_v3_adaptive` | Adaptive-LoRa 0.3.0-alpha.1 wire v7, schedule 4, **FRESHNESS** scheduler | LoraExperimental v0.2.0, matches the v0.2.0 Client |
| `heltec_v3_adaptive_rotation` | Same wire v7 stack, **ROTATION** scheduler | Control build for scheduler comparison |

The Adaptive Gateway authenticates every Beacon/Request/Grant/DATA/ACK exchange (AES-CCM, P-256 signatures, AL08 profile-bound credentials), supports one Client (point-to-point) or up to 128 registered Clients (point-to-multipoint), decodes the Client's own 17/25/29/32-byte application records, and only acknowledges a durable power checkpoint or gas hourly record after it was written and read back from flash. The dashboard shows which Clients are connected, the data received with Client capture time (WIB) and gateway reception age, and a flow-meter gauge with the same geometry as the Client firmware.

```text
Power meter / gas flow meter → Modbus RTU → Heltec V3.4 Client (Energy Station)
      → encrypted Adaptive-LoRa wire v7 (or wire v1) → Heltec V3.4 Gateway
      → durable outbox + local dashboard (AP 192.168.4.1) → CSV export / HTTPS ingest
```

[Adaptive v0.2.0 engineering guide](docs/engineering/LORA_GATEWAY_EXPERIMENTAL_V0_2_0.md) · [Hardware](docs/HARDWARE.md) · [Wire v1 protocol](docs/NODE_COMPATIBILITY.md) · [Firmware design](docs/ARCHITECTURE.md) · [Memory map](docs/MEMORY.md)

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

1. Open the [USB flasher](https://gedxxe.github.io/esp32-modbus-energy-gateway/) in desktop Chrome or Edge. Flash the Gateway, then flash each Client with the Client image.
2. Join the Gateway's local Wi-Fi access point (open on first setup) and open the dashboard URL shown in the serial boot output. Under **Provisioning → Gateway access**, set a permanent Wi-Fi password and access code. Under **Provisioning**, choose **Create network**, select the site's RF profile and capacity, then **Add Client** and download its file. Reboot the Gateway to activate the network.
3. In the Client dashboard's LoRa panel, upload that file, select Adaptive-LoRa, save and reboot. Delete the downloaded file. Leave both boards powered while they wait for airtime. On a new Indonesian-profile network, allow about 61 minutes after the last board boots, or use "Skip wait" on each dashboard if that radio has not transmitted during the last hour. A reboot resumes the remaining wait instead of restarting it.

To pair another Client later, use **Add Client** again. See the [commissioning guide](docs/engineering/LORA_GATEWAY_EXPERIMENTAL_V0_1_0.md#12-browser-flash-and-pairing) for the local flasher and Advanced CSV workflows.

To enable website forwarding, upload the downloaded `gateway_credentials.json` under **Website**. For WPA2-Personal, enter the SSID and passphrase under **Website → Factory Wi-Fi**. For WPA2-Enterprise with PEAP/MSCHAPv2, use the `wifi-enterprise` serial command and enter the network name at the SSID prompt.

The HTTPS endpoint uses the built-in public CA bundle by default. For a privately signed endpoint, install the long-lived private root CA with `website-ca` and let the server present its short-lived leaf certificate. After the first sync, choose an available website card in **Provisioning** when you add a Client, or bind a previously paired Client. See [Adaptive Gateway uplink commissioning](docs/COMMISSIONING.md#adaptive-gateway-uplink).

## Limits that matter

- One shared half-duplex LoRa channel. The Adaptive scheduler coordinates the Clients it hears, but it is not proof of physical capacity; multi-Client RF performance is unmeasured.
- A new durable record is acknowledged on the Client's next turn (refuse-until-verified, then DUPLICATE). The first attempt is reported to the Client as MISSING by design.
- The outbox holds 2048 durable records. A full outbox leaves new durable records on the Client. With website credentials installed, verified website acceptance releases slots. A Gateway used exclusively offline can release slots after CSV export.
- The 915 MHz default is a software setting, **not** permission to transmit at the installation site.
- Firmware builds and host simulations are software evidence only. See [the engineering record](docs/engineering/LORA_GATEWAY_EXPERIMENTAL_V0_1_0.md) for the bench commissioning procedure.

[README Bahasa Indonesia](README.id.md) · [License](LICENSE)
