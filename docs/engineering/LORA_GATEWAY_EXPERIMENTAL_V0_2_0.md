# LoraExperimental v0.2.1 Gateway

The Adaptive FRESHNESS and ROTATION builds use wire v7, schedule 4 and the Client codec pinned in StationContract. Both 13-byte and 17-byte station heartbeats are accepted. The new heartbeat appends the Client's CRC-32 fingerprint in little-endian order. The dashboard marks legacy or zero fingerprints as unavailable and marks a reported nonzero mismatch against the website card. The sync request reports the original value and status flags.

## Commissioning

1. Configure the local AP password and dashboard access code under **Provisioning**. Create the LoRa network and reboot to activate it.
2. Download `gateway_credentials.json` from the Gateway card on the website. Open the Gateway dashboard on its AP and install the file under **Website**. Enter the WPA2-Personal SSID and passphrase in the same tab. On v0.3.0, use the `wifi-enterprise` serial command and its SSID prompt for WPA2-Enterprise PEAP/MSCHAPv2. The Gateway applies settings after the storage task verifies NVS readback. Local HTTP uses the AP address. AP+STA shares one 2.4 GHz radio, so the AP channel may follow the station network after association.
3. After **Website** shows Online, select a candidate in **Provisioning ÃƒÂ¢Ã¢â‚¬Â Ã¢â‚¬â„¢ Add Client**. The Gateway saves the binding request before executing it over HTTPS and regenerates the same Client CSV from the provisioned AL08 network when needed. Download the CSV or obtain it from the website card after the binding appears there. For a locally paired Client, select **Bind website card** once the Gateway has synced. Pending intents survive a restart and are scoped to the Gateway's website identity and AL08 generation.
4. Verify the card name, location, identity fingerprint, authenticated contact age and forwarding state in **Connected clients**. The OLED rotates through named cards and shows website state. For a dry run, see the [v0.1.0 bench procedure](LORA_GATEWAY_EXPERIMENTAL_V0_1_0.md#12b-hardware-commissioning-stages-reference).

The Gateway uses the compatible HTTPS Gateway API endpoint in the downloaded credential. The v0.2.0 baseline uses the ESP-IDF public CA bundle and waits for SNTP before opening TLS. The v0.3.0 Adaptive images also support a long-lived private HTTPS root installed via `website-ca`. The server continues to present its short-lived leaf certificate. Website credentials and station Wi-Fi settings stay in NVS on the Gateway. The firmware API returns connection and save status without exposing the saved settings. See [current uplink commissioning](../COMMISSIONING.md#adaptive-gateway-uplink).

## Delivery and recovery

- The website task runs on core 0 at priority 1. It uses one TLS exchange at a time with a 3.5-second I/O timeout and a 10-second deadline checked between exchange steps. It skips cycles below 56,000 bytes of free internal memory or a largest internal block below 24,000 bytes, with rate-limited logging. The AP, storage, and radio tasks continue independently.
- The Gateway syncs at the website's poll interval, bounded to 5Ã¢â‚¬â€œ3,600 seconds with a 60-second default. Pairing changes request a sync. A binding snapshot is scoped to the website endpoint, Gateway ID and active AL08 generation. The storage owner verifies the streamed LittleFS snapshot before activating it, including when its contents match the active snapshot. A legacy NVS binding snapshot can be imported on boot.
- The candidate list holds at most 16 cards in the website's order. The Gateway reports truncation and clears the list if it cannot parse or store candidates. Verified bindings continue to forward. Full binding metadata is retained in LittleFS, and local dashboard requests obtain a published copy through the storage owner.
- Live telemetry is best effort and requires a current Client fingerprint that matches the assigned website card. Local unassign queues an unbind and leaves the AL08 credentials valid. The Gateway reports authenticated LoRa contact, fingerprint and delivery diagnostics in sync. If optional diagnostic fields fill the request budget, the next poll resumes with the unsent nodes.
- Use **Received data** to view individual records and download CSV. **Connected clients** shows quarantine and quota counts per node. The **Website** tab shows rejected records, the last rejected event ID and code, and confirmed archive losses.

## Evidence

Use the exact Client and AdaptiveLoRa source pins recorded by `tools/check_vendor.py`. The [website contract](WEBSITE_CONTRACT_V0_2_0.md) defines the three-party validation. Hardware validation requires a real meter and measurements of the LoRa fallback, website deduplication, on-device TLS heap, AP coexistence, brownout recovery and multi-Client behaviour.

## USB serial provisioning

When the dashboard is not reachable (for example a laptop whose security policy blocks the Gateway access point), the same settings can be installed over USB serial at 115200 baud, one command per line. The handlers share `applyWebsiteSettings` and the pairing request with the dashboard, so validation and storage are identical. An overlength line is rejected in full. The Gateway wipes received provisioning input and parser allocations, including on a parse error. Use a terminal that does not toggle DTR/RTS (for example `tools/serial_watch.py`-style access), otherwise opening the port resets the board.

| Command | Effect |
| --- | --- |
| `website-credentials {"schema":1,"endpoint":"https://server.example/api/iot-gateway","gateway_id":"...","bearer":"..."}` | Installs the downloaded `gateway_credentials.json` (paste it on one line). |
| `website-wifi {"ssid":"CorpWiFi","password":"<passphrase>"}` | Saves the WPA2-Personal settings for the station connection. |
| `website-sync` | Requests a sync now. |
| `website-bind <node 2..128> <device_id>` | Binds an assigned Client to an available website card, like the dashboard's Bind button. |
| `website-quarantine` | Lists sequence, node, identity tag and reason for held records. |
| `website-attach <node> <device_id>` | Attaches compatible quarantined records to the node's verified binding. |
| `website-discard <node>` | Explicitly retires quarantined records for the node. Export the original bytes first if they are needed for recovery. |

## Forwarding rules (audit fix, 2026-12-16)

The forwarder uses a window of eight records. A node does not fill it while a record of another node is waiting. After an answer that is not an acceptance, the next attempt starts behind that record, and its node comes after the other nodes until one of its records is accepted. Several refusing nodes therefore do not delay the others. Nodes with refused records or failed attempts take turns: the node whose last such attempt is the longest ago comes first, and each continues behind its own last record that was not accepted. Good records of a refusing node can still wait for days behind many refused ones of the same node. The forwarder skips held nodes, records held by a retry timer, quarantined records and records with a verified completion marker.

| Ingest response | Gateway action |
| --- | --- |
| 200 or 201 with the submitted event ID | Mark accepted. |
| 400 `INVALID_IOT_EVENT` or 409 `EVENT_CONFLICT` | Mark rejected and record the event ID and reason. After five records of the node in a row, or five different records of any node, without an acceptance, keep the record and hold it instead. |
| 425 `IOT_EVENT_TOO_EARLY` | Hold the individual record for at least `Retry-After` seconds. The delay starts at 60 seconds and doubles up to 900. |
| 403, 404, or 503 `IOT_GAS_NOT_READY` | Hold the node until a successful sync re-evaluates it. |
| Any other 4xx except 401, 408 and 429 | Hold the individual record with the same growing delay. Never release it. |
| 401, 408, 429, 5xx, other responses, invalid receipts and transport failures | Retry across the Gateway with backoff and honor `Retry-After`. |

A 5xx, a missing answer or an invalid receipt can come from one record. A record with three such attempts is held as soon as the website accepts another one. When five different records in a row were refused, further refusals delay the records of the refusing nodes; other nodes and live readings continue. This delay starts at 2 seconds, doubles up to 300 and ends when a record of a refusing node is accepted. An error of the path or the server does not make a node a refusing one. An accepted record resets the shared count and the count of its own node only. The counts are kept in RAM, so no record is given up in the first hour after a start.

Durable records enter the ring with the last known Client fingerprint. The storage owner verifies the NVS copy of each reported fingerprint and retries storage errors. Version 1 slots read with tag zero. A zero tag, a tag that differs from the current binding, or an unconfirmed previous network generation puts the record in quarantine. When a node reports its first fingerprint under a credential, its unsent records with tag zero from the same credential get that fingerprint as their attachment. The engineering log names the node and the number of records. An unbound record with a known tag can wait for its binding. A corrected fingerprint is evaluated when the Gateway processes the report or completes a sync, including an unchanged binding snapshot. Attach and discard run on the storage owner and appear in the engineering log.

The radio acknowledges a durable sample only after verified outbox readback. The Gateway's local quota is half the ring per node and counts only records that still have to be sent. When three quarters of the ring are unsent, a node with more than 32 unsent records is refused earlier, so that the others keep their place. At quota, the Gateway reports `quota_not_admitted` and leaves the wire v7 ACK bit clear. The Client sees `MISSING` and retains the record.

The release cursor advances over a contiguous prefix of accepted, rejected, operator-discarded or confirmed lost records. A slot with invalid CRC or framing requires three failed validation reads across at least two boots, or a full day of failed reads within one boot, before the Gateway counts it as lost. Transient I/O errors leave the record pending. Verified completion markers prevent repeated POSTs after the cursor stalls or the Gateway restarts. An ambiguous HTTP outcome or a reset before the local marker can cause a replay. The website deduplicates by device ID and event ID and returns a matching 200 receipt.

### Outbox recovery and memory pressure

An open, metadata or legacy ring read error leaves the existing file in place. Initial creation requires a confirmed missing ring with no committed or staged cursor or last sequence. An interrupted creation leaves a short file. It is deleted and created again only if it holds nothing but zeros and no cursor, last-sequence or state file exists. In all other cases the Gateway gives an explicit size or open error and leaves the file available for inspection. A failed read, open or creation is tried again every 60 seconds. The filesystem is not formatted by a retry.

A record that cannot be converted for its bound card is held as `record_profile_mismatch`. The verified disposition records the reason and the payload remains byte-for-byte intact. A later compatible binding can be attached through the same quarantine command. Discard requires the operator command. Firmware from before this re-audit cannot interpret the new disposition flag. Resolve or export held records before rolling back. The Website panel identifies the sequence and node blocking contiguous release and shows the reason when known.

A durable head that cannot be sent pins the completed capacity behind it. When the ring is seven eighths full and at least 64 completed records wait behind such records, the storage task copies up to eight of them per pass to the end of the ring, verifies each copy and then discards the original. A power loss in between can leave the record twice; the website accepts the repeat. Eight slots stay free for these copies. A ring that was already completely full before this version cannot move a record: attach or discard the held records with the quarantine commands. A half-full ring exposes the head even if no quarantine applies.

A state row with a wrong checksum is written again as empty after three scans, and its record is sent again. A failed file access never leads to a write. Redundant disposition storage and splitting large scans across storage turns remain open.

`status` and `/api/status` show the backlog: unsent records, ring use, the oldest unsent record with its node and age, and the number of records that are ready, in quarantine, without a binding, held for their node or delayed. The event log gets a warning once per hour from a quarter of the ring on. The current scan yields periodically, but flash latency can still delay admission and card lookup under load.

When heap falls below the TLS preflight threshold the firmware releases optional candidates and checks again, including just before opening the TLS connection. The verified bindings remain available. Sync includes both counters for each reported node, including zero to clear a counter. If the bounded request does not fit available heap, the next sync starts at the first unsent node. Nodes without an authenticated metrics snapshot are omitted. The website merges by node and retains the previous counters for omitted nodes. The current website sends `Retry-After` as delta-seconds.

## Bench record

An earlier build synchronized and bound a test Client with the development website. A silent Gateway triggered the Client Wi-Fi fallback, three HTTPS heartbeats reached the website, and the Client later rejoined LoRa. These observations predate v0.2.1. Physical tests of the new outbox, TLS memory margin, brownout recovery and deduplication with a real meter remain open.

### TLS buffers and custom sdkconfig

The v0.2.2 Adaptive builds use fixed mbedTLS record buffers with 16,384 bytes of incoming content and 4,096 bytes of outgoing content. This saves 12 KiB per open connection and still accepts full-size server records. `esp_http_client_write()` loops over transport writes, and `esp_mbedtls_write()` splits each write into records no larger than the configured outbound limit. Request bodies can span multiple records. [ESP-IDF 5.5.5 HTTP client](https://github.com/espressif/esp-idf/blob/v5.5.5/components/esp_http_client/esp_http_client.c), [ESP-IDF 5.5.5 TLS transport](https://github.com/espressif/esp-idf/blob/v5.5.5/components/esp-tls/esp_tls_mbedtls.c).

The prebuilt configuration enables DTLS, which excludes ESP-IDF's dynamic buffer option. Enabling it would also introduce repeated allocations and frees as this long-running gateway sends and receives records. The dynamic certificate cleanup options depend on dynamic buffers. Keep peer-certificate retention at the prebuilt setting to preserve the TLS feature baseline. ESP-IDF estimates a roughly 4 KiB saving after handshake if retention is disabled, and TLS 1.3 depends on retention. [ESP-IDF 5.5.5 mbedTLS configuration](https://github.com/espressif/esp-idf/blob/v5.5.5/components/mbedtls/Kconfig).

Build the dashboard, then run `python -m platformio run --project-dir firmware -e heltec_v3_adaptive` or select `heltec_v3_adaptive_rotation`. Running `python tools/check_sdkconfig.py <environment>` after the build verifies the installed configuration against its prebuilt baseline. The application also checks the asymmetric buffer option when compiling `tls_budget.h`. See [Dependencies](../DEPENDENCIES.md) for the hybrid build and CI cache. AP+STA heap under the installation's certificate chain still requires a hardware measurement.

### v0.2.1 memory budget (bench, 2026-12-16)

On a Heltec V3.4 with the station on a phone hotspot, the first v0.2.1 build never reached the website. Its per-slot and per-node tables cost about 45 KB of DRAM against v0.2.0 and left 46.8 KB of internal heap with Wi-Fi up. mbedTLS (symmetric 16 KB records in the prebuilt core) needs two separate blocks of about 16.7 KB plus handshake memory, about 66 KB in total. The current build has 70 KB free with Wi-Fi up:

- Record holds keep 32 entries instead of one deadline per outbox slot.
- The website scratch lives in RTC fast memory and five per-node website tables in RTC slow memory (no ULP program uses either).
- The gw-website and httpd stacks are 9 KiB. `tools/check_stack.py` still leaves at least 2.6 KiB above the deepest audited chain.
- The sync and ingest buffers keep an 8 KB floor (`kHeapReserve`) while the TLS session is open, when about 13 KB is free.

With these changes the Gateway synchronized with the development website and reported node 2 with a matching fingerprint and forwarding ready. The heap low point during a sync is about 5 KB (v0.2.0: about 25 KB). The prebuilt core offers no smaller TLS record buffers. A larger margin needs asymmetric or dynamic mbedTLS buffers (`custom_sdkconfig`, a rebuilt core) or smaller outbox and website indexes. Connection failures log the esp_http_client error, mbedTLS code, errno and heap. Sync failures name their cause: `sync_response_invalid`, `sync_response_incomplete`, `sync_poll_interval_missing` or `binding_cache_write_failed`.

Forwarding of power readings over LoRa needs a meter and was not repeated on this bench.

### v0.2.2 website heap and retry behavior

- The website task checks internal 8-bit heap before building a sync request and again just before opening HTTPS. Admission requires 66,304 free bytes (16,768 IN + 4,480 OUT + 32,768 for handshake and session allocations + 12,288 for other tasks). The largest block must fit IN. OUT must fit either the next-largest block or the remainder of the largest block. HTTP setup and the certificate chain still affect the heap at the second check.
- Sync response buffers and JSON heap fallback leave at least 12 KiB free at each guarded allocation. Candidate list growth leaves additional room for binding parsing and file I/O. If candidate parsing or storage fails, the Gateway clears the list, reports `candidates_unavailable`, and continues validating bindings under contract 10.2.
- Routine sync requests and ingest replies reuse existing website-task scratch storage. Large rosters use a temporary request buffer only when the TLS budget permits it. JSON parsing reuses available scratch before allocating from the heap.
- The local `/api/status` website object and serial `status` show internal free bytes and the largest free block before the last TLS open, the internal heap low-water mark over the last completed exchange, boot-to-date open failure counts, and the mbedTLS code for the most recent open failure when supplied. Unclassified open errors count toward connection failures. The exchange interval includes concurrent Gateway work. A heap measurement can be unavailable while network pairing owns the SDK heap monitor. These diagnostics stay on the Gateway.
- TLS opens share an exponential retry delay across sync, binding and forwarding, starting at 2 seconds and capping at 300 seconds. An open that succeeds resets this delay. Sync and forwarding retain their operation-specific retry and server `Retry-After` handling.

The 12 KiB floor is an admission and allocation budget. A first v0.2.2 bench build used a 16 KiB floor (70,400 bytes). With AP+STA up the Gateway had 67.6 to 69.2 KB free and skipped every TLS open.

### Heap admission and retry after the 2026-12-22 rework

These rules replace the 66,304-byte limit and the shared retry above. The limits are derived from host and Client measurements. They have not been measured on a Gateway board. The [memory map](../MEMORY.md) shows every block of the internal RAM.

- One exchange needs 50,176 free bytes: 37 KiB for the peak of one HTTPS session and 12 KiB for the other tasks. A sync also needs a largest block of 17,396 bytes for one full TLS record, and an upload one of 12,276 bytes. In addition, 26 KiB must be free in blocks of at least 2,600 bytes, because many small pieces cannot hold a certificate check. All limits are in `website_heap.h`.
- A refusal for low memory, or memory that runs out while a connection is opened, waits 10 seconds and leaves the network backoff unchanged. An 802.1X login follows the same rule.
- When a sync or a login is refused only for the largest block for ten minutes, one attempt per minute runs with the block limit of an upload. `/api/status` counts the sync attempts as `syncRescues`.
- While the station has an address, the Gateway asks the Wi-Fi driver at most every 3 seconds whether it is still connected. If the event of a lost connection never arrived, this starts the usual 40-second timeout and a new login. It does not count against the account.
- Website exchanges, RADIUS logins, pairing jobs and provisioning take turns. A pairing request waits up to 4 seconds for its turn and then answers 503. A login can keep the turn for up to 40 seconds. A login that the access point or RADIUS server starts by itself cannot be delayed and can overlap with an exchange.
- The status page and the log are sent in parts through one 1 KiB buffer.
- A binding row that cannot be read is skipped and counted as `skippedBindings`. Its node keeps the previous binding.

### v0.2.2 bench (2026-12-17)

Heltec V3.4, FRESHNESS, AP+STA on a phone hotspot, development website, one Client (node 2):

- 67.9 KB internal free and a 28.7 KB largest block before the TLS open.
- The internal heap low-water mark over a completed exchange was 17.9 KB (v0.2.1: about 5 KB).
- No open failures: allocation, connection, certificate and timeout counters stayed at zero.
- The website recorded firmware `LoraExperimental v0.2.2` and node 2 still bound to its device.

The production certificate chain, expected local dashboard load and LoRa power-reading forwarding with a real meter were not part of this bench.
