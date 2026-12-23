![Heltec V3.4](assets/badges/board.svg) ![LoRa](assets/badges/protocol.svg) ![RadioLib](assets/badges/radiolib.svg)


# Gateway setup and recovery

<a href="assets/wiring-heltec-v3.svg"><img src="assets/wiring-heltec-v3.svg" width="100%" alt="Heltec V3.4 onboard SX1262 nets" /></a>

<details open><summary><b>Build and provisioning checklist</b></summary>

These are setup and test instructions; the physical tests have not been recorded as completed. See [WORK_STATUS.md](../WORK_STATUS.md). Test one node first, then multiple nodes. Keep configuration IDs and keys in secure local records, not in shared logs.

## Build and first-time setup

Use Python 3, PlatformIO Core 6.1.19, Node.js 22 and npm. Open `firmware/` in VS Code; pinned versions are in `firmware/platformio.ini` and `dashboard/package-lock.json`. The target is the Heltec WiFi LoRa 32 V3.4 (ESP32-S3, 8 MB flash, onboard SX1262). Commands below are **host terminal INPUT**, from the gateway root unless stated otherwise:

```powershell
python -m platformio run --project-dir firmware -e heltec_v3
python -m platformio run --project-dir firmware -e heltec_v3 -t buildfs
python tools/test_native.py
```

Dashboard **host terminal INPUT**, from `dashboard/`:

```powershell
npm ci
npm run build
npm test
```

The generated `firmware/include/web/assets.h` is included so a firmware build does not need npm. After editing UI source, rebuild it **before** compiling firmware. For a first empty device only, upload the filesystem image with `python -m platformio run --project-dir firmware -e heltec_v3 -t uploadfs --upload-port COMx`. **This replaces all archive files. Never use uploadfs as a routine firmware update.** Upload application with `python -m platformio run --project-dir firmware -e heltec_v3 -t upload --upload-port COMx` and inspect the current partition layout first. Any newly generated release manifest must reflect the exact current build; verify with `python tools/package.py --verify` after packaging. Do not rely on deleted legacy release artifacts.

Do not flash automatically to an unidentified COM device. Firmware/source packages contain no installation keys or credentials. Reusing an installation's still-running node sessions requires preserving `gw_nvs` sequence history. An all-flash erase is a recovery event, not a routine update.

Read the [PlatformIO / VS Code build guide](PLATFORMIO_VSCODE.md), [wiring reference](HARDWARE.md), and [medium-access design](COLLISION_CONTROL.md) before connecting the module.

![Gateway SX1262 wiring](assets/wiring-heltec-v3.svg)

</details>

## One node

1. With power removed, check actual board markings, all reference nets, supply, ground, antenna and module circuit against HARDWARE.md. Record the board/module revision and wiring differences. Do not enable TX until verified.
2. Open Serial Monitor at 115200. On boot, **OUTPUT** prints the AP SSID, boot-only AP password, URL and commissioning access code. Connect to that AP and enter the code in the login page. This is local HTTP on a trusted WPA2 AP. Neither code nor pairing key belongs in browser storage.
3. In **Node inventory → Add node**, set network 1, node 2, a name/location and a unique nonzero 32-byte hexadecimal key matching that node's local settings. The node generates/holds its key; gateway has no unauthenticated over-air enrollment. Stored keys cannot be read back. Enable the inventory entry and save. Wait for the visible save result and later applied revision.
4. In **Gateway & radio**, match the node PHY: 915 MHz, BW125, SF7, CR4/5, preamble8, logical sync18 by default. Verify deployment-appropriate settings on both ends. Set gateway1 and network1, enable radio, and save. These settings change the gateway only.
5. Distinguish `configured`, `initialized`, HELLO ACK sent, session confirmed, and fresh data. `initialized=true` only establishes driver/SPI initialization. Verify HELLO ACK, gateway live POLL with correlated telemetry, then current session and source/sample/receive ages. A candidate alone is not reachability proof.
6. Compare kWh with node display/export. The node has already applied engineering scaling. Keep Modbus slave ID, saved meter ID and immutable profile ID distinct from radio Node ID. Verify that an invalid update never becomes a numeric zero; an earlier valid kWh remains visible but is labelled stale with its age, while a node without any valid reading displays `—`.
7. Use **Request live** once, observe its new correlation and result; prefer normal periodic telemetry thereafter. Use **Request checkpoint** with a known WIB day, or 0 for node's active capture day. Confirm five normal fragments, interleaved telemetry handling, validated and then durable states. Export JSON in **Checkpoints** and compare all ten captures, immutable source profile/meter/ratios, times and kWh against node export.
8. Request a known missing day: v1 sends no fragments. Expected result is timeout/unavailable. Do not accept an empty successful archive. At slow PHYs, response deadlines can be several minutes.
9. Restart gateway while node remains on. Verify the same-session POLL sequence skips beyond its reserved block, no recorded HELLO promotes online state, and established data is replaced only after a fresh correlated response. Separately power-cycle/re-pair the node to verify a genuinely new node session.
10. Remove radio power only with safe bench handling; gateway must report driver error/recovery without reboot loops and keep AP/dashboard responsive. Reconnect, allow 30-second recovery, and recheck SPI, HELLO and session confirmation. Record supply measurements and driver codes rather than inferring damage from empty RX.

## Three nodes and capacity

Add node3 and node4 one at a time, each with its own key and commissioning notes. All can have Modbus slave1 on their separate local cables. Confirm source rows never mix, live POLL correlation cannot complete another node's transaction, and checkpoint retrieval from one node coexists with periodic telemetry from the others. Only one checkpoint transfer is allowed globally.

Record PHY, actual node intervals, gateway ACK/POLL airtime, retries/drops/timeouts, RSSI/SNR and the test duration. The dashboard's capacity interval is a calculation assumption; changing it does not change node firmware settings. Default calculated 41-byte ACK airtime is 87.296 ms, so three ACKs/minute consume about 0.43648% gateway TX before retry/HELLO/archive work. Increasing node count or SF requires a new calculation and measurement. Observe collisions and ACK gate backlog; extend intervals on nodes before increasing load further. There is no TDMA, mesh or multichannel reception.

Bench power interruptions must test config save, sequence reservation and archive commit separately. After each restart, check bank health and compare exported durable records. Native interrupted-write tests do not establish actual brownout behavior or zero data loss.

## Diagnostics inputs and support output

For a 2.4 GHz coverage check, the `heltec_v3_wifi_scan` diagnostic filters on the
SSID set by `GATEWAY_SCAN_SSID`. `Midea` is the tested example and compiled
default. Set that build flag to the target SSID before building the diagnostic
for another network. Upload the application to the identified gateway port,
open serial at 115200 baud and reset the board. The diagnostic performs three
passive scans and prints each matching
BSSID, channel, RSSI, numeric ESP-IDF authentication and pairwise cipher modes,
and the PMF capability and requirement advertised in the beacon. `pmf=unknown`
means the diagnostic could not read the flags. The diagnostic does not associate.
Restore the normal gateway application after the check.

### Adaptive Gateway uplink

The FRESHNESS and ROTATION images can join a site-selected 2.4 GHz WPA2-Personal
or WPA2-Enterprise network. For WPA2-Personal, enter the SSID and passphrase in
**Website → Factory Wi-Fi**. For WPA2-Enterprise with PEAP/MSCHAPv2, enter the
SSID at the `wifi-enterprise` prompt. Enterprise association requires a saved
profile, trusted RADIUS certificate material and a usable clock. The firmware
reads a legacy v1 enterprise profile without an SSID as `Midea`, the tested
example and upgrade default. Re-enter the profile to select another network.
The Personal settings also supply the PSK fallback. The Gateway keeps its local
access point up during either uplink.

Use a USB serial terminal at 115200 baud with local echo and logging disabled.
Enter `wifi-enterprise` and wait for each prompt before entering the SSID
(1 to 32 bytes, for example `CorpWiFi`), the identity, optional anonymous
identity, username, password, and optional RADIUS server domain. Paste the
RADIUS CA PEM and finish with a line containing only `.`.
Press Enter at the initial PEM prompt to save the profile pending a CA. Enter
`Ctrl+C` to cancel. Firmware echoes `*` for input characters. The PEM limit is
4,096 bytes, and each identity, username and password can use up to 128 bytes. Run
`wifi-enterprise-status` to confirm that storage readback reported `saved`. This
status shows whether the profile and CA are set, the username length, the
connection state, and the last failure reason and count. `wifi-enterprise-clear`
queues removal of the enterprise profile.

The RADIUS server may send only its own certificate, without the issuing CA.
Run `wifi-enterprise-learn <ssid>` to read that chain, or
`wifi-enterprise-learn` alone for the SSID of the saved profile. The gateway uses a random
throwaway identity and stops the handshake as soon as the certificate arrives,
so no username or password is sent. It prints the subject, issuer, SHA-1,
SHA-256 and PEM. Compare the SHA-1 with the fingerprint pinned by an
already-trusted client of the same SSID, for example the Windows Wi-Fi
profile, before you use it. Paste that PEM at the CA prompt. A certificate
that is not a CA is pinned by its SHA-256. Every handshake, including
re-authentication, must present exactly that leaf inside its validity dates
before the inner MSCHAPv2 starts, and the link only counts as connected after
the pin matched (`CERT_PIN_NOT_CHECKED` otherwise). A mismatch logs
`CERT_PIN_MISMATCH`, sends no credentials and does not count toward the
authentication limit. With a CA certificate, also enter the server domain:
without it, any certificate from that CA is accepted. A CA certificate keeps the normal chain and domain checks.
`wifi-enterprise-status` shows `CA_validation=ON` in both cases.

Until SNTP or `wifi-time` provides a trusted time, the system clock is raised
to one day before the build date. Only the supplicant's certificate date
check uses this floor. Records, website exchanges and pairing downloads wait
for SNTP, which runs once PEAP is up, or for `wifi-time <unix-seconds>`.

SNTP uses a saved host first, then the time server that the site's DHCP server
offers, then the public pool. If the site blocks the public pool and its DHCP
offers no time server, enter `wifi-ntp <host>`; `wifi-ntp clear` removes it. A
time before the build date is refused, and so is a time more than a day behind
one that a website answer has confirmed. The next source is then tried.
`status` shows `clock_source` and `clock_refusals`.
No profile field or certificate is forwarded to the website. Stored station
credentials are protected by the same on-device access assumptions as existing
gateway provisioning data.

The gateway retries failed PEAP connections after a jittered exponential delay,
starting at 30 seconds and capped at 15 minutes. A failure counts toward the
three-failure limit only if the outer TLS tunnel was open in that attempt,
because no password is sent before that. A RADIUS outage, a certificate problem
or short memory therefore does not lock the login. AP, association and
handshake timeouts have separate reason codes. The count is kept in RAM: every
restart allows three more attempts with the same password. After three authentication
failures the gateway keeps using the PSK fallback until reboot or a change of
enterprise login. Stop a bench session at the limit before attempting new
credentials. The gateway logs heap samples for the PEAP exchange and exposes the
HTTPS minimum and task stack high-water marks through `status`.

A login or certificate probe starts only with enough free heap. The check comes
before the Gateway leaves the PSK fallback, so a refusal does not interrupt it.
Enter `heap` to print the free heap before and after the last request of each
class (sync, upload, binding, RADIUS login, pairing and pages) and the lowest
value seen.

Upload the downloaded `gateway_credentials.json` under **Website**. The Gateway
connects to the `endpoint` in that file. A compatible deployment serves the
Gateway API at `/api/iot-gateway` over HTTPS. The endpoint can omit the port,
as in `https://server.example/api/iot-gateway`, or specify a port from 1 to
65535 without leading zeroes, as in `https://192.0.2.10:8443/api/iot-gateway`.
An explicit port requires an Adaptive v0.3.0 image built with this change.
The Gateway verifies the server certificate against the endpoint host and
uses its built-in public CA bundle by default. For an IP address endpoint,
the server certificate must identify that IP address.

For HTTPS signed by a private CA, run `website-ca`, paste the long-lived private
root CA in PEM format, and finish with a line containing only `.`. Leave the
short-lived leaf certificate on the server so it can rotate under the same
root. Run `website-ca-clear` to restore the built-in public CA bundle. The
RADIUS and HTTPS trust settings are independent.

### Runtime status

**Serial Monitor INPUT + Enter**:

```text
help
status
```

**OUTPUT** example, illustrative only:

```text
OUTPUT: phase=receiving initialized=1 driver=0 accepted=12 auth=0 replay=0 archive=1 UTC=unavailable
```

With an Adaptive image, the line that shows `website=` ends with `website_error="..."`. It gives the last reason of a failed website request, for example `sync HTTP 503`, and stays after a recovery like **Last error** in the dashboard. `website=` shows the present state. The text never holds the address or a key.

Copy the `status` OUTPUT and dashboard **Diagnostics → Export bounded log** for support. Remove boot access/AP codes if sharing the serial startup transcript. The web interface uses labelled buttons, not a free-form command interpreter.

Read diagnostics in order: initialization/SPI → RF observations → authenticated protocol counters → per-node correlation/session/record durability. RX empty is an observation; wiring, PHY mismatch, interference and module faults are hypotheses requiring further measurements. Firmware does not report node retry counters that v1 never transmits; duplicate arrivals are reported separately. A POLL postponed because CAD detects a busy channel is requeued **before transmission** with its original reserved sequence. An already transmitted POLL that times out is not resent automatically; a new operator request uses a new sequence.

## Recovery, identity changes, capacity limits

- **Inventory edit/disable/delete:** save/apply clears sessions and queued work for reconfirmation. Disabled/unknown nodes are rejected. Historical archive source identities remain unchanged. Changing a node address requires physically/local-configuring the node, then updating inventory with the intended key. No v1 remote ID setter exists.
- **Config bank damage:** a valid alternate bank can recover old settings. Review the applied revision and node keys locally. If both banks fail validation, edits are blocked. Export recoverable records and preserve a raw flash backup before maintenance.
- **Sequence bank missing/corrupt or 64-session ledger full:** POLL fails closed. Never erase only the ledger and resume the same node session. Preserve a flash backup and rotate the affected nodes' sessions using their local Pair again/reboot (or reconfigure keys/address locally) **while gateway radio is disabled**. Only after confirming all retained same-session state is retired may a technician deliberately reinitialize gateway config/ledger in a maintenance build/flash procedure. The current firmware has no remote reset or automatic ledger-cleanup button. A complete flash erase also requires new node sessions, because absence of both installation/config banks cannot distinguish a virgin device from erased state.
- **Archive mount/CRC failure:** no autoformat, no silent repair, no eviction. Preserve a raw partition backup. Already readable records may be exported. Request affected days from node again after deliberate offline repair/provisioning. A full 64-record store rejects new durable writes; ACK still means packet acceptance only. Export/backup and provision a maintained store deliberately; retention cleanup is not implemented.
- **Power loss after ACK before durable write:** request the day again. The node does not delete checkpoints on ACK. Equal existing day/revision content is idempotent; conflicting immutable content is an error, never automatic merge.

## Hardware evidence sheet (all pending)

| Test | Required evidence | Status |
|---|---|---|
| Board/module/wiring/supply | Photos, markings, voltages, circuit population | AWAITING_HARDWARE |
| One node HELLO/challenge/telemetry | Both serial logs, sessions/sequences/correlation | AWAITING_HARDWARE |
| Checkpoint and missing day | Node export vs gateway JSON, CRC/durable state | AWAITING_HARDWARE |
| Three node coexistence | Addresses/keys separately verified, counter timeline | AWAITING_HARDWARE |
| Gateway reboot / node reboot | Sequence reserve continuity, new-session proof | AWAITING_HARDWARE |
| Absent module / BUSY / brownout | Driver recovery + AP responsiveness, flash recovery | AWAITING_HARDWARE |
| Capacity and range | Actual intervals/PHY/load, location/antenna, loss statistics | AWAITING_HARDWARE |

## PlatformIO validation / safe release package

Open the **`firmware/` folder** in VS Code with PlatformIO IDE and select the environment `heltec_v3` (wire v1) or `heltec_v3_adaptive` (Adaptive-LoRa, see the [engineering record](engineering/LORA_GATEWAY_EXPERIMENTAL_V0_1_0.md)), board ID `heltec_wifi_lora_32_V3`. The Client uses the same board; they share the same pinned platform URL, RadioLib and ArduinoJson, not a binary image. Check `docs/PLATFORMIO_VSCODE.md` for VS Code setup and `docs/COLLISION_CONTROL.md` for gateway CAD and half-duplex limitations. `python tools/check_compatibility.py` and `python tools/check_wiring.py` are preflight checks. Once firmware is built, `python -m platformio run --project-dir firmware -e heltec_v3 -t buildfs` makes a *local* blank filesystem image, and `python tools/check_flash_layout.py` checks partition offsets; neither action uploads data to a connected device. `python tools/package.py` creates a source + image ZIP **without ELF**, and `--verify` checks its hashes. Do not use the included `littlefs.bin` during a routine update because it overwrites checkpoint archives.

## Regional RF compliance gate (Indonesia)

Both repositories retain their **915 MHz source default**, allowing matching software configuration. Actual on-air operation must still follow the authorization and emission limits applicable at the installation site. The Indonesian 2025 LPWAN class-license reference specifies 920–923 MHz, a maximum 250 kHz channel bandwidth and a 1% uplink/downlink duty cycle for that class. See [RF compliance checklist](RF_COMPLIANCE_ID.md). A successful LoRa SPI initialization is not evidence of RF permission, antenna compliance or adequate signal coverage.
