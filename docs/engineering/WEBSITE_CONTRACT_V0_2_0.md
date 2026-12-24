# LoraExperimental v0.2.0: Gateway, Client and website contract

Status: binding contract for the three coordinated changes on branch `LoraExperimentalv0.2.0` (Gateway, Client) and the website release that implements the gateway API. Owner request 2026-12-16. A copy of this file is kept identical in all three repositories; change it in all three in the same coordinated release.

## 1. Goal

- One website card (Power Meter or Flow Meter, created by an admin as today) is the single identity of one Client: `device_id`, `plant`, `meter_id`, `meter_profile`, `display_name` and a new `location` (area the meter covers).
- The Client delivers over Wi-Fi/HTTPS with its existing `iot_credentials.local.h` (same card), and falls back to Adaptive-LoRa through a Gateway when Wi-Fi or HTTPS is unavailable, and the other way round. Both paths carry the byte-identical website event, so the website's existing `(device_id, event_id)` deduplication makes the fallback safe in both directions.
- A Gateway is registered on the website by an admin like a card, syncs its Client list from the website, forwards LoRa records on behalf of the bound cards, and reports per-node link state. The website shows every card's current transport adaptively.
- Nothing in this release changes the operator report tables, autosaves, ratios or immutable reports.

## 2. Identifiers

| Item | Rule |
| --- | --- |
| `device_id`, `meter_id`, `meter_profile` | Existing website identifiers (`iotIdentifier`). Unchanged. |
| `gateway_id` | Same character rules as `device_id`, unique across gateways and devices. |
| `lora_node_id` | Adaptive-LoRa Client ID on that Gateway's network, integer 2..128 (never the gateway ID 1). |
| `location` | Free text, 0..80 characters, same validation as `display_name`. |
| `device_fingerprint` | 8 lowercase hex digits: CRC-32 (IEEE 802.3, reflected, init 0xFFFFFFFF, final xor 0xFFFFFFFF, the zlib `crc32`) of the ASCII bytes of `device_id`. Test vector: `dev_source` -> `7c98d70e`. |
| Gateway bearer | 43-character base64url, same format, hashing and sealed storage as device keys (migration 017 pattern). |

## 3. Website data (additive migration, feature-gated by `IOT_GATEWAY_ENABLED=1`, default off)

- `meter_app.iot_devices.location text NOT NULL DEFAULT ''` (CHECK length <= 80), plus `last_transport text` (`'wifi'` or `'lora'`), `last_gateway_id text`, `last_lora_at timestamptz`, `last_wifi_at timestamptz`.
- `meter_app.iot_gateways`: `gateway_id` PK, `owner_id`, `display_name`, `location`, `token_hash`, sealed key (017 pattern), `active`, `archived_at`, `created_at`, `last_seen_at`, `firmware`, `network_id`, `region`, `frequency_khz`, `window_start`/`hits` rate budget.
- `meter_app.iot_gateway_bindings`: (`gateway_id`, `lora_node_id`) PK, `device_id` UNIQUE (a card is bound to at most one gateway node), sealed `lora_credential` (the Client's Adaptive-LoRa file, text), `created_at`. A card and its gateway must have the same owner.
- `meter_app.iot_gateway_nodes` (or columns on the binding): last reported `seen_at`, `rssi`, `snr`, `status_flags`, `reported_fingerprint`.
- Runtime grants follow the existing restricted pattern. Never store or log a key or a LoRa credential in clear outside the sealed column.

## 4. Admin API (browser session, admin, same origin and CSRF rules as `/api/iot-devices`)

- `/api/iot-devices` gains `location` on `create` and `update`, and returns `location`, `last_transport`, `last_gateway_id`, gateway display name, `lora_node_id`, `last_lora_at`, `last_wifi_at` for each card.
- `/api/iot-devices` action `lora_credential` returns the sealed Client LoRa file of a bound card (same rules as `credential`: active card, owner only).
- `/api/iot-gateways` (new, POST, admin): actions `create` (`gateway_id`, `display_name`, `location`) returns the one-time key and the gateway credential file once (and later through `credential`, like cards), `update`, `rotate`, `revoke`, `delete`, `restore`, `credential`, `unbind` (`gateway_id`, `lora_node_id`). Same quota and audit rules as cards.

### Gateway credential file (downloaded from the Gateway card, uploaded to the Gateway dashboard)

`gateway_credentials.json`, UTF-8 JSON, nothing else in it:

```json
{"schema":1,"endpoint":"https://<deployment>/api/iot-gateway","gateway_id":"gw_jre_1","bearer":"<43 chars>"}
```

## 5. Gateway API (device credentials, not cookies)

`POST /api/iot-gateway`, headers `X-Gateway-Id: <gateway_id>`, `Authorization: Bearer <43 chars>`, `Content-Type: application/json`, body at most 16 KiB, or 32 KiB for a `sync` with `diagnostics` or per-node counters (413 `BODY_TOO_LARGE` above). 401 `GATEWAY_UNAUTHORIZED` for any credential problem, 429 `RATE_LIMITED` above 600 requests per minute per gateway, 503 `IOT_GATEWAY_NOT_CONFIGURED` when the feature is off.

| action | request | response |
| --- | --- | --- |
| `sync` | `firmware`, `network_id`, `region`, `frequency_khz`, `nodes`: array of `{lora_node_id, seen_age_s, rssi, snr, status_flags, device_fingerprint}` for nodes heard since boot (fingerprint may be `null`) | 200 `{server_time, poll_interval_s, bindings:[{lora_node_id, device_id, plant, meter_id, meter_profile, display_name, location, device_fingerprint}], candidates:[{device_id, plant, meter_id, meter_profile, display_name, location}]}`. `candidates` are the owner's active, unbound, non-archived cards. Updates gateway `last_seen_at` and node state. |
| `bind` | `lora_node_id`, `device_id`, `lora_credential` (Client LoRa file text, at most 8 KiB) | 201 binding, 409 `NODE_TAKEN` or `DEVICE_BOUND`, `DEVICE_INACTIVE`, 403 owner mismatch, 404 unknown card, 400 `INVALID_INPUT`. A repeat after a lost answer gives 409 `NODE_TAKEN`; the next `sync` confirms the binding |
| `unbind` | `lora_node_id` | 200 |
| `ingest` | `lora_node_id`, `event` (exactly the JSON the Client would POST to `/api/iot-ingest`) | Same status codes and bodies as `/api/iot-ingest` for that event (201 stored, 200 duplicate, 409 conflict, 4xx invalid). The website checks: active gateway, binding exists, `event.device_id/meter_id/meter_profile` match the bound card, then stores through the same code path as `/api/iot-ingest`. A missing binding, a revoked card or another card gives 403 `DEVICE_BINDING_MISMATCH`. Sets `last_transport='lora'`, `last_gateway_id`, `last_lora_at`. |

`/api/iot-ingest` (unchanged contract) additionally sets `last_transport='wifi'` and `last_wifi_at`.

## 6. Adaptive-LoRa application change (lora_app kind 4, STATION_STATUS)

STATION_STATUS grows from 13 to 17 bytes: offset 13 is `u32 device_fingerprint` (little-endian, the CRC-32 above), `0` when the Client has no Wi-Fi credential header. Decoders accept 13 bytes (fingerprint absent) and 17 bytes. All other kinds and every other byte are unchanged. The Gateway compares the fingerprint with the binding's `device_fingerprint` and reports a mismatch on its dashboard and in `sync` (`status_flags` unchanged, fingerprint sent as reported).

## 7. Gateway firmware (v0.2.0)

- Wi-Fi AP stays for the local dashboard; a station connection to the factory Wi-Fi (SSID/password set on the dashboard, verified NVS write) gives internet access. Clock from SNTP (saved host, DHCP or public server) or from the operator. TLS with the ESP-IDF certificate bundle. The radio worker, its SPI ownership and the storage owner rules are unchanged; all website traffic runs in its own low-priority task with bounded timeouts and never blocks HTTP handlers or the radio.
- Website tab: upload `gateway_credentials.json`, see connection state, last sync, last error.
- `sync` every `poll_interval_s` (default 60 s) and after every pairing change; binding cache kept in RAM and a verified copy in flash so names and locations survive offline reboots.
- Forwarding: durable outbox records are converted with the vendored Client codec (`lora_app::toWebsiteEvent` with the binding's device/meter/profile) and sent with `ingest`; a record is marked consumed only after 201 or 200. Telemetry is sent best effort (latest per node). Status heartbeats are reported in `sync`, not ingested.
- Pairing: Add Client lists website `candidates` when the website is reachable; choosing one assigns a node, generates the Client LoRa file as today, and calls `bind` with that file. Offline pairing still works with a local label and is bound later.
- Dashboard, OLED: each Client shows its card name, location, device ID, fingerprint check, last LoRa contact and website forwarding state.

## 8. Client firmware (v0.2.0)

The transport rules below are superseded by section 10.5.

- Keeps the compile-time `iot_credentials.local.h` (Wi-Fi/HTTPS identity) and the uploaded LoRa file (same card, from its website card).
- Delivery alternates per boot (decided 2026-12-16 after bench heap measurements). Without PSRAM the Heltec V3 cannot hold the Adaptive-LoRa runtime and a TLS session at the same time (LoRa boot: 30 KB free, 18 KB largest block; Wi-Fi boot: 77 KB free, 34.8 KB largest block). Each boot runs one path only:
  - LoRa boot (default after power-on): Adaptive-LoRa active, HTTPS paused (`lora_transport_active`).
  - Wi-Fi boot: Adaptive-LoRa runtime not allocated, HTTPS active.
  - The Client moves to the other path with a controlled restart when the active path has had no success for 10 min, never earlier than 10 min after boot (LoRa: no Gateway Beacon; Wi-Fi: no website success). The chosen mode survives a software restart in RTC memory; a power cycle starts again with LoRa.
  - A switch is a restart, so the website can see a gap of up to about 20 min plus boot time.
- Durable records may be sent on both paths (website deduplicates). Telemetry keeps disjoint boot-ID spaces per path (existing top-bit rule).
- STATION_STATUS carries the device fingerprint (section 6).
- The dashboard shows the active transport and the last success on each path.

## 9. Evidence required before merge

Website: unit tests, synthetic-database integration tests for every gateway action and the dedup between `/api/iot-ingest` and gateway `ingest`. Gateway and Client: native tests (codec 13/17 bytes, fingerprint vector, forwarder consume rules), firmware builds, cross-repository host tests. Hardware: Client on Wi-Fi, then Wi-Fi removed (LoRa takes over), then restored, with one card on the website and no duplicate readings. Production database migration and deployment need the owner's separate authorization.

## 10. Production audit corrections (v0.2.1, 2026-12-16)

A production-readiness audit of Gateway `3863d25`, Client `9d7c6db` and website `2f0acbb` found ways to lose, stall or misattribute durable records. These rules replace the matching parts of sections 5, 7 and 8. The wire format (Adaptive-LoRa v7, STATION_STATUS 17 bytes) does not change.

### 10.1 Gateway `ingest` response handling

The Gateway reads a bounded response body (at most 1 KiB) and classifies each durable record:

| Website answer | Gateway action |
| --- | --- |
| 200 or 201 with a JSON body whose `event_id` equals the submitted event's | Consume (advance the cursor) |
| 400 `INVALID_IOT_EVENT`, 409 `EVENT_CONFLICT` | Release the record as rejected. Count it and keep the last rejected event ID and code visible on the dashboard and in `sync`. After five such records in a row, keep the next ones (see below). |
| 425 `IOT_EVENT_TOO_EARLY` (new, `ingest` only) | Hold this record for at least `Retry-After` seconds, at most 3,600. The delay starts at 60 s and doubles with each refusal up to 900 s. Other records continue. |
| 403 (any code), 404, 503 `IOT_GAS_NOT_READY` | Hold this node; other nodes continue. Re-evaluated after every successful `sync`. |
| Any other 4xx except 401, 408 and 429 | Hold this record with the same growing delay. Never release it. Other records continue. |
| 401, 408, 429, other 5xx, any other status, a body that is not the expected JSON, or a transport error | Retry for the whole Gateway with backoff, honouring `Retry-After` up to 3,600 s. Never release. A failed `sync` uses its backoff only. |

A 400 or 409 is final only while the website accepts other records. The Gateway counts such refusals per node and for all nodes together. After five records of one node in a row, the next ones of that node are held like another 4xx until a record of that node is accepted. After five different refused records in a row over all nodes, with 425 and other 4xx answers included, no record is released as rejected until the website accepts one; further refusals then delay the records of the refusing nodes; other nodes and live readings continue. This delay starts at 2 s, doubles up to 300 s and ends when a record of a refusing node is accepted. Both counts are kept in RAM and start again after a restart, so no record is released as rejected in the first hour after a start; it is held instead.

A 5xx can also come from a single record. A record with three server errors, missing answers or invalid receipts is held as soon as the website accepts another one. After an answer that is not an acceptance, the records of that node come after those of the other nodes until one of them is accepted. Nodes with refused records and nodes with failed attempts take turns by node, and each continues behind its own last record that was not accepted, so one refused record does not hold up the good records of its node for long.

200 or 201 without the matching `event_id` is a Retry, not a Consume. The website returns 425 only on the Gateway path, for a structurally valid event whose time is more than 5 minutes ahead of the server clock; `/api/iot-ingest` keeps its existing 400 answer for Wi-Fi Clients.

### 10.2 `sync` size

`candidates` holds at most 16 cards ordered by `device_id` (cards carry no creation time), and the response adds `candidates_truncated` (boolean). `bindings` is limited to this Gateway's bound nodes. The Gateway must parse a response with its full population of bindings plus 16 candidates whose text fields are at maximum length in multi-byte UTF-8. If candidates cannot be stored, the Gateway keeps the verified bindings, empties the candidate list and reports `candidates_unavailable`; a candidate problem never stops forwarding. Binding a card that is not in the list is still allowed: the Gateway sends `bind` and the website decides.

### 10.3 Identity of durable records

- The Gateway keeps, per node, the last device fingerprint reported in STATION_STATUS, in RAM and in a verified NVS copy, so it survives a reboot.
- Each durable record is tagged at admission with that node's last known fingerprint (0 when none is known). After each start the Client holds its durable records and live values until a STATION_STATUS of this start was accepted, so the tag is not that of an earlier card. After 20 statuses without acceptance, about 10 minutes, it sends them anyway and shows this on its page. The outbox format carries a version; records written by an older format read as tag 0.
- A record is forwarded only to a binding whose fingerprint equals the record's tag. A record whose tag differs from the current binding, or is 0, is quarantined: held, counted, and shown on the dashboard with its node and tag. It is never released silently and never sent under another card.
- When a node reports its first fingerprint under a LoRa credential, its unsent records with tag 0 from the same credential are attached to that fingerprint automatically. Records of an earlier credential and records that the operator has attached stay as they are. The Gateway logs the node, the fingerprint and the number of records.
- Remaining case: if a node moves to another meter with the same profile before its first STATION_STATUS, and without new LoRa credentials, its earlier records are sent to the new card. The Gateway cannot detect this. Provision new credentials when a node moves, or let it report its status once before the move.
- The operator resolves quarantine on the Gateway (USB serial or dashboard): attach the quarantined records of a node to a named website card, or discard them. Each action is logged.
- A temporary NVS read or write error is retried. It never releases a record.
- A node whose fingerprint is corrected is re-evaluated on the next STATION_STATUS or `sync`, without a reboot.

### 10.4 Forwarding window

One held node or record must not stop other nodes. The window refill skips held, quarantined and finished records. A completed record is never posted again. The contiguous release cursor advances past a slot only after it has been consumed, released as rejected, discarded by the operator, or confirmed unreadable. That means three failed CRC checks across at least two boots, or three within one boot when the slot is still unreadable 24 hours after the most recent slot began to fail. A failed file access does not count. Unreadable slots are counted and shown as lost. A node may hold at most half of the outbox ring, counting only records that still have to be sent. When three quarters of the ring are unsent, a node with more than 32 unsent records is refused before it reaches that half. Beyond these limits its new records are refused (see 10.6), so healthy nodes keep their capacity.

### 10.5 Client transport choice

This replaces the transport rules in section 8:

- After power-on the Client starts with Wi-Fi when a website header is compiled in and a station network is configured; otherwise it starts with LoRa.
- **Wi-Fi turn:** success means an accepted heartbeat **and** no durable record waiting more than 10 min for acceptance. After 10 min without success (and at least 10 min after boot) the Client restarts into LoRa.
- **LoRa turn:** the Client restarts into Wi-Fi after 10 min without a Gateway Beacon, or after a durable record has waited 10 min without Gateway acceptance. Wire v7 has no channel for the Gateway to report website delivery, so after 60 min on LoRa the Client also restarts into a Wi-Fi turn to test the direct path, which then follows the Wi-Fi rule above.
- The retained mode is accepted only after an intentional software restart (`ESP_RST_SW`). Any other reset, such as brownout, power-on or watchdog, starts from the power-on rule above. Dwell times use 64-bit uptime.
- If the Adaptive-LoRa runtime cannot start on a LoRa turn, HTTPS is resumed at once and the next restart is a Wi-Fi turn.

### 10.6 `sync` diagnostics

The `sync` request adds one optional object, `diagnostics`, and two optional fields to each `nodes` entry. Every field is optional; the website rejects unknown keys as before.

- `diagnostics`: `rejected_records` (u32), `last_rejected_event_id` (string, at most 64 characters, or null), `last_rejected_code` (string, at most 32 characters, or null), `quarantined_records` (u32), `lost_records` (u32), `candidates_unavailable` (boolean).
- Each `nodes` entry: `quota_not_admitted` (u32) and `quarantined_records` (u32).

The website stores the latest `diagnostics` object and the per-node counters (migration 019, additive) and shows them on the admin Gateway card. No fallback for a website without these fields is needed, because website v0.13 and Gateway v0.2.1 are released together. The per-node quota of 10.4 is implemented as a refused admission (the radio ACK bit stays clear and the Client keeps the record), not as a Client-visible code.

### 10.7 Re-audit decisions (2026-12-16, evening)

- **Offline backoff (Client).** When a Wi-Fi turn and the following LoRa turn both end without success, the next turn's failure window doubles: 10, 20, 40, then at most 60 min. Any success resets it to 10 min. A LoRa turn in which no Beacon was heard always ends after 10 min. The backoff step is kept with the retained mode in RTC memory and has the same single owner. A retained Wi-Fi turn is written only when a station network is configured.
- **Wi-Fi turn and durable records (Client).** The Wi-Fi switch decision uses the current age of the oldest unaccepted durable record directly; a heartbeat accepted earlier does not extend it.
- **Refused offers (Client).** After three refused offers in a row, or a record that is too large for a turn, the Client makes one offer every 15 minutes until one is admitted. Before 4.2.0-rc.17 it stopped until a restart.
- **Undeliverable durable record (Gateway).** A record whose stored bytes cannot be converted into a website event for the bound card (for example a meter profile that differs from the card's) is quarantined like an identity mismatch (10.3), with reason `record_profile_mismatch`, and later records continue. Its original bytes are kept.
- **Outbox file safety (Gateway).** An existing outbox ring is never recreated or truncated after an open or read error. It is created only when the file is confirmed absent and no persisted cursor or last sequence exists. One exception: a ring left over from an interrupted creation is created again. It must be shorter than expected, contain only zeros, and have no cursor and no last-sequence file. No record was ever acknowledged from such a ring.
- **Per-node diagnostics (website).** `sync` may carry counters for only some nodes. The website merges them per node (a node absent from a request keeps its last stored counters). A counter value of 0 clears that node's counter.
- **Gateway feature readiness (website).** The Gateway feature reports ready only when the schema of every Gateway migration (018 and 019) is present.
- **Stack budgets.** Each firmware build in CI checks the worst-case stack of every FreeRTOS task against its configured size with a reserve of at least 1 KiB (`tools/check_stack.py`).
