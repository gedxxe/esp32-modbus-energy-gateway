![PlatformIO](assets/badges/platformio.svg) ![C++17](assets/badges/cplusplus.svg) ![RadioLib](assets/badges/radiolib.svg)

# Gateway verification and reproducible evidence

[← README](../README.md) · [PlatformIO](PLATFORMIO_VSCODE.md) · [Collision control](COLLISION_CONTROL.md) · [Flash safety](COMMISSIONING.md)

**The new gateway project root is `firmware/`**, containing `platformio.ini`, `src/`, `include/` and `partitions.csv`. The companion ESP32-S3 node follows the same PlatformIO convention but has a different board. GitHub Actions validates software against the revisions selected in CI, not physical RF performance or all newer client commits.

<details open>
<summary><b>Local reproducibility commands</b></summary>

```powershell
# From gateway Git repository root
python tools/security_audit.py --history
python tools/check_compatibility.py
python tools/check_wiring.py
python tools/test_native.py

cd dashboard
npm ci
npm run build
npm test
cd ..

python -m platformio run --project-dir firmware -e heltec_v3
python -m platformio run --project-dir firmware -e heltec_v3 -t buildfs
python tools/check_flash_layout.py
python tools/package.py
python tools/package.py --verify
```

For VS Code, open **`firmware/`** and click **PROJECT TASKS → heltec_v3 → Build** instead. The `firmware/include/web/assets.h` bundle must match the React generator. `tools/pio_flash_guard.py` protects the 0xE000 sequence journal from the ESP32-C3 factory boot image. A routine upgrade must not overwrite the LittleFS archives.

</details>

<details>
<summary><b>Regression coverage and package checks</b></summary>

The native tests compile the **gateway firmware's** codec/HMAC, per-node replay and session validation, archived day reconstruction and CRC, scheduler fairness/ACK reserve, CAD deferral policy, downlink sequence reservations across power cycles, queue capacity and four-node identity separation. The independent public wire vector is cross-checked against Python SHA256. The dashboard tests verify authentication, missing/stale kWh semantics and embedded gzip parity. CI also parses generated SVG images, wiring netlists and PlatformIO package versions.

The current gateway firmware is compiled for **`heltec_wifi_lora_32_V3`** using pinned pioarduino **55.03.311**, RadioLib **7.8.1**, ArduinoJson **7.3.1**. After the build, the actual partition/image map and source+flash ZIP SHA256 are checked. The ZIP intentionally excludes ELF debugging data. See [CI workflow](../.github/workflows/ci.yml) and [GitHub Actions](https://github.com/gedxxe/esp32-modbus-energy-gateway/actions) for the **exact commit's** results.

</details>

<details>
<summary><b>Measured on a bench board, 2026-12-23</b></summary>

One Heltec V3.4 on a desk, image built from `75e559e` (v0.3.1), 26 minutes, values from the serial output. The numbers refer to the [board checks](BOARD_CHECKS.md).

| Check | Measured | Result |
|---|---|---|
| Update of the application only, from v0.3.0 | 802.1X profile, certificate, LoRa network and outbox kept; no restart | Passed |
| 29, idle heap with 802.1X | 80,096 bytes free, largest block 31,732 | Passed; the limits are 50,176 and 17,396 |
| Lowest free heap | 42,552 bytes, in a sync | Recorded; v0.3.0 on this board: 27,716 |
| Stack never used | radio 5,980; storage 2,004; website 3,780; web server 8,036; main loop 5,036 bytes | Recorded |
| 32, records leave | The Gateway reported `sync_error`; the serial output of this image does not give the reason | **Not proven** |

The image of the last commit, `c2beb7f`, ran for four minutes on the same board, with the stored data of the first run and without a Client. It started once, opened the outbox without a storage error and logged in with 802.1X and the saved certificate. The heap was 79,720 to 80,004 bytes free with a largest block of 31,732, and 42,460 bytes at the lowest. Unused stack: radio 6,036; storage 1,996; website 3,780; web server 8,028; main loop 5,036 bytes. The website answered 503, because the Gateway route is not switched on there.

These runs say nothing about uploads, a Modbus meter, radio range or 24 hours of operation. The [memory map](MEMORY.md#measured-on-a-bench-board) compares the heap with the calculated values.

</details>

<details>
<summary><b>Unverified physical conditions</b></summary>

**Still awaiting actual radios:** Heltec V3.4 gateway/Client electrical supply and antenna checks, RF switch and oscillator confirmation, four-node PTMP throughput under real interference, CAD outcomes, gateway ACK latency, archive durability after sudden power loss, Modbus readings at real meters, and installation-range evidence with walls. Software-only tests must not be cited as physical collision-free or industrial-grade acceptance.

</details>

## Client revision checked

The gateway workflow checks out client `a0e48ba9c1756e655318168d01ffaed10c151ec7` and historical `737cfff590c0cbea33895df17c3e3ffc06449e15`. As of 2026-11-10 the inspected client `main` HEAD is `ade92292bf945a92c297b1542b944b7ed3cd7ee2`. The successful gateway CI run does not verify this newer client revision.
