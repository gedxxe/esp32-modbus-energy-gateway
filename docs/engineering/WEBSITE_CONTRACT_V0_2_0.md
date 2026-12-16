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

`POST /api/iot-gateway`, headers `X-Gateway-Id: <gateway_id>`, `Authorization: Bearer <43 chars>`, `Content-Type: application/json`, body at most 16 KiB. 401 `GATEWAY_UNAUTHORIZED` for any credential problem, 429 `RATE_LIMITED` above 600 requests per minute per gateway, 503 `IOT_GATEWAY_NOT_CONFIGURED` when the feature is off.

| action | request | response |
| --- | --- | --- |
| `sync` | `firmware`, `network_id`, `region`, `frequency_khz`, `nodes`: array of `{lora_node_id, seen_age_s, rssi, snr, status_flags, device_fingerprint}` for nodes heard since boot (fingerprint may be `null`) | 200 `{server_time, poll_interval_s, bindings:[{lora_node_id, device_id, plant, meter_id, meter_profile, display_name, location, device_fingerprint}], candidates:[{device_id, plant, meter_id, meter_profile, display_name, location}]}`. `candidates` are the owner's active, unbound, non-archived cards. Updates gateway `last_seen_at` and node state. |
| `bind` | `lora_node_id`, `device_id`, `lora_credential` (Client LoRa file text, at most 8 KiB) | 201 binding, 409 `NODE_TAKEN` or `DEVICE_BOUND`, 403 owner mismatch, 404 unknown card |
| `unbind` | `lora_node_id` | 200 |
| `ingest` | `lora_node_id`, `event` (exactly the JSON the Client would POST to `/api/iot-ingest`) | Same status codes and bodies as `/api/iot-ingest` for that event (201 stored, 200 duplicate, 409 conflict, 4xx invalid). The website checks: active gateway, binding exists, `event.device_id/meter_id/meter_profile` match the bound card, then stores through the same code path as `/api/iot-ingest`. Sets `last_transport='lora'`, `last_gateway_id`, `last_lora_at`. |

`/api/iot-ingest` (unchanged contract) additionally sets `last_transport='wifi'` and `last_wifi_at`.

## 6. Adaptive-LoRa application change (lora_app kind 4, STATION_STATUS)

STATION_STATUS grows from 13 to 17 bytes: offset 13 is `u32 device_fingerprint` (little-endian, the CRC-32 above), `0` when the Client has no Wi-Fi credential header. Decoders accept 13 bytes (fingerprint absent) and 17 bytes. All other kinds and every other byte are unchanged. The Gateway compares the fingerprint with the binding's `device_fingerprint` and reports a mismatch on its dashboard and in `sync` (`status_flags` unchanged, fingerprint sent as reported).

## 7. Gateway firmware (v0.2.0)

- Wi-Fi AP stays for the local dashboard; a station connection to the factory Wi-Fi (SSID/password set on the dashboard, verified NVS write) gives internet access. Clock from SNTP. TLS with the ESP-IDF certificate bundle. The radio worker, its SPI ownership and the storage owner rules are unchanged; all website traffic runs in its own low-priority task with bounded timeouts and never blocks HTTP handlers or the radio.
- Website tab: upload `gateway_credentials.json`, see connection state, last sync, last error.
- `sync` every `poll_interval_s` (default 60 s) and after every pairing change; binding cache kept in RAM and a verified NVS copy so names and locations survive offline reboots.
- Forwarding: durable outbox records are converted with the vendored Client codec (`lora_app::toWebsiteEvent` with the binding's device/meter/profile) and sent with `ingest`; a record is marked consumed only after 201 or 200. Telemetry is sent best effort (latest per node). Status heartbeats are reported in `sync`, not ingested.
- Pairing: Add Client lists website `candidates` when the website is reachable; choosing one assigns a node, generates the Client LoRa file as today, and calls `bind` with that file. Offline pairing still works with a local label and is bound later.
- Dashboard, OLED: each Client shows its card name, location, device ID, fingerprint check, last LoRa contact and website forwarding state.

## 8. Client firmware (v0.2.0)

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
