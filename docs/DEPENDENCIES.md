<p align="left"><img src="assets/midea-brand.svg" alt="Midea" width="185" /></p>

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

Build the dashboard with `npm ci && npm run build` in `dashboard/`. From the repository root, run the two Adaptive builds and their configuration checks in sequence.

```sh
python -m platformio run --project-dir firmware -e heltec_v3_adaptive
python -m platformio run --project-dir firmware -e heltec_v3_adaptive_rotation
python tools/check_sdkconfig.py heltec_v3_adaptive
python tools/check_sdkconfig.py heltec_v3_adaptive_rotation
```

Pioarduino takes the prebuilt ESP32-S3 configuration as its starting point and rebuilds the SDK libraries with `firmware/sdkconfig.adaptive.ini`. The fragment retains the generic SDK's flash-size and PSRAM settings against pioarduino's board overrides. The board manifest and `firmware/partitions.csv` set the actual 8 MB Heltec image and partition layout. Wire v1 uses the prebuilt core. The Adaptive stress image inherits the same configuration as FRESHNESS.

For a checkout path with spaces, the build hook generates a small project beside the PlatformIO packages and runs the hybrid SDK pass there. The generated project uses the Gateway board settings, partition CSV and SDK fragment. The original PlatformIO invocation then compiles the Gateway sources and writes artifacts to the original build directory. The PlatformIO packages directory needs a physical path without spaces for this SDK pass.

The checker reads the SDK identified by the linked mbedTLS archive and compares its generated `sdkconfig` with `sdkconfig.orig`. The TLS changes enable asymmetric records and select 16,384-byte RX and 4,096-byte TX content limits. Kconfig removes the symmetric size setting. Wi-Fi, Bluetooth, lwIP, FreeRTOS, flash, and partition settings match the prebuilt configuration. The hybrid dummy project omits optional Matter, camera, video, TinyUSB, OpenThread RCP update, ESP-NN, serial flasher, and lib-builder menus. The hybrid component set adds defaults for speech recognition, image conversion, Modbus, RainMaker, mDNS and a disabled LittleFS raw API. The checker permits those additions or omissions and rejects changes to settings present in both configurations outside the TLS budget.

CI retains the rebuilt libraries and `firmware/sdkconfig.defaults` together. The cache key includes the platform URL in `firmware/platformio.ini` and the SDK fragment. CI uses a separate PlatformIO core directory for wire v1 because switching between prebuilt and hybrid builds in one package directory triggers pioarduino's framework reinstall. On a cache miss, ESP-IDF resolves managed components again, and the SDK checker reports configuration drift outside the audited exceptions. Keep generated SDK files and managed components out of commits.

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
