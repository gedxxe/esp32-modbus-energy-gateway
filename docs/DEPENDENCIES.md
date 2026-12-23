![PlatformIO](assets/badges/platformio.svg) ![Protocol](assets/badges/protocol.svg) ![Board](assets/badges/board.svg)

# Reproducible dependency baseline

| Component | Pin | Role / license |
|---|---|---|
| PlatformIO Core | 6.1.19 (build host) | Build orchestration |
| pioarduino espressif32 | 55.03.311 release URL | Heltec V3.4 (ESP32-S3) board/SDK integration |
| Arduino-ESP32 | 3.3.11 (platform pin) | Framework, LGPL-2.1-or-later |
| ESP-IDF | 5.5.5 (framework libs baseline) | ESP runtime, Apache-2.0 |
| Xtensa GCC | esp-14.2.0_20260121 | ESP32-S3 compiler, GPL with runtime exception |
| RadioLib | 7.8.1 | Matches node dependency; MIT |
| ArduinoJson | 7.3.1 | Bounded API JSON; MIT |
| React / React DOM | 18.3.1 | Local dashboard; MIT |
| esbuild | 0.25.12 | Bundle/minify, build host only; MIT |
| jsdom | 26.1.0 | Production-bundle regression, host only; MIT |

`dashboard/package-lock.json` captures all transitive UI packages/integrity hashes. `firmware/platformio.ini` pins platform URL and radio/JSON versions. Do not replace RadioLib without rerunning vector, scheduler airtime and RF compatibility checks. No RTOS library is added: use ESP32's supplied FreeRTOS with bounded queues and unpinned tasks.

No node_modules, `.pio`, toolchain archives, reference cache, production credentials or development Python tools are included in the release source package. `firmware/include/web/assets.h` is a generated, local compressed asset; it embeds React's retained notices and no test fixture. A production firmware build does not serve `dashboard/preview.mjs` or test data.

The CI workflow provides current build and native-test evidence. Compiled release files are generated artifacts and are intentionally excluded from Git; do not treat an old release manifest as evidence for a newer source commit. Runtime heap/stack watermarks, flash power-fail behavior and RF performance need the hardware acceptance procedure.

## TLS buffers and custom sdkconfig

The Adaptive uplink uses the ESP-IDF HTTPS client and its public CA bundle. For a server signed by a private CA, provision the long-lived root via `website-ca`. The serving platform and database are deployment choices as long as the HTTPS endpoint in the downloaded credential implements the Gateway API. See [uplink commissioning](COMMISSIONING.md#adaptive-gateway-uplink).

Build the dashboard with `npm ci && npm run build` in `dashboard/`. From the repository root, run the two Adaptive builds and their configuration checks in sequence.

```sh
python -m platformio run --project-dir firmware -e heltec_v3_adaptive
python -m platformio run --project-dir firmware -e heltec_v3_adaptive_rotation
python tools/check_sdkconfig.py heltec_v3_adaptive
python tools/check_sdkconfig.py heltec_v3_adaptive_rotation
```

The Adaptive Gateway and Energy Station Client share the Kconfig block in `firmware/sdkconfig.adaptive.ini`. The block sets the 8 MB Heltec's memory options and enables certificate date checks. The Gateway keeps its own `firmware/partitions.csv` and factory application offset. Wire v1 uses the prebuilt core. The Adaptive stress image inherits the same SDK settings as FRESHNESS.

The build hook reuses the Client's SDK when the saved configuration and four-file provenance match the installed package. A standalone Gateway build can prepare the SDK in a small staging project beside the PlatformIO packages. The PlatformIO invocation still compiles the Gateway sources and writes artifacts to its own build directory. The staging path must be free of spaces.

The checker compares the linked SDK's effective Kconfig and compiled header with the prebuilt defaults and the approved shared overrides. It verifies asymmetric limits of 16,384 bytes RX and 4,096 bytes TX, the dynamic mbedTLS linker wrappers, and the four provenance files used by the Client. The SDK also caps dynamic Wi-Fi RX buffers at 12, disables A-MPDU aggregation and uses a 2,872-byte default TCP send buffer.

CI retains the rebuilt libraries and the small SDK configuration files. The cache key includes the platform URL in `firmware/platformio.ini` and the SDK fragment. CI uses the existing separate package cache for wire v1 because switching between prebuilt and hybrid builds in one package directory triggers pioarduino's framework reinstall. On a cache miss, ESP-IDF resolves managed components again. Keep generated SDK files and managed components out of commits.

## Release hygiene (gateway Heltec V3.4)

The gateway release generator now packages tracked source and verified flash images, including VS Code project settings and the PlatformIO root configuration. It excludes `.elf` debugger output, which can contain build-machine paths, and reports actual SHA256 hashes instead of old hardcoded software test counts. The pinned upstream node package contract is documented in `docs/upstream-package-lock.json`. CI rechecks this record, source and wiring diagrams, native tests, React bundle parity, ESP32-C3 firmware build, filesystem size and flash partitions. Packaging does not flash or modify any hardware.

<details><summary><b>Version alignment overview</b></summary>

| Gateway target | Heltec WiFi LoRa 32 V3.4, standard `firmware/src` + `include`; vendored `firmware/lib/AdaptiveLoRa` (c95ee94) and `firmware/lib/StationContract` (Client 6a9ad29) |
| --- | --- |
| Meter node target | ESP32-S3-DevKitC-1, separate firmware binary |
| Shared platform | pioarduino 55.03.311 |
| Shared radio | RadioLib 7.8.1 · SX1262 · LoRa v1 |
| Shared JSON | ArduinoJson 7.3.1 |
| RF defaults | 915 MHz, BW125, SF7, 14 dBm configured TX |

</details>
