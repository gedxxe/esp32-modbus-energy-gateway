# LoraExperimental v0.2.0 Gateway

The Adaptive FRESHNESS and ROTATION builds use wire v7, schedule 4 and the Client codec pinned in StationContract. Both 13-byte and 17-byte station heartbeats are accepted. The new heartbeat appends the Client's CRC-32 fingerprint in little-endian order. The dashboard marks legacy or zero fingerprints as unavailable and marks a reported nonzero mismatch against the website card. The sync request reports the original value and status flags.

## Commissioning

1. Configure the local AP password and dashboard access code under **Provisioning**. Create the LoRa network and reboot to activate it.
2. Download `gateway_credentials.json` from the Gateway card on the website. Open the Gateway dashboard on its AP and install the file under **Website**. Enter factory Wi-Fi settings in the same tab. The Gateway applies settings after the storage task verifies NVS readback. Local HTTP uses the AP address. AP+STA shares one 2.4 GHz radio, so the AP channel may follow the factory network when the station associates.
3. After **Website** shows Online, select a candidate in **Provisioning → Add Client**. The Gateway saves the binding request before executing it over HTTPS and regenerates the same Client CSV from the provisioned AL08 network when needed. Download the CSV or obtain it from the website card after the binding appears there. For a locally paired Client, select **Bind website card** once the Gateway has synced. Pending intents survive a restart and are scoped to the Gateway's website identity and AL08 generation.
4. Verify the card name, location, identity fingerprint, authenticated contact age and forwarding state in **Connected clients**. The OLED rotates through named cards and shows website state. For a dry run, see the [v0.1.0 bench procedure](LORA_GATEWAY_EXPERIMENTAL_V0_1_0.md#12b-hardware-commissioning-stages-reference).

Website credentials and factory Wi-Fi settings stay in NVS on the Gateway. The firmware uses the ESP-IDF root certificate bundle and waits for SNTP before opening TLS. The firmware API returns connection and save status without returning the credential file, bearer or factory Wi-Fi settings.

## Delivery and recovery

- The website task runs on core 0 at priority 1. It uses one TLS exchange at a time with a 3.5-second I/O timeout and a 10-second deadline checked between exchange steps. It skips cycles below 56,000 bytes of free internal memory or a largest internal block below 24,000 bytes, with rate-limited logging. The AP, storage, and radio tasks continue independently.
- A successful sync schedules the next poll at the server interval, default 60 seconds and bounded to 5–3,600 seconds. Pairing changes request a fresh sync. A validated cache is scoped to the website endpoint and Gateway ID and tagged with the currently active AL08 generation. Changed bindings become active after verified NVS readback. The encoded cache has a 24,000-byte bound and sync responses have a 32 KiB bound. Long card inventories may hit either bound, in which case the prior verified names remain visible and forwarding waits for a successful sync.
- Durable forwarding and radio acknowledgement have independent gates. The radio still ACKs durable samples only after the verified outbox write. The website task uses the vendored Client event builder and advances the existing contiguous cursor through the storage owner after HTTP 201 or 200. Timeouts, 5xx and rate limits retry with backoff. Other 4xx responses hold the record at the cursor and surface its sequence and HTTP status. **Sync now** requests a retry after correction. Latest power telemetry is attempted independently of a parked durable record.
- A wrong reported fingerprint, unbound node or different AL08 generation holds the oldest affected record in the outbox. The first forwarded durable record also pins the Client's website identity to that node for its active AL08 generation. Reusing an old position with another card can leave archived readings held and requires operator reconciliation. Local unassign queues an unbind for the cached card and leaves the AL08 radio credentials valid.
- The dashboard still downloads retained records as CSV. With website credentials installed, only confirmed website acceptance releases them from the outbox. Where the Gateway was provisioned for offline use, the dashboard retains the manual release control.
- The website contract admits node IDs 2–128. A radio-only configuration can have positions outside this range. The website Client list reports authenticated LoRa contact with numeric link metrics, as required by the current server validator.

## Evidence

Use the exact Client and AdaptiveLoRa source pins recorded by `tools/check_vendor.py`. The [website contract](WEBSITE_CONTRACT_V0_2_0.md) defines the three-party validation. Hardware validation requires a real meter and measurements of the LoRa fallback, website deduplication, on-device TLS heap, AP coexistence, brownout recovery and multi-Client behaviour.

## USB serial provisioning

When the dashboard is not reachable (for example a laptop whose security policy blocks the Gateway access point), the same settings can be installed over USB serial at 115200 baud, one command per line. The handlers share `applyWebsiteSettings` and the pairing request with the dashboard, so validation and storage are identical; secrets are wiped from the line buffer and never echoed. Use a terminal that does not toggle DTR/RTS (for example `tools/serial_watch.py`-style access), otherwise opening the port resets the board.

| Command | Effect |
| --- | --- |
| `website-credentials {"schema":1,"endpoint":"https://.../api/iot-gateway","gateway_id":"...","bearer":"..."}` | Installs the downloaded `gateway_credentials.json` (paste it on one line). |
| `website-wifi {"ssid":"...","password":"..."}` | Saves the factory Wi-Fi for the station connection. |
| `website-sync` | Requests a sync now. |
| `website-bind <node 2..128> <device_id>` | Binds an assigned Client to an available website card, like the dashboard's Bind button. |

## Forwarding rules (audit fix, 2026-12-16)

The forwarder works on a window of up to eight unfinished outbox records. 200/201 are forwarded; 400/409/413/415/422 are skipped and counted (shown on the Website tab); 403/404 hold only that record for 60 s; 401/429/5xx/no connection back off for every record. Records of a previous network are skipped because their binding is unknown. A Client without a binding or with a fingerprint mismatch is left out of the window until the next sync, so it never blocks other Clients. The outbox cursor moves only over a contiguous run of finished records.

## Bench record, 2026-12-16

Gateway on COM11 (US_FCC_15_249, 915 MHz, network 25868), development website `midea-jre-iot-dev` 0.13.0-alpha with migration 018. Credentials and factory Wi-Fi installed over USB serial; the website recorded the gateway sync (`firmware` "LoraExperimental v0.2.0", region, frequency) and the binding of node 2 to card `office-001` with RSSI -43 dBm, SNR 12.25 dB. Minimum free internal heap during TLS was about 24 KB (TLS buffers): margin to watch.

The Client (pinned commit in `tools/check_vendor.py`) alternates transports per boot, see contract section 8. With this Gateway held silent in its ROM bootloader, the Client logged the absent Beacon for 10 min, restarted into its Wi-Fi turn and delivered three of three HTTPS heartbeats; the website then recorded `office-001` with `last_transport=wifi`. After the Gateway was reset it resumed beaconing and website sync. For the return, the card was set inactive on the development website; after 10 min without a website success the Client restarted into LoRa, re-synchronised with this Gateway within 30 s and the website refreshed the binding. Reading deduplication with a real meter remains open.
