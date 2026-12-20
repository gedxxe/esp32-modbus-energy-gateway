# Adaptive-LoRa Gateway experiment 0.1.0 (Heltec V3.4)

This document records the v0.1.0 baseline and follow-up commissioning work. Website commissioning and forwarding are covered in [the LoraExperimental v0.2.0 engineering guide](LORA_GATEWAY_EXPERIMENTAL_V0_2_0.md).

Branch `LoraExperimentalv0.1.0` of this repository starts at gateway production `main` = `backup-main` = `01a9c9a5a1d4e244f223d72a0f0ba671aa0a945f`. It implements the Gateway peer of the Energy Station Client branch `LoraExperimentalv0.1.0` at `6a9ad29f954b203cb22b253547893d3899b95be8` (production baseline `5a5d2c476273e6ec6ad3b4e1f72082a2d139b270`), using Adaptive-LoRa `c95ee94bd9d8a8faf2d600e053f406cc01cbeabe` (0.3.0-alpha.1). On 2026-12-14 the Client branch head and the upstream `main` head were exactly those commits, so the pinned revisions are also the current ones; no newer upstream code had to be evaluated. No commit touched `main`, the Client repository or the upstream repository.

**Sync update (2026-12-14, later).** The Client branch advanced to `44beb33b0cc35efeb27fe773c6a7d6e476a947b3`, which only adds Serial diagnostics (duty-wait notice, `[Adaptive] heap` line every 30 s). The 12 contract headers are byte-identical, so the Gateway now pins `44beb33`; every test below was re-run against it.

Evidence categories used below: SOURCE REVIEW, NATIVE TEST, HOST STATE MACHINE (production link code over a simulated channel), MODEL, FIRMWARE BUILD, PHYSICAL HARDWARE, LIVE DATABASE. Nothing in this record is PHYSICAL HARDWARE or LIVE DATABASE evidence.

## 1. Architecture before and after

**Before.** An ESP32-C3-DevKitM-1 with an external Ra-01SH SX1262 ran the Energy Station wire-v1 gateway: per-node HMAC, replay windows, POLL/TELEMETRY, checkpoint reassembly into LittleFS, a local AP dashboard, one radio task, one storage task and an HTTP server that only read snapshots. It had no Adaptive-LoRa support, so it could not talk to the Client's wire-v7 stack. Cause of "no communication" with the experimental Client: CONFIRMED incompatibility by SOURCE REVIEW (different wire, framing, security and schedule; a shared sync word cannot bridge them), not a diagnosed RF fault.

**After.** The board is the **Heltec WiFi LoRa 32 V3.4** (owner decision, same board and V3.2 pin map as the Client; see [HARDWARE.md](../HARDWARE.md)). Each firmware image owns exactly one radio stack:

| Environment | Stack | Scheduler |
|---|---|---|
| `heltec_v3` | Energy Station wire v1 (previous behaviour, retargeted) | — |
| `heltec_v3_adaptive` | Adaptive-LoRa wire v7 Gateway | FRESHNESS (`ADAPTIVE_LORA_SCHEDULER=1`) |
| `heltec_v3_adaptive_rotation` | Adaptive-LoRa wire v7 Gateway | ROTATION (`ADAPTIVE_LORA_SCHEDULER=0`) |

```text
Client (Heltec V3.4, LoraExperimentalv0.1.0) ── Beacon/Request/Grant/DATA/ACK (wire v7, AES-CCM, P-256) ──┐
                                                                                                         ▼
 SX1262 ─ Sx1262Hardware ─ RadioDriver (airtime accountant) ─ MulticlientLink (Gateway, FRESHNESS|ROTATION)
                                                                 │            SecureLink (AL08, session no.)
                                                                 ▼
                                    PayloadPort::Sink = StationSink (Client lora_app::decode)
                                       │ telemetry: latest value, ACCEPTED
                                       │ durable: queue → REFUSED until verified → DUPLICATE (ACK)
                                       ▼
                         storage owner ─ Outbox (/alora/outbox.bin, 2048 × 64 B, CRC, readback)
                                       ▼
                         HTTP (AP 192.168.4.1): /api/status, /api/records, /api/command → dashboard / CSV
```

## 2. Vendored sources and provenance

| Path | Content | Check |
|---|---|---|
| `firmware/lib/AdaptiveLoRa` | 42 unmodified upstream files at c95ee94 (protocol, FRESHNESS/ROTATION, SecureLink, MulticlientLink, RadioDriver, airtime accountant, SX1262 adapter, Heltec board profile). The file list and every SHA-256 are identical to the Client's vendored copy. | `python tools/check_vendor.py --upstream <Adaptive-LoRa> --client <esp32-modbus-energy> --self-test` |
| `firmware/lib/StationContract` | 12 unmodified Client headers at 6a9ad29: `lora_app_payload.h` (the application codec) and its pure C++ dependencies (checkpoint targets, WIB days, gas hour admission, meter profiles). | same command |

The Gateway therefore has no second implementation of the application byte layout: it decodes with the Client's own `fort::lora_app::decode`. The pre-build script `tools/pio_adaptive_gateway.py` refuses to build if any vendored byte changes. No upstream file, static assertion or version check was modified.

## 3. Client compatibility matrix

| Item | Client 6a9ad29 | Gateway | Evidence |
|---|---|---|---|
| Adaptive-LoRa | 0.3.0-alpha.1, c95ee94 | same blobs | SOURCE REVIEW + hash check |
| Wire / schedule | 7 / 4 (static_assert) | 7 / 4 (static_assert in `runtime.cpp`) | FIRMWARE BUILD, HOST STATE MACHINE |
| Frame header / inner frame / secure limit | 28 / 96 / 237 B | same code | HOST STATE MACHINE |
| Credentials | AL08 profile-bound, schema 3 (36 B), Client record 141 B + 32 B digest | AL08 Gateway record 12+16+32+16·N+32 B (N ≤ 128), schema 3; AL07 refused | NATIVE TEST (provisioning gate), HOST STATE MACHINE |
| Payload ceiling | 32 | provisioning gate and runtime require exactly 32 | NATIVE TEST |
| Application payload | magic 0x4D, version 1, kinds 1/2/3, 17/25/29/32 B | Client codec vendored | NATIVE TEST + HOST STATE MACHINE (byte-identical outbox records) |
| PHY | BW125, control SF9, DATA SF7–10, CR4/5, preamble 8, sync 0x12, explicit header, CRC on | same upstream `radio_config.h` | SOURCE REVIEW |
| Frequency / power / region | provisioned, part of the profile digest | identical digest required | HOST STATE MACHINE (one-sided 916 MHz change → `security_profile_mismatch`) |
| RadioLib | 7.8.1, `RADIOLIB_STATIC_ONLY=1` | 7.8.1, `RADIOLIB_STATIC_ONLY=1` | FIRMWARE BUILD |

## 4. Application payload and record identity

Layouts are exactly those of the Client codec (power checkpoint 17 B: magic, version, kind, profile, index, day u16, start/capture offsets, f64 energy; telemetry 25/29 B with optional f32 current; gas hourly 32 B: hour, day, offsets, f64 totalizer, f32 temperature, pressure, actual and standard flow). The Gateway never rescales energy, never applies CT/PT and keeps a missing current or gas field missing (JSON `null`, UI "—"). Capture times are the Client's UTC seconds, shown in WIB; the Gateway has no wall clock and records its own session number and uptime of reception separately.

Durable identity = authenticated Client ID, kind, profile, WIB day, checkpoint index or gas hour, and the low byte of the credential generation tag. Radio frame, transport sequence and reception time are not part of it. A repeat with the same identity and CRC-32 of the bytes is a duplicate; a different CRC is a conflict and is refused, never overwritten.

## 5. ACK semantics and durability (the critical requirement)

Upstream sets the ACK bit for `ACCEPTED`, `PERSISTED` and `DUPLICATE` and clears it for `REFUSED`; the sink runs inside the DATA slot. The Gateway therefore uses the deferred-commit pattern documented in upstream `docs/en/SCHEDULED_LINK.md#delivery-semantics`:

1. A new power checkpoint or gas hour is decoded, copied into a bounded storage queue (4 pending, 6 queue slots) and answered `REFUSED`.
2. The storage owner writes the 64-byte CRC slot, reads it back byte-for-byte and only then indexes it.
3. The Client re-offers the same bytes after 15 s (`RETRY_MS`). The index now holds the identity with the same CRC, so the sink answers `DUPLICATE` and the bitmap bit is set. The Client advances its cursor only on that `ACCEPTED`.

A cleared bit reaches the Client as **MISSING**, not `NOT_ADMITTED` (upstream `multiclient_link.cpp`: `NOT_ADMITTED` is produced only when a payload exceeds the roster byte budget). The Client's three-refusal stop rule is therefore never triggered by deferral, storage failure, queue pressure or a full outbox; those cases leave the record in the Client archive and it is retried. HOST STATE MACHINE evidence: `NOT_ADMITTED == 0` and `earlyAdvance == 0` in every cross-repository scenario.

Telemetry is ephemeral: `ACCEPTED` into a per-Client latest value, never written to the outbox; an exact repeat is `DUPLICATE`; an older sequence or an older capture under a new boot key is accepted but never replaces the newer value.

**Failure model.** No acknowledged durable record is lost while the `archives` partition is intact: an ACK requires a verified slot, a torn write leaves a CRC-invalid slot that the next scan frees (and that was never acknowledged), and an unexported slot is never reused (`outbox_full` → refusal). Not covered: flash corruption of an already verified slot after the ACK (counted as `corrupt` at the next boot) and physical loss of the device. Eviction is possible only for records the operator marked exported; if a Client re-sends such a record it is stored again as a new entry (it carries the same identity, so the export CSV shows the repeat).

## 6. Security and provisioning

Only a schema 3 `GATEWAY` role record with a profile-bound AL08 Gateway credential is accepted; AL07, a Client record, a wrong role byte, mismatched IDs, a wrong digest, a ceiling other than 32 or an infeasible schedule are refused before anything is written. The final pre-write check is the vendored `SecureLink::load` on an in-memory copy. Values go to the dedicated `alora_nvs` partition (namespaces `alora_v7cfg/device`, `alora_sec/v7`) with readback. An optional `alora_ses/gateway` floor from `secure_provision.py --gateway-session-floor` is applied only if it is higher than the stored one, so the Gateway session number never moves backwards and Clients that persisted a floor keep accepting Beacons after a Gateway reboot or reinstallation. The Gateway writes the next session number before the first Beacon of each session (upstream ADR-071). Keys are never printed or returned; the HTTP body holding the CSV is wiped. Fail closed: any credential error keeps the radio off and the dashboard shows `NO_VALID_CREDENTIALS`.

Commissioning (computer terminal, upstream checkout, protected offline storage):

```bash
python tools/secure_provision.py --out <offline-dir> --network <n> --gateway 1 --clients <N> \
  --frequency-khz <reviewed> --tx-power-dbm <reviewed> --rf-profile <profile> \
  --antenna-gain-dbi <g> --feeder-loss-db <l> --workload application --payload-bytes 32
```

Install `gateway-1.csv` through the Gateway dashboard **Provisioning** page (verify, save, reboot), and each `client-<id>.csv` through the Client dashboard LoRa panel with the Adaptive stack selected (Client reboot required). Client IDs are registry positions: ID = position + 1 (+1 more when at or above the Gateway ID), e.g. Gateway 1, Clients 2…N+1.

## 7. FRESHNESS and ROTATION

Group selection, PositionHistory (128 positions, 1/16 decay per aired turn), request and conditional-delivery estimates, expected age reduction, saturation protection, forced revisit at twice the rotation sweep (longest wait first) and exact reservation of at most 8 positions on the 15 s lattice use the upstream implementation. The Gateway passes `kFirmwareSchedulerRule` explicitly to `MulticlientLink` and reports `schedulerRuleName()` of that value in `/api/status`, the dashboard footer and the Serial `status` command. Scheduler decision reasons and PositionHistory remain private to the upstream class. Per-Client contact, delivery and refusal counters are exposed.

### Persistent airtime ledger

`MulticlientLink` uses the `RadioTransport&` constructor with the shared project wrapper. The vendored `RadioDriver&` overload delegates to that constructor and only assigns `gatewayAirtime_` when `kDutyPricing` is enabled. Both Gateway presets and the Client use the upstream default `OFF`. The transport preserves the frame admission check through `reserveFrame()` and packet admission through `transmit()`. The driver's own accountant has no configured access rule. Its TX counters still distinguish definite no-start refunds from ambiguous starts and report how much airtime was settled after TX completion.

On a duty-limited profile, the transport records completed charges in 65 buckets at a resolution of 1/64 of the regional window. The completion timestamp selects the bucket. Before a packet starts, both the current regional budget and the verified lease must cover nominal airtime plus the TX watchdog. On completion, the unused part returns to the RAM lease. An ambiguous start retains the maximum charge until the watchdog interval passes.

The Gateway radio worker commits and reads back a CRC-protected record in `alora_nvs`, namespace and key `alora_air/ledger`, during a quiet link phase. The Client hands the record to core 1 for its flash write and readback. Each record covers the bucket history at the time of the write plus a lease capped by the available regional budget. Normal renewal adds up to 2 s above the frame's maximum airtime and 2 s TX watchdog. The worker stops admitting TX on the previous lease when a replacement write starts. It can grant the new lease only after exact readback. A reset between committing and admitting a packet can therefore overcount a lease. A reset during TX still has a committed record that covers the maximum possible charge.

At reboot, restore retains the relative bucket ages at the last snapshot and charges the full saved lease as recent usage. Time spent off and time since the snapshot are given zero credit. The short TX watchdog interval also covers a radio that outlives a processor reset. A missing or rejected record causes a full boot charge. The record is bound to the public credential generation and role, profile revision and regional access rules. These limits apply to the running Adaptive stack. Returning from an older image or an independently transmitting stack requires invalidating any retained airtime ledger before Adaptive transmission can resume safely.

**Upstream discrepancy (seed 228).** Reproduced with the unmodified soak network (`--investigate-sweep`), HOST STATE MACHINE:

| Scheduler | Window | Deliveries | Clients served 0 / 1 / 2+ |
|---|---|---|---|
| ROTATION | 44 frames (boot + 1 sweep) | 128 | 0 / 128 / 0 |
| FRESHNESS | 44 frames | 129 | 11 / 108 / 9 |
| FRESHNESS | 88 frames (2 sweeps) | 261 | 0 / 20 / 108 |

The soak harness aborts on any duplicate application delivery or false ACK, so the 129th delivery is a distinct sample (legitimate revisit), not a duplicate, invalid slot, wrong attribution or ingestion defect. Classification: **INTENTIONAL PROTOCOL BEHAVIOR — a ROTATION-specific assertion applied to FRESHNESS.** It does reveal a cold-start fairness property worth knowing: in a full 128-position registry FRESHNESS may leave some positions unserved for up to two ROTATION sweeps (about 22 minutes with SF7 profiles) while revisiting others. The upstream test was not changed; the probe asserts the ROTATION property for ROTATION and the forced-revisit bound for FRESHNESS.

## 8. Tasks, memory and timing (Heltec V3.4, dual core)

| Context | Core | Priority | Stack | Owns |
|---|---|---|---|---|
| `alora-radio` | 1 | 5 | 12,288 | SPI, SX1262, DIO1 latch (upstream ISR), SecureLink, MulticlientLink, sink, `alora_ses`, `alora_air` |
| `alora-storage` | 0 | 2 | 8,192 | LittleFS, outbox, consumed cursor, provisioning NVS writes |
| httpd | any | 1 | 12,288 (unchanged) | snapshot copy, bounded commands, chunked JSON |
| Arduino loop | 1 | 1 | default | Serial `status`/`help` |
| Wi-Fi AP | 0 | system | system | unchanged |

The radio worker subscribes to the task watchdog, leaves it only for the bounded RadioLib probe (as the Client does), yields one tick per loop and never blocks on HTTP (publishing uses a zero-timeout lock). The radio's index lookup uses a zero-timeout mutex that the storage owner holds only for the in-RAM index update, not during flash I/O; a busy index answers `REFUSED` (retry), never a fabricated ACK. A storage completion that never arrives expires after 30 s, so a record cannot be refused forever.

| Bytes | Original C3 baseline (`esp32c3`) | `heltec_v3` (wire v1) | Adaptive ROTATION | Adaptive FRESHNESS |
|---|---:|---:|---:|---:|
| Static RAM (of 327,680) | 96,296 | 105,020 | 93,188 | 93,188 |
| Application flash | 1,234,949 (of 2 MiB) | 1,118,791 (of 3 MiB) | 1,157,607 | 1,157,607 |
| Outbox index (static) | — | — | 32,816 | same |
| Client table + HTTP copy (heap, once at boot) | — | — | 2 × 208 B per registered Client | same |
| Provisioning buffer (heap, only while a command is pending) | — | — | CSV size (≤ 8 KiB) | same |
| Runtime object (heap, printed at boot) | — | — | NOT MEASURED | NOT MEASURED |
| Free / largest / minimum internal heap | NOT MEASURED | NOT MEASURED | NOT MEASURED | NOT MEASURED |
| Stack high-water marks | NOT MEASURED | NOT MEASURED | NOT MEASURED (reported live in Diagnostics) | NOT MEASURED |
| Crypto, Beacon/Grant, sink, flash write latency | — | — | NOT MEASURED (`worstSinkUs`, `worstCryptoTx/RxUs`, `worstWriteUs` exposed) | NOT MEASURED |

The first Adaptive build used 154,164 B of static RAM; sizing the Client tables to the provisioned registry and allocating the provisioning buffer on demand removed 61 kB. The Heltec V3.4 has no PSRAM. The stock Arduino SDK still probes for it once at start-up (`CONFIG_SPIRAM=1` without `CONFIG_SPIRAM_BOOT_INIT`), logs the failure and continues with internal RAM; the firmware never allocates from PSRAM and reports `psram=absent` at boot. The ESP32-S3 static RAM figure is FIRMWARE BUILD evidence only; runtime heap is not inferred from it. The adaptive build serves no TLS (AP-only), so the Client's TLS headroom constraints do not apply to the Gateway.

Both Adaptive presets used 93,164 B of static RAM and 1,150,775 B of application flash before the ledger change. The corresponding wire-v1 baseline was 105,020 B and 1,118,711 B. The new ledger record is 342 B, and the transport stores its ring in the existing startup allocation for the runtime object.

## 9. Diagnostics

`/api/status` (and the dashboard) reports firmware, Adaptive-LoRa version and commits, wire/schedule, scheduler, state (`STARTING`, `NO_VALID_CREDENTIALS`, `RADIO_INITIALIZING`, `RADIO_RECOVERY`, `WAITING_FOR_AIRTIME`, `BEACONING_NO_CLIENT_YET`, `ONLINE`, `STALE`), error, radio code, restart count, RF profile, link pipeline counters (frame, session, RX → authenticated → DATA → application ACK/refused, duplicates, retries, auth drops, late crypto, airtime deferrals, last bitmap, unreachable Clients), sink counters, outbox state and heap. Per Client: registry position, ID, authenticated contact age, RSSI/SNR, DATA SF, last record kind and sink reason, counters, latest telemetry, checkpoint and gas values. Per-transition events (`V3_BEACON_TX`, `V3_REQUEST_RX`, `V3_GRANT_TX`, `V3_DATA_RX`, `V3_BITMAP_TX`, …) are printed by the upstream SerialLogger at 115200 baud. A charged duty window is reported as `WAITING_FOR_AIRTIME`, not as a radio failure. "Connected" means an authenticated packet within three scheduling cycles (≥ 60 s); "never heard" is never inferred from radio initialization.

The `airtime` block includes `ledgerState` (`restored`, `fallback` or `unlimited`), `ledgerReason`, `persistedLeaseMs` remaining and `ledgerWrites` verified since boot. The dashboard distinguishes a first-boot wait, a rejected history with a fallback wait and a history restored from flash.

## 10. Verification results (2026-12-14)

| Check | Category | Result |
|---|---|---|
| Vendor hashes vs upstream c95ee94 and pinned Client, including the shared ledger header and mutation self-test | SOURCE REVIEW | PASS (42 Adaptive-LoRa files and 12 Station contract files) |
| Gateway core: Client codec vectors, outbox, sink policy and provisioning gate (`test_adaptive_gateway.py`) | NATIVE TEST | PASS 94/94 per scheduler |
| Ledger CRC, binding, fallback, relative ages, verified lease and 10,000 randomized power-cut sequences | NATIVE TEST | PASS. 46,264 cuts and 9,831 light restores. Maximum actual airtime in the randomized runs was 17.556 s of 36 s per rolling hour. A directed loaded-window recovery also refused a TX that would cross the limit. |
| Client ↔ Gateway (`test_client_gateway_compatibility.py`): PTP with 17/25/29/32-byte records, lost signed bitmaps, Gateway reset between storage and ACK, Client reset before cursor commit, PTMP 2/4/8/16/32 Clients, profile gates | HOST STATE MACHINE | PASS 495/495 FRESHNESS, 495/495 ROTATION |
| Seed-228 sweep investigation, including deliveries attributed to the Gateway ID (0) and 1/2/4/8-Client networks | HOST STATE MACHINE | PASS (see §7) |
| Real `secure_provision.py` credentials and production link and ledger transport. Bench profile, cold `ID_920_923` startup, Gateway-only and Client-only reboot, simultaneous power cut during TX and corrupt-ledger fallback | HOST STATE MACHINE | PASS 23/23 bench and 52/52 duty-limited per scheduler. On cold boot, first TX was at 3,660.2 s for the Gateway and 3,661.1 s for the Client. Both peers resumed within two frames when restored budget remained. The largest per-node total across all rolling one-hour windows was 25.46 s of 36 s allowed. |
| Client branch native suite (`tools/test.ps1`) with the new diagnostics | NATIVE TEST | PASS |
| Wire-v1 native regression (`test_native.py`) | NATIVE TEST | PASS 926 assertions + vectors |
| Dashboard: generated bundle, including first-boot and restored ledger banners | NATIVE TEST (jsdom, generated bundle) | PASS 10/10 |
| Builds `heltec_v3`, `heltec_v3_adaptive`, `heltec_v3_adaptive_rotation`; original `esp32c3` at `backup-main` | FIRMWARE BUILD | PASS (exit 0), layouts verified by `check_flash_layout.py` |
| Wiring, layout, compatibility, security audit scripts | SOURCE REVIEW | PASS |
| Radio, RF, heap, timing, multi-Client airtime | PHYSICAL HARDWARE | NOT MEASURED |
| Website / database delivery | LIVE DATABASE | BLOCKED: not implemented (AP-only gateway; see §11) |

Host PTMP timings (HOST STATE MACHINE, ideal channel, 2 durable + 1 telemetry record per Client): mean time to deliver everything 110 s (2 Clients) to 715 s FRESHNESS / 753 s ROTATION (32 Clients). These are simulation figures, not RF performance claims; one Client cannot demonstrate a scheduling advantage.

In both schedulers, the Client-only reboot resumed its first TX in 11.904 s. After the simultaneous power cut, the Gateway first transmitted in 15.160 s and the Client in 16.136 s. The corruption test kept the Gateway silent for the full 3,600 s regional window. Its first transmission occurred at 3,615.160 s in the simulated calendar.

## 11. Website and database

The existing gateway has no station-mode Wi-Fi or HTTPS uplink and is not authorized to impersonate stations on the website. The Client keeps its own HTTPS path and cursor. This experiment stops at the durable local outbox and the CSV export (`sequence, client, kind, day, index, captured_utc, …, bytes_hex`). A future forwarder should map records through the Client's existing `lora_app::toWebsiteEvent` contract with the station's legitimate binding; that interface change on the website side is out of scope and needs separate authorization.

## 12. Browser flash and pairing

1. Fit antennas and label the two Heltec WiFi LoRa 32 V3.4 boards. Open the [USB flasher](https://gedxxe.github.io/esp32-modbus-energy-gateway/) in desktop Chrome or Edge. Flash the Gateway first, then flash the Client. Choose erase for a first Gateway installation. The Client image preserves production archives and settings.
2. Join the local Wi-Fi access point named in the boot output and open the dashboard URL shown there. On first setup the access point is open and the dashboard needs no code. Set a permanent Wi-Fi password and access code under **Provisioning → Gateway access**. The Gateway stores them in flash and applies them after a reboot. Hold PRG for 3 s at power-up to clear them. Then choose **Provisioning → Create network**. Use the RF profile approved for the site. For `ID_920_923`, confirm that the Gateway has the required band filter. Capacity defaults to eight. Reserve positions now for Clients you plan to add later.
3. Choose **Add Client** and **Download Client file**. Reboot the Gateway to activate a new network. In the Client dashboard, open **LoRa**, upload the file using **Store credential**, select Adaptive-LoRa, save and reboot. Delete the downloaded file after upload.
4. Leave both boards powered. A first boot under `ID_920_923` can take about 61 minutes to start sending; a reboot resumes the remaining wait, and the dashboard's "Skip wait" (with the attestation) clears it on a radio that has been silent for an hour. Check **Connected clients** and **Received data**. If the Client has no new sample, use the Client telemetry policy controls for a bench test.

Add later Clients from the same provisioning page. Each new board starts with its own airtime wait. An existing Client keeps working when you add or download credentials for another position. Increasing capacity requires creating a new network and pairing every Client again. Unassigning a position only changes the inventory. A copy of its file can still connect.

### Advanced

For CLI commissioning, build and upload the same images using PlatformIO. Erase only the Gateway for a first install to this layout. Generate matched CSVs with upstream `tools/secure_provision.py`, using the approved RF profile and installation values, outside both repositories. Use schema 3, workload `application`, payload ceiling 32 and interval 3000 ms. Install the Gateway file under **Provisioning → Advanced · paste Gateway CSV**, then reboot and install the matching Client files.

To host the USB flasher locally, build the dashboard and `heltec_v3_adaptive`. In a checkout of the Client pin recorded in `tools/check_vendor.py`, set `STATION_SCHEDULER=FRESHNESS` before building the Client and running its `idedata` target. Build one image at a time when sharing a PlatformIO home.

```bash
pio run -d /path/to/client/firmware -e heltec_v3
pio run -d /path/to/client/firmware -e heltec_v3 -t idedata
python tools/make_flasher_site.py --client-project /path/to/client/firmware
python -m http.server 8000 --bind 127.0.0.1 --directory .build/flasher-site
```

Open http://localhost:8000 in Chrome or Edge. The binaries load from localhost. The pinned ESP Web Tools script needs internet access.

## 12b. Hardware commissioning stages (reference)

Use one Gateway and one Client (both Heltec V3.4, 915 MHz variant) with antennas or attenuated 50-ohm loads, stable 5 V supplies and an authorized RF profile. Serial Monitor 115200 baud on both; redact credentials and identifiers before sharing output.

- **A. Boot.** Flash `heltec_v3_adaptive`. Gateway Serial shows the AP SSID/password/access code and `[Adaptive] runtime=… free=… largest=… minimum=…`. Without credentials the dashboard state is `NO_VALID_CREDENTIALS` (radio off). No reset loop or watchdog reset.
- **B. Provisioning.** Create the network and add a Client, then reboot the Gateway. Expect state `RADIO_INITIALIZING` → `BEACONING_NO_CLIENT_YET` (or `WAITING_FOR_AIRTIME` if the profile has a duty budget). Install the Client credential, select Adaptive, reboot the Client.
- **C. Secure exchange.** Gateway Serial: `V3_BEACON_TX` each 15 s lattice frame; Client: Beacon accepted. Then `V3_REQUEST_RX`, `V3_GRANT_TX`, `V3_DATA_RX`, `V3_BITMAP_TX`. Dashboard: Client turns **Connected**, RSSI/SNR appear. Identify the first missing step if it stops.
- **D. Records.** The Client sends durable records at its checkpoint times (06:00–08:00 and 17:00–19:00 WIB) or every hour in gas mode, and live telemetry only per its policy (default: only while HTTPS is offline, at most every 10 minutes). Absence of telemetry while the Client's HTTPS is healthy is intentional. To provoke an offer, use a capture window, gas mode, or set the Client telemetry policy to "always" (≥ 10 min) through its dashboard; do not disable production Wi-Fi. Expect the first durable offer `durable_queued_refused_until_verified`, the next one `durable_verified_ack`, the Client cursor advancing once, and the record in **Received data** with the Client's capture time.
- **E. Recovery.** Reboot the Gateway between the two offers; drop ACKs by shielding the Client briefly; reboot the Client before its cursor saves; check that the outbox still has exactly one entry per record and that the Client resumes after the Gateway reboot (session floor).
- **F. Scheduling.** With two or more Clients, compare FRESHNESS and ROTATION under identical traffic and PHY (record delivery gaps, contact ages, airtime deferrals, heap).
- **G. Soak.** 24 h and 72 h runs with dashboard polling; stop on a watchdog reset, allocation failure, early cursor advance, duplicate outbox entry or unauthorized RF setting. Not performed.

## 13. Known limitations and risks

- Hardware behaviour (TCXO start-up, BUSY, DIO1 latency, RSSI/SNR, range, Wi-Fi coexistence on the S3) is unmeasured; REQUIRES HARDWARE VERIFICATION.
- Each durable record costs at least two Client turns (refuse-then-duplicate). At high registry sizes this halves durable throughput; acceptable for 10 checkpoints/day or 24 gas hours/day per Client.
- A conflicting immutable record (same identity, different bytes) is refused forever; the Client keeps retrying and the dashboard shows `durable_conflict_refused`. This needs an operator decision; the Client is not stopped.
- The outbox refuses new durable records when 2048 unexported records are retained; export regularly.
- FRESHNESS cold-start coverage in very large registries (§7).
- RAM: 93 kB static plus the heap runtime object; runtime heap margins must be measured on the board (`[Heap]` lines every 30 s on both peers).
- The Indonesian profile requires a declared Gateway band filter. After a fallback boot, repeated resets before the first verified lease restart the approximately 61-minute wait. Flash latency, brownouts during real NVS writes and actual RF time across resets require board measurements.
- Client heap: the station's measured floor with wire v1, three dashboard tabs and TLS was 12,816 B; the Adaptive runtime adds about 44 kB at boot (fails closed with `runtime_allocation_failed` if unavailable). Keep one dashboard tab open during the trial and watch the Client's `[Adaptive] heap` line.

## 14. Rollback

Source: with a clean worktree, `git switch backup-main` (or `git switch --detach 01a9c9a5a1d4e244f223d72a0f0ba671aa0a945f`) returns to the original ESP32-C3 gateway; `git switch LoraExperimentalv0.1.0` returns here. Neither command deletes anything or changes `main`. Device: flash the `heltec_v3` image to return to wire v1 on the Heltec; the `alora_nvs` partition and `/alora/outbox.bin` are ignored by that image and stay intact. Never use a full-chip erase or `uploadfs` on a gateway whose outbox has unexported records.

## 15. Ringkasan (Bahasa Indonesia)

Gateway kini memakai Heltec WiFi LoRa 32 V3.4 (sama dengan Client). Build `heltec_v3_adaptive` (FRESHNESS) dan `heltec_v3_adaptive_rotation` (ROTATION) menjalankan Gateway Adaptive-LoRa wire v7 / schedule 4 yang kompatibel dengan Client `LoraExperimentalv0.1.0`, memakai kode protokol upstream dan codec aplikasi Client secara byte-identik. Record durable (checkpoint daya, gas per jam) hanya di-ACK setelah ditulis dan dibaca ulang dari flash; percobaan pertama dilaporkan ke Client sebagai MISSING dan diterima pada percobaan berikutnya. Uji host Client↔Gateway (PTP dan PTMP hingga 32 Client, ACK hilang, restart Gateway/Client) lulus 495/495 untuk kedua scheduler. Bukti perangkat keras dan database belum ada; ikuti prosedur §12.

## Board band 863-928 MHz and Client file download (2026-12-14)

- The vendored `board_profile.h` accepts 863-928 MHz (Heltec V3.4 HF variant, owner decision), recorded as a local patch in `firmware/lib/AdaptiveLoRa/provenance.json` and identical in the Client. `EU_868_SRD` (868.0-868.6 MHz, 16.1 dBm EIRP, 1 % per hour) can now be created in the wizard; both peers need firmware with this patch. `tools/check_vendor.py` checks the recorded upstream hash of every local patch and byte equality for all other files.
- `US_FCC_15_247_FHSS` stays unavailable: the link transmits on one channel and has no hopping schedule.
- Downloading a Client file failed after a reboot because the HTTP handler waited only 1.5 s for the storage owner (NVS reads, a software P-256 point multiplication and a verified NVS write). It now waits up to 7 s, and Serial prints `[Pairing] action=… took=… ms result=…` for every pairing action.

## Airtime wait checkpoint and operator waiver (2026-12-14)

- **Countdown survives a reboot.** While the next frame does not fit the duty budget (first-boot charge or restored history), the radio worker saves the aged charge ring with the unchanged lease once a minute (`Ledger::checkpoint`, same `alora_air/ledger` record, verified readback). After a reboot the remaining wait resumes instead of starting a new 61-minute window. Ages stay frozen while the board is off, so a checkpoint never shortens the true wait; the randomized power-cut test (10,000 sequences including checkpoints) never exceeded 36 s per rolling hour.
- **Operator waiver.** The dashboard banner offers "Skip wait" behind an attestation checkbox: the operator states that this radio has not transmitted during the last regional window (for example, it was off or unprovisioned). `POST /api/command {"type":"waive_airtime","attestation":"SILENT_ONE_WINDOW"}` sets a flag; the radio worker clears the boot charge only if no frame was sent in this boot (`Ledger::waive`). The duty limit applies to every later frame. The Client has the same control (`POST /api/lora/adaptive/airtime/waive`) in its LoRa panel. A false attestation can exceed the regional duty limit; the operator is responsible for it.
- Status: `airtime.bootChargeClearsInMs` is now the time until the next frame fits (`Ledger::readyAtUs`), and `airtime.checkpoints` / `airtime.waived` report the new state. Serial prints `[Airtime] <profile> ledger=<state> wait_s=<n>` at boot and `[Airtime] operator waiver applied|refused`.
- `airtime_ledger.h` stays byte-identical in both repositories (new SHA-256 pinned in `tools/check_vendor.py`).

## Root cause of "credentials stored but no connection" and the station status heartbeat (2026-12-15)

Hardware evidence (diagnostic Client build on COM8, Gateway on COM10, US_FCC_15_249, 915.000 MHz, network 25868): flash dumps showed identical network, frequency, profile and credential generation on both boards, and the Client authenticated every Beacon (`rx=5 auth=5 auth_drop=0`, RSSI -28 dBm, SNR 11 dB). RF and credentials were fine. The Client never transmitted because it offered data only with a fresh Modbus reading and a valid clock; the bench Client had no meter and its RTC did not answer, so the Gateway stayed at `rx=0`.

- The Client (0c4deaa) sends a 13-byte `STATION_STATUS` record (kind 4: profile, flags meter-online / reading-fresh / clock-valid / HTTPS-online, boot ID, sequence) while synchronised and idle: at once, every 2 min, and every 30 s until accepted. Layout: Client `docs/REFERENCE.md#binary-layout`.
- The sink acknowledges it as status flags only: no outbox entry, no change to the last valid kWh, no website event. The API adds `clients[].status`, and the dashboard lists such a Client as connected with "Heartbeat: no meter configured · clock not set".
- A Client heard within 5 min keeps the Gateway state and the dashboard pill ONLINE (heartbeat period 2 min).
- Result on the bench: `V3_DATA_RX source_id=2 rssi=-27 snr=12`, `app_ack=1`, Gateway state ONLINE.
- Merged Codex audit (2dd6ed4): the session high-water mark is mirrored in the default NVS (`gw_session`) so a reflashed `alora_nvs` cannot move the session backwards, RX/timing counters are reported, and an offline outbox is reported separately from a busy index. The Client audit (c48662a) bounds the airtime write handoff (250 ms claim, 750 ms total), binds the saved session floor to the credential generation and exposes `gateway_beacon_timeout` and airtime write errors.

## Gateway OLED status page (2026-12-15)

The Gateway firmware never drove the onboard SSD1306 (the retired ESP32-C3 board had none), so the Heltec V3.4 display stayed dark. `firmware/src/app/oled_status.cpp` powers it through Vext (GPIO36 LOW), pulses reset (GPIO21) and uses Wire1 on GPIO17/18 at 0x3C. A core-0 task at priority 1 redraws once a second from the published snapshot: state, frequency and region, network ID, Clients online (heard within 5 min) / registered, frame, data count, age of the last application data, the AP name, IP and uptime. It never touches the radio, SPI or flash; a missing display is logged as `[OLED] ...` and the Gateway keeps running. Cost on the bench: about 11 KB of internal heap (minimum free 115 KB) and 41 KB of flash.

## Self-stress bench build (2026-12-15)

`self_http_stress.h` (identical in both repositories, SHA-256 pinned in the Gateway's `tools/check_vendor.py`) runs bench-only scenarios against the board's own web server through lwIP loopback, so the laptop keeps its network: STALL (read 256 bytes of a large document, then stop reading for 12 s), BURST (complete requests back to back), FLOOD (more simultaneous sockets than the server accepts), SLOW (header one byte per 400 ms), ABORT (TCP reset mid-response) and SQUEEZE (hold a heap block during a request). Every 30 s it prints `[Stress] ...` with heap free/minimum/largest, request/response/503 counts, runs/failures/worst time per scenario, and the worst complete-request time per path. Each repository passes only its path list; every parameter is a `STRESS_*` build define.

Gateway: `pio run -e heltec_v3_adaptive_stress -t upload` (paths `/api/status`, `/`, `/api/records?after=0`, `/api/pairing`; add `-D STRESS_ACCESS_CODE=\"...\"` through `PLATFORMIO_BUILD_FLAGS` when an access code is set). Never install this image.

Bench result, two Heltec V3.4, 20 min each: the Gateway never reset; minimum free internal heap 53 KB; worst complete responses `/api/status` 250 ms, `/api/records` 168 ms, `/api/pairing` 250 ms while the radio stayed ONLINE. The Client side of the same run found and fixed a stack overflow (see the Client VALIDATION record). A 30-minute unloaded soak of both boards had no reset.
