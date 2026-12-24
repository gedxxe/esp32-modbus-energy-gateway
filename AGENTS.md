# Working on this repository

For every agent and maintainer: the rules for any change, the map of the code and the way to work. Details are in the documents under [Which document to read](#which-document-to-read).

## What the project is

Firmware for the LoRa Gateway of Midea Engineering. The Gateway receives power and gas records from Energy Station Clients over LoRa, stores them in flash and forwards them to the website over HTTPS. It serves a local dashboard on its own Wi-Fi access point. The data is for monitoring only.

The board is the Heltec WiFi LoRa 32 V3.4 (ESP32-S3FN8, 8 MB flash, SX1262 on the board), the same board as the Client. Each image contains one radio stack:

- `heltec_v3`: Energy Station wire v1.
- `heltec_v3_adaptive`: Adaptive-LoRa wire v7 with the FRESHNESS scheduler. The browser flasher publishes this image.
- `heltec_v3_adaptive_rotation`: the same with the ROTATION scheduler.

Two more images are for a bench only: `heltec_v3_wifi_scan` and `heltec_v3_adaptive_stress`. Never install them in a factory.

## Binding rules

A new instruction of the owner wins over this file and [agentic/decisions.md](agentic/decisions.md). Then update them. Codes such as `D1` are rules in that file.

### Radio

- One task owns the SPI bus and the SX1262. An interrupt handler only signals work.
- HTTP handlers never touch the radio or the flash. They put bounded commands in a queue and read a published snapshot.
- A radio ACK goes before any optional request.
- Keep duplicate suppression, replay validation, a separate HMAC key for each node, the shared airtime budget and the full match of request and answer.
- Never transmit without airtime budget. Never shorten the first wait except by the attestation of the operator (`R6`).
- Energy Station v1 defines the packet format, byte order, authentication tag and telemetry contents. Do not add fields or commands to frames that the protocol does not document.
- The Client repository is a protocol peer with its own versions. A change of the shared protocol needs regression tests in both repositories. The firmware version is independent of the protocol version.

### Acknowledgement and durability

- The Adaptive images acknowledge a durable record (power checkpoint or gas hour) only after the storage owner wrote it and read it back (`D1`). In wire v1 an ACK does not promise storage.
- Reserve POLL sequence numbers in flash before transmission. Validate a checkpoint archive before you commit it.
- Never overwrite a stored record that was not sent. Never format a file system that holds data (`D4`).
- One record or one node never stops the others. Give up a record only when the website refused exactly this record while it accepts others (`F2`).

### Measured values

- An accepted packet, a decoded telemetry message, a fresh sample and the last valid kWh reading are four different things. Keep them apart in code and on the dashboard.
- Missing or invalid energy never becomes zero.
- The node scales the Modbus values. The Gateway never applies PT or CT.
- A manual refresh or a poll never invents a reading. It never replaces the last valid reading with a packet whose energy-valid flag is clear.

### Memory

- Ask `HeapAdmission` before a website exchange, an enterprise Wi-Fi login, pairing or a provisioning file. They share one turn. Add no other large temporary allocation without it.
- Build a heap limit from named parts. State the source of each part: measured on a board, measured on a computer, source code or estimate. Never write a bare number.
- A refusal for low memory is not a network failure. It keeps the record and always sets a next attempt.
- The SDK adds the lowest free heap of separate areas. That sum is a lower bound, not a measurement of the worst case.
- After a change of static data, stacks or queues, update `docs/memory/budget.json` and `docs/memory/measured.json`. CI compares them with the sources and the build.

### Vendored code

- `firmware/lib/AdaptiveLoRa` and `firmware/lib/StationContract` are copies, byte for byte. Never patch them. The only permitted patch is `V2`.
- `docs/engineering/WEBSITE_CONTRACT_V0_2_0.md` has the same bytes in the Client, Gateway and website repositories. Never change it in one alone.

### Security

- The repository is public. Put no personal path, login name, Wi-Fi password, access code, private key, internal network address, MAC address, installation detail, meter secret, reading or device dump into code, tests, comments, documents or packages. Examples use `192.0.2.x` and `example.invalid`.
- Test keys are public vectors and are marked as such. Never use the public test key in an installation.
- Do not open `*.local.h`, `gateway_credentials.json`, `.private/` or a serial log. Do not print or log a secret.
- Do not commit ELF files, debug symbols or temporary files. A new commit does not remove data that an earlier commit exposed. Report it to the owner.
- TLS always verifies the server (`F6`).

### Dashboard

- It works without internet: no CDN, no remote font, logo in the bundle.
- Write conventional technical English or natural Indonesian, no marketing. Label local data, times, the request state of each node, errors and safety limits.

### Hardware

- Fit an antenna or a 50 ohm load before you power a board that can transmit.
- Opening a serial port restarts the board. Confirm which board is behind a port: the Client looks the same.
- Never erase the flash, run `uploadfs` or write a combined factory image on an installed unit. This deletes records and keys.
- Do not restart a unit whose enterprise login is `locked`. Each restart allows three more wrong logins, which can lock the account of an employee.
- Host tests, CI builds and browser simulations are software evidence. They do not prove the behaviour of a board. Test an image on a bench unit before it replaces a unit in the field.
- A deployment needs tests with the real SX1262 and antenna, matched POLL and TELEMETRY, a real Modbus meter, brownout and reboot, and several nodes in the target factory.

### Needs the owner's approval, each time

- Open the serial port of a unit in the field, or flash, erase or restart it.
- A change of the wire format, the website contract, a vendored version or the partition table.
- A change of frequency range, transmit power or airtime rule.
- Deletion of stored records, or `website-discard` on a unit in use.
- A new runtime dependency, or a licence change.

Only the coordinator merges, after an audit and with every check green on that exact commit. A merge that changes firmware, dashboard or flasher files publishes the image in the browser flasher as soon as CI passed on the commit in `main`. After the merge the branch becomes a tag and is deleted.

Never force push, rewrite `main`, move a tag, weaken a check, or delete a branch, tag or folder that you did not create.

## Repository map

The PlatformIO project is `firmware/`. Open that folder in VS Code, not the root of the repository. Do not add a `platformio.ini` in the root and do not point `src_dir` at the whole tree.

- `firmware/platformio.ini`, `partitions.csv`, `sdkconfig.adaptive.ini`: images, flash layout, SDK options of the Adaptive images.
- `firmware/src/main.cpp`: start. `src/app/`: runtime, storage task and OLED. `src/diagnostics/`: Wi-Fi scan image.
- `firmware/src/adaptive/` and `include/adaptive/`: Adaptive runtime, record sink, outbox, pairing, website uplink, heap admission, enterprise Wi-Fi, serial commands.
- `firmware/src/radio/`, `core/`, `storage/`: wire-v1 radio service, protocol, scheduler, archives and sequences.
- `firmware/src/web/`: HTTP server. `include/web/assets.h` is generated from `dashboard/`.
- `firmware/lib/`: vendored code, with its origin in `provenance.json`.
- `dashboard/`: React source, build and tests. `flasher/`: page and versions of the browser flasher.
- `tests/`: C++ host tests. `tools/`: checks, tests, builds and figures.
- `docs/`: manual, reference, website contract, wiring table and memory data. `docs/assets/` holds generated figures.
- `agentic/`: decisions, operations, guardrails and current state.

## How to work

1. Read this file, the section of your area in [decisions](agentic/decisions.md) and the [guardrails](agentic/guardrails.md).
2. Work on your own branch. Look at `git status` first and leave the changes of others alone.
3. Find the present behaviour in the code. When a document disagrees with the code, the code is right. Correct the document.
4. Write a test that fails without your change. Then make the smallest change.
5. Run the checks of your area from the table below.
6. Update the documents and figures. Generated parts change through `python tools/generate_docs.py`, never by hand.
7. Read the whole diff. Then commit with a plain message.
8. Report what you changed, what you ran with its result, and what you did not check.

## Commands

Run them in a **computer terminal** in the root of the repository. The times are estimates for a normal laptop. [Operations](agentic/operations.md) has builds, flashing, WSL and releases.

| Command | Time | Expected result |
| --- | --- | --- |
| `python tools/test_native.py` | 10 s | `PASS`. Host tests of wire v1 and storage. |
| `python3 tools/test_adaptive_gateway.py` | minutes | All tests pass for both schedulers. Needs WSL or Linux, and [Mbed TLS](agentic/operations.md#tests-that-need-wsl-or-linux). |
| `python3 tools/test_client_gateway_compatibility.py --wizard --client-repo <dir> --upstream-repo <dir>` | minutes | As above. |
| `npm ci && npm run build && npm test` in `dashboard/` | 1 minute | Tests pass. `assets.h` changes only with the source. |
| `python -m platformio run --project-dir firmware -e <image>` | minutes, longer the first time | `SUCCESS`. Build the dashboard first. |
| `python tools/check_vendor.py --self-test` | seconds | Every vendored file matches. |
| `python tools/generate_docs.py` | seconds | Figures and memory chapter are written. |
| `python tools/check_docs.py` | seconds | `PASS`. Links, files, figures and versions. |
| `python tools/check_wiring.py` | seconds | Pins agree in code, table and figure. |
| `python tools/security_audit.py` | seconds | No finding. `--self-test` checks the patterns with synthetic values. |

Compile the host tests with a current GCC before you push. An older compiler accepts code that CI rejects.

## Definition of done

- The task is solved and nothing outside it changed.
- Changed behaviour has a test that fails without the change. No test or check became weaker.
- The checks of the area pass, and CI passed on the exact commit.
- The images build when firmware changed, and the memory data is up to date.
- Documents and figures match the code. The diff has no secret, reading, site detail or temporary file.
- The report separates software evidence from hardware evidence and names what was not checked.

## Which document to read

- [README.md](README.md): what the Gateway is and how to start.
- [docs/MANUAL.md](docs/MANUAL.md): wiring, flashing, pairing, website connection, operation, recovery and board checks.
- [docs/REFERENCE.md](docs/REFERENCE.md): tasks, radio, record delivery, wire v1, memory, radio rules, dependencies and evidence. Read it before you change one of these.
- [docs/engineering/WEBSITE_CONTRACT_V0_2_0.md](docs/engineering/WEBSITE_CONTRACT_V0_2_0.md): before any change of a message to the website.
- [agentic/decisions.md](agentic/decisions.md): before you change or question a rule.
- [agentic/operations.md](agentic/operations.md): before a build, flash, serial session or release.
- [agentic/guardrails.md](agentic/guardrails.md): before you go near a board or stored records.
- [agentic/current-state.md](agentic/current-state.md): at the start of a session.
- [agentic/figure-style.md](agentic/figure-style.md): before you draw or change a figure.
- [CHANGELOG.md](CHANGELOG.md): when something changed, or to prepare a release.
