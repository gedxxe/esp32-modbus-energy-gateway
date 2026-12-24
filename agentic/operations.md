# Operations

How to build, flash, test and release. Rules are in [AGENTS.md](../AGENTS.md), steps for operators in the [manual](../docs/MANUAL.md). Commands run in a **computer terminal** in the root of the repository, unless a step names another place.

## Build

Needs Python 3.11 or later, Node.js 22 and PlatformIO Core 6.1.19. The versions of the libraries are in `firmware/platformio.ini`.

1. Build the dashboard first, because the firmware contains it: `npm ci && npm run build` in `dashboard/`.
2. Build one image: `python -m platformio run --project-dir firmware -e heltec_v3_adaptive`.
3. Check the flash layout: `python tools/check_flash_layout.py heltec_v3_adaptive`.

Name the image with `-e` every time. The default is `heltec_v3`, which is wire v1. The first Adaptive build also compiles the SDK and takes much longer. Run one build at a time in one PlatformIO home. The Client refuses to share that home, so set `PLATFORMIO_CORE_DIR` to another folder for its build.

## Flash

Only with the owner's approval for a unit in use. Read the [guardrails](guardrails.md#boards) first.

1. List the ports with `python -m platformio device list`. Confirm with the person at the board which port is the Gateway. Client and Gateway are the same board.
2. Keep the old image. Save the output of `status` and `heap`. Opening the port for this restarts the board.
3. Upload with the command below. It writes the bootloader, the partition table and the application. Settings and stored records stay. **Never add `-t erase` or `-t uploadfs`: they delete the stored records.**

   `python -m platformio run --project-dir firmware -e heltec_v3_adaptive -t upload --upload-port <port>`

4. In the **Serial Monitor input**, enter `status`. Check `firmware=` and `storage_online=1`. The line `Durable outbox online` is only in the event log of the dashboard, not in the serial output.
5. Do the [board checks](../docs/MANUAL.md#9-checks-on-a-board).

## Serial

The speed is 115200 baud. `python tools/serial_watch.py <port>` records the output and keeps DTR and RTS released. Opening a port restarts the board once.

In the **Serial Monitor input**, `help` lists the commands of the image. `status` and `heap` only read. Commands such as `website-credentials`, `website-wifi` and `wifi-enterprise` take secrets: the operator types them, never an agent, and their input never goes into a log. Logs stay out of Git.

## Tests that need WSL or Linux

`test_adaptive_gateway.py` and `test_client_gateway_compatibility.py` need g++ 9 or later and the Mbed TLS 3.6.6 sources. The second also needs the Python package `cryptography`.

1. Clone Mbed TLS at tag `mbedtls-3.6.6` and set `ADAPTIVE_LORA_MBEDTLS_DIR` to that folder.
2. Clone the Client and Adaptive-LoRa repositories with their full history. The tests read the commits that `tools/check_vendor.py` pins.
3. In the **WSL terminal**, run `python3 tools/test_adaptive_gateway.py`.
4. Run `python3 tools/test_client_gateway_compatibility.py --wizard --client-repo <dir> --upstream-repo <dir>`.

`test_native.py` also runs on Windows with MinGW. Its option `--sanitizers` needs Linux.

## CI

`.github/workflows/ci.yml` has two jobs:

- `quality-gate`: whitespace, layout, generated documents, document check, privacy audit, compatibility, native tests with sanitizers.
- `source-and-firmware`: the current and the legacy node, vendored code, Adaptive tests with both schedulers, dashboard, the three images, SDK options, stacks, memory comparison, flash layout and the release package.

The artifact `adaptive-memory-map` has the ELF and map file of the FRESHNESS build. `python tools/memory_docs.py measure <elf> <map>` writes their values into `docs/memory/measured.json`. Never commit the two files. The stack check needs a build with `MIDEA_STACK_AUDIT=1`.

## Release

1. Set the version in `firmware/include/adaptive/website_contract.h`, `flasher/gateway.json` and `flasher/index.html`. They must be equal.
2. Update [CHANGELOG.md](../CHANGELOG.md) and the [current state](current-state.md).
3. Wait until CI passed on the exact commit, and do the first hour of the board checks on a bench unit.
4. The coordinator merges the audited commit, tags the branch `LoraExperimentalvX.Y.Z` and deletes it.

`python tools/package.py` makes a package with the source and separate flash images, and `--verify` checks it. It packs `heltec_v3` unless the environment variable `GATEWAY_RELEASE_ENV` names another image. The LittleFS image in it is for a first installation only: on a unit in use it deletes the stored records.

## Browser flasher

The page runs only scripts of its own site. `flasher/esp-web-tools/` is the folder `dist/web` of the npm package `esp-web-tools`, unchanged, with its hashes in `SHA256SUMS`. `python tools/make_flasher_site.py --check` compares them. For another version, compare the package with its integrity value on npm, replace all files, and write the list again.

`new_install_prompt_erase` must be `true` in both manifests. Without it ESP Web Tools erases the whole flash and does not ask. The same check refuses another value.

For another Client, copy its headers into `StationContract` with `provenance.json`, and change `CLIENT_COMMIT` and `CLIENT_VERSION` in `tools/check_vendor.py`. The checks name the other places. The commit must stay reachable from a branch or tag of the Client repository, because CI clones it.

`.github/workflows/flasher-pages.yml` starts when CI ended on a push to `main`. It publishes only if CI passed, and only if `firmware/`, `dashboard/`, `flasher/` or its own tools changed since the last commit that passed CI. It checks out exactly the commit that CI tested. It builds the FRESHNESS Gateway and the Client pinned in `tools/check_vendor.py`, and publishes both on GitHub Pages. A merge of such a change therefore publishes an image. A start by hand on `main` publishes the commit only if CI passed on it. On another branch it only builds. Afterwards read the result of the workflow and the version on the page. To go back, revert the commit through a pull request.
