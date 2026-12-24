# Decisions in force

Each decision that still applies, by topic. The date is the day it was decided or fixed. An entry without a date comes from the first wire-v1 Gateway. Cite a rule by its code. When the owner decides something else, edit the rule in place, change its date and say in the commit what it replaced. How the parts work is in the [reference](../docs/REFERENCE.md).

## Board and images

- `B1` (2026-12-14) The only board is the Heltec WiFi LoRa 32 V3.4 with the V3.2 pin map. The ESP32-C3 gateway is retired. Branch `backup-main` keeps it.
- `B2` (2026-12-14) An image contains one radio stack. Wire v1 and Adaptive-LoRa cannot talk to each other. FRESHNESS is the published scheduler, ROTATION is the control.
- `B3` The flash has one application at `0x20000` and no update over the air. The build removes `boot_app0`, because it would be written over `gw_nvs`. Never use a combined factory image on an installed Gateway.
- `B4` The PlatformIO project is `firmware/`. Host tools, dashboard and documents stay outside it.

## Vendored code

- `V1` (2026-12-14) The Gateway decodes records with the Client's own codec and has no second description of the byte layout. The build stops when a vendored byte differs.
- `V2` (2026-12-14) One local patch is permitted: `board_profile.h` opens 863 to 928 MHz so that `EU_868_SRD` can be provisioned. The Client has the same patch, and `provenance.json` records it.

## Radio

- `R1` Wire v1 keeps its framing, HMAC and 915 MHz default. The default is not a permission to transmit. The [radio rules](../docs/REFERENCE.md#radio-rules-in-indonesia) and the site decide.
- `R2` Channel sensing runs before a POLL and never delays an ACK. A deferred POLL keeps its sequence number. Half of the transmit queue is reserved for ACKs.
- `R3` Channel sensing does not prevent all collisions, because hidden nodes stay hidden. Time slots for wire v1 would need a new protocol version in both repositories.
- `R4` Wire v1 stores 64 sequence numbers ahead and at most 64 sessions. It never evicts a session silently. A damaged sequence store blocks every POLL, and a full one blocks each POLL in a new session, until local recovery. ACKs continue.
- `R5` (2026-12-14) The airtime ledger is in flash. A lease is written and read back before it is used. After a restart the whole lease counts as used and time without power gives no credit. A missing or damaged ledger means a full wait.
- `R6` (2026-12-14) Only the attestation `SILENT_ONE_WINDOW` skips the first wait: the operator confirms that the radio was silent for the whole window. It works only before the first frame of a boot. The airtime rule applies to every later frame.
- `R7` (2026-12-14) FRESHNESS may serve a position late in a full network, up to two sweeps. This is intended.
- `R8` (2026-12-14) The profile `US_FCC_15_247_FHSS` stays unavailable, because the link has no hopping.

## Pairing and identity

- `P1` (2026-12-14) Only AL08 credentials of schema 3 with a payload ceiling of 32 bytes are accepted. Any credential error keeps the radio off.
- `P2` (2026-12-15) The session number of the Gateway never goes back. It is written before the first Beacon of a session, and a copy is in the default NVS in case `alora_nvs` is erased.
- `P3` (2026-12-14) More capacity needs a new network, and every Client must be paired again. Unassigning a Client does not revoke its file.
- `P4` (2026-12-16) A binding counts for one website endpoint, one Gateway ID and one network generation. A record with an unknown or different Client fingerprint goes into quarantine, never to another card.

## Durable records

- `D1` (2026-12-14) The first offer of a durable record is refused. The storage task writes and verifies it. The repeated offer is acknowledged as a duplicate. The Client moves its cursor only then.
- `D2` (2026-12-14) The same identity with other bytes is a conflict. It is refused and never overwrites the stored record.
- `D3` (2026-12-14) Telemetry stays in RAM. It is not a stored record.
- `D4` (2026-12-22) A failed open is repeated every 60 seconds and never formats. Only a partition that is erased completely is formatted.
- `D5` (2026-12-22) A slot counts as lost only after three failed reads: across two boots, or in one boot when the failures last a day. A failed file access never leads to a write into the file. After an hour of failures the files are replaced by verified copies, but never when an unsent record cannot be read (2026-12-24).
- `D6` (2026-12-22) A node is refused when half of the ring holds its unsent records, and earlier when three quarters of the ring are unsent. Records behind a blocked one can move to the end of the ring. The last 8 slots are reserved for this.
- `D7` The wire-v1 archive holds 64 records that are never changed or merged. A full or damaged archive refuses new ones visibly.

## Forwarding to the website

- `F1` (2026-12-16) Accepted means status 200 or 201 with the same event ID. Every other answer keeps the record, except the two refusals in `F2`.
- `F2` (2026-12-23) Only status 400 with `INVALID_IOT_EVENT` and 409 with `EVENT_CONFLICT` can give up a record. Nothing is given up in the first hour after a start. After 5 refused records in a row, of one node or of all, the next ones are kept until the website accepts one.
- `F3` (2026-12-23) Nodes with refused records take turns behind the others.
- `F4` (2026-12-16) A restart can send a record twice. The website removes the repeat by device ID and event ID.
- `F5` (2026-12-22) Records leave quarantine by a matching binding, `website-attach` or `website-discard`. The first fingerprint of a Client also goes to its earlier records without one, if they have the same credential.
- `F6` (2026-12-20) TLS checks the server against the public CA bundle or a private root from `website-ca`. No option turns this off. The server renews its leaf certificate without a change on the Gateway.
- `F7` (2026-12-16) The Client keeps its own HTTPS path. The Gateway does not act as a station on the website, it uses the Gateway API.

## Memory

- `H1` (2026-12-22) Website exchange, enterprise login, pairing and provisioning take turns through `HeapAdmission`.
- `H2` (2026-12-22) A refusal for low memory waits 10 seconds and leaves the network backoff unchanged. The limits are built in `website_heap.h`.
- `H3` (2026-12-17) TLS accepts records of 16 KiB and sends at most 4 KiB. The Adaptive images build their own SDK configuration for this.

## Access and dashboard

- `A1` (2026-12-14) The access point is never open (2026-12-24). Without a stored password an Adaptive image uses a random one for each start and shows it on the display and on USB serial. The dashboard needs no code then. The operator sets a password and an access code and restarts. Network, Clients and credentials come after that. Holding PRG for 3 seconds at power-up clears both. A stored record that cannot be read never begins the first setup: the Gateway uses random values for that start and prints them on USB serial.
- `A2` Every data request and command needs the access code when one is set. The browser keeps it in RAM only.
- `A7` (2026-12-24) Wrong access codes cost time and never lock anyone out: one try every 20 seconds for each address, 4 addresses, no try at a start. A page that is logged in is not affected.
- `A8` (2026-12-24) IP forwarding and NAT stay off in `sdkconfig.adaptive.ini`, as in the Client. `tools/check_sdkconfig.py` refuses an SDK that has them.
- `A3` Flash encryption is not configured. A person with the board can read its keys.
- `A4` The dashboard is one bundled React page. It shows no invented loss rate. Wire v1 has no fixed offline time. The Adaptive page shows a Client as connected for three schedule cycles after its last authenticated packet, at least 5 minutes.
- `A5` (2026-12-15) The Client heartbeat carries status and its fingerprint, never a measurement. A Client without a meter can therefore be connected.
- `A6` (2026-12-15) The OLED reads the published snapshot only. A missing display does not stop the Gateway.

## Documents

- `N1` (2026-12-24) Every figure has the style of the memory heap map, which the owner chose for all future figures: [figure style](figure-style.md). Figures come from `tools/generate_docs.py`. Never edit an SVG by hand.

## Evidence

- `E1` Software checks never replace radio tests. Name the kind of evidence for each claim.
- `E2` (2026-12-22) A new image runs on a bench unit before it replaces a unit in the field.
