# LoRa Gateway technical reference

This document describes how the Gateway firmware works and which limits it keeps. The [manual](MANUAL.md) describes installation and operation. The JSON messages between Gateway and website are in the [website contract](engineering/WEBSITE_CONTRACT_V0_2_0.md).

A Client is an Energy Station board at a meter. Wire v1 calls it a node. Multi-byte values in all record formats are little-endian.

## Architecture

[Fig. 4](#fig-gateway-architecture) shows the tasks, their queues and the hardware that each task owns.

<a id="fig-gateway-architecture"></a>

![Fig. 4. Tasks, queues and hardware of the Gateway](assets/gateway-architecture.svg)

### Images

Each image contains one radio stack.

| Environment | Radio stack | Use |
| --- | --- | --- |
| `heltec_v3_adaptive` | Adaptive-LoRa wire v7, schedule 4, FRESHNESS scheduler | Production. The browser flasher installs this image |
| `heltec_v3_adaptive_rotation` | Same stack, ROTATION scheduler | Comparison of the two schedulers |
| `heltec_v3` | Energy Station wire v1 | Clients that still use wire v1. Default environment of `platformio.ini` |
| `heltec_v3_adaptive_stress` | Same as FRESHNESS, plus a load generator against its own web server | Bench only. Never install it |
| `heltec_v3_wifi_scan` | None | Bench only. Three passive Wi-Fi scans |

### Tasks and ownership of the Adaptive image

| Task | Core | Priority | Owns |
| --- | ---: | ---: | --- |
| `alora-radio` | 1 | 5 | SPI, SX1262, session keys, schedule, acknowledgement, airtime ledger |
| `alora-storage` | 0 | 2 | LittleFS, outbox, bindings, settings and credential writes |
| `gw-website` | 0 | 1 | Sync, uploads, Wi-Fi station and 802.1X login, clock |
| `httpd` | 0 | 1 | Dashboard and local API |
| `oled` | 0 | 1 | Display, one drawing per second |

The stack sizes are in the [memory tables](#memory). These rules hold for the tasks:

- One task owns the SPI bus. The interrupt handler of DIO1 only signals work.
- The radio task never waits for a record write or for HTTP. It looks up records in an index in RAM with a lock that does not wait. When the lock is busy, the answer to the Client is a refusal, and the Client offers the record again.
- HTTP handlers do not touch the radio or the flash. They read a published status copy, which the radio task renews every 500 ms, and they queue bounded commands.
- The storage task writes, reads back and compares each setting and record before it reports success.
- A storage answer that never arrives expires after 30 seconds, so that one lost answer cannot block a record forever.
- The task watchdog supervises the radio task.
- The Arduino main loop only runs the serial console. It is on core 1, because the board definition of PlatformIO sets `ARDUINO_RUNNING_CORE=1`. The option for core 0 in `sdkconfig.adaptive.ini` has no effect on it.

### Storage layout

The flash has 8 MB. The layout has one application slot and no update over the air. `python tools/check_flash_layout.py` checks it after a build.

| Partition | Offset | Size | Content |
| --- | --- | --- | --- |
| `nvs` | 0x9000 | 0x5000 | Wi-Fi driver, access password and code (`gw_access`), copy of the session number (`gw_session`) |
| `gw_nvs` | 0xE000 | 0xB000 | Adaptive: website and Wi-Fi settings (`gw_website`). Wire v1: configuration and sequence banks (`es_gateway`) |
| `phy_init` | 0x19000 | 0x1000 | Radio calibration of the chip |
| `alora_nvs` | 0x1A000 | 0x5000 | LoRa role, credential, session number, airtime ledger, pairing list |
| `factory` | 0x20000 | 0x300000 | Application, at most 3 MiB |
| `archives` | 0x320000 | 0x4E0000 | LittleFS: outbox and bindings in `/alora/`, checkpoint archives of wire v1 |

`tools/pio_flash_guard.py` removes the platform image `boot_app0` from the upload. That image would overwrite `gw_nvs` at 0xE000. Uploads support esptool only.

The Adaptive image formats the file system only when the whole partition is erased. After a failed mount or open it tries again every 60 seconds and does not format. The wire v1 image never formats.

The settings are stored in plain NVS. Flash encryption is not configured. A person with the board and a USB cable can read keys and passwords from the flash.

### Local API

The dashboard is reachable only on the address of the Gateway's own access point. The web server closes a connection from the station network before it reads from it. The connection is HTTP without encryption. When an access code is set, every data and command request needs it in the header `X-Commissioning-Token`.

Without a stored password (first setup) the access point uses WPA2 with a random password of 12 characters, about 59 bits, for this start. The display and the serial output show it. The dashboard then needs no code, but it answers only when the browser opened `192.168.4.1` itself, so that a website cannot use the browser of the operator.

A wrong code costs time (`code_limiter.h`). Each address on the access point earns one try every 20 seconds, beginning with its first contact, and keeps at most 3. Only a wrong code uses a try up. Without a try the answer is 429 with `Retry-After`, and the code is not compared. The Gateway keeps 4 addresses and forgets the one that was silent for the longest time, so all addresses together have at most 4 tries in 20 seconds, about 17,000 a day. A restart begins without a try and gives an attacker nothing. The answer to a correct code carries the header `X-Gateway-Session` with a random value of this start. A page that returns it with the code never waits. Someone on the access point can still disturb the dashboard with many or slow connections, or keep others from logging in with 4 or more addresses at the same time. Radio, storage and uploads are other tasks and continue.

| Route | Adaptive | Wire v1 | Content |
| --- | --- | --- | --- |
| `GET /` | yes | yes | Dashboard, included in the firmware |
| `GET /api/status` | yes | yes | Status, counters and Clients |
| `POST /api/command` | yes | yes | One command as JSON |
| `GET /api/logs` | yes | yes | Event log, 32 lines of 112 bytes, lost at a restart |
| `GET /api/records?after=N` | yes | no | 16 stored records after sequence N. `unread` marks a waiting record that could not be read |
| `GET /api/pairing` | yes | no | Profiles, capacity and positions |
| `GET /api/website/candidates` | yes | no | Website cards that can be bound |
| `GET /api/archives`, `/api/archive?slot=N` | no | yes | List and content of checkpoint archives |

The access point accepts 4 devices. The web server has 7 sockets with a limit of 8 seconds for each send and receive. The body of an Adaptive command is at most 8,704 bytes, and a body above 1,024 bytes needs the shared memory turn. The body of a wire v1 command is at most 1,536 bytes.

## Adaptive-LoRa

The radio protocol is the Adaptive-LoRa library, version 0.3.0-alpha.1, wire v7 and schedule 4. The Client compiles the same files. The Gateway also compiles `lora_app_payload.h` of the Client, so there is one decoder for the payload. The build stops when a byte of these vendored files differs from the recorded hash.

### Radio parameters

| Parameter | Value |
| --- | --- |
| Bandwidth | 125 kHz |
| Spreading factor | SF9 for control frames, SF7 to SF10 for data, SF10 for the Request of a Client that is hard to hear |
| Coding rate, preamble, sync word | 4/5, 8 symbols, 0x12 |
| Header, CRC | Explicit header, CRC on |
| Frequency and power | From the network that the wizard creates |
| Board range | 863 to 928 MHz, -9 to 22 dBm |
| Packet | 28-byte header, at most 237 bytes with security |
| Application payload | At most 32 bytes |

The library limits the board to 902 to 928 MHz. A local patch in `board_profile.h` extends this to 863 MHz for the profile `EU_868_SRD`. The Client has the same patch. The [radio rules](#radio-rules-in-indonesia) list the profiles.

### Schedule

The Gateway starts one frame every 15 seconds. A frame serves up to 8 registered positions:

1. The Gateway sends a signed Beacon with the list of positions.
2. Each listed Client sends a Request in its slot.
3. The Gateway sends a Grant.
4. The Clients send DATA in their slots.
5. The Gateway answers with a signed bitmap that has one bit for each accepted DATA. Up to 4 retry slots follow for Clients without a bit.

One network has 1 to 128 positions. The wizard shows the largest capacity that the selected profile allows.

### Schedulers

ROTATION visits the positions in order. FRESHNESS chooses the positions for which a visit is expected to reduce the age of the data most, and learns this from earlier visits. A position that was not visited for two rotation sweeps is taken first.

In a full network of 128 positions, FRESHNESS can leave some positions unserved for up to two sweeps after a start. This is about 22 minutes with SF7. A host simulation with seed 228 shows it: after one sweep 11 of 128 positions were not served, after two sweeps none.

### Identity and security

- The Gateway signs its control frames with P-256. Payloads are encrypted and authenticated with AES-CCM. Each Client has its own key.
- The credential has the format AL08. The Gateway record has 12 + 16 + 32 + 16 × N + 32 bytes for N Clients: header, generation, private key, Client keys and digest of the radio profile.
- The digest covers frequency, power, profile and payload limit. A change on one side only makes the credential invalid with `security_profile_mismatch`, and the radio stays off.
- The Gateway accepts only a schema 3 Gateway role with an AL08 record and a payload limit of 32. It checks the credential in RAM before it writes to flash. Any error keeps the radio off with the state `NO_VALID_CREDENTIALS`.
- Networks from the wizard use Gateway ID 1. The Client at position P, counted from 0, has the ID P + 2.
- The website accepts Client IDs 2 to 128.
- The Gateway increases its session number and stores it before the first Beacon of each session. A copy is in the partition `nvs`. The number never moves backwards, because Clients refuse an older session.
- Unassigning a position does not revoke the key. Only another network invalidates a Client file.

### Application records

Each payload starts with 0x4D, version 1 and the kind. Times are UTC. The day is the number of the day in WIB (UTC+7).

| Kind | Length | Bytes after the first three |
| --- | ---: | --- |
| 1 Power checkpoint | 17 | 3 meter profile, 4 checkpoint index, 5 to 6 day, 7 start offset in s, 8 capture offset in s, 9 to 16 energy in kWh (binary64) |
| 2 Live power | 25 or 29 | 3 meter profile, 4 flag for current, 5 to 8 boot ID, 9 to 12 sequence, 13 to 16 capture time, 17 to 24 energy in kWh (binary64), 25 to 28 current in A (binary32) |
| 3 Gas hourly | 32 | 3 hour, 4 to 5 day, 6 start offset in s, 7 capture offset in s, 8 to 15 totalizer in Nm³ (binary64), then binary32: 16 temperature in °C, 20 pressure in kPa, 24 actual flow in m³/h, 28 standard flow in Nm³/h |
| 4 Station status | 13 or 17 | 3 meter profile or 0, 4 flags, 5 to 8 boot ID, 9 to 12 sequence, 13 to 16 device fingerprint |

The flags of a station status are 1 meter online, 2 reading fresh, 4 clock valid and 8 HTTPS online. The fingerprint is the CRC-32 of the device ID. A status with 13 bytes, or with fingerprint 0, has no fingerprint. A status never contains a reading and never changes the last energy value.

The Client scales the reading. The Gateway does not apply a PT or CT ratio. A missing value stays missing: `null` in the API and a dash on the dashboard, never zero. The Gateway stores its own session number and uptime next to the capture time of the Client.

### Acknowledgement and durability

Power checkpoints and gas hourly records are durable records. The acknowledgement of a durable record means that the record was written to flash and read back.

1. The Client offers a record. The Gateway puts it into the storage queue and refuses it. The Client sees `MISSING` and keeps the record.
2. The storage task writes the record, reads it back, compares it and adds it to the index.
3. The Client offers the same bytes again after 15 seconds. The Gateway finds them in the index and acknowledges them.

A durable record therefore needs at least two turns of its Client. In large networks this halves the number of durable records per hour.

- The identity of a durable record is Client ID, kind, meter profile, day, checkpoint index or hour, the low byte of the credential generation, and the device fingerprint. The same reading with another fingerprint is a separate record.
- The same identity with the same bytes is a duplicate and is acknowledged again.
- The same identity with other bytes is a conflict. The Gateway refuses it and never overwrites the stored record. The Client continues to offer it and sends nothing else over LoRa, so an operator has to decide.
- A full queue, a busy index, a storage error, a full outbox or a full quota is a refusal. The Client sees `MISSING`, not `NOT_ADMITTED`, so it never stops after repeated refusals. The record stays on the Client.
- Live power and station status are acknowledged when they arrive and are kept in RAM only. An older live value never replaces a later one.

The dashboard shows the last decision per Client:

| Reason | Meaning |
| --- | --- |
| `durable_queued_refused_until_verified` | First offer. The record waits for the flash write |
| `durable_verified_ack` | The record is in flash and acknowledged |
| `durable_write_pending`, `index_busy` | The write is not finished, or the index is in use. The Client tries again |
| `durable_conflict_refused` | Same identity, other bytes |
| `storage_queue_full`, `storage_offline`, `store_failed` | Storage did not take the record |
| `quota_not_admitted` | This Client has too many records that were not sent |
| `invalid_application_bytes`, `unregistered_source` | The payload or the sender is not valid |
| `telemetry_accepted`, `telemetry_older_kept_newer`, `telemetry_repeat` | Live value |
| `status_accepted`, `status_repeat` | Station status |

### Airtime ledger

A profile with a duty cycle allows 1 % in one hour, which is 36 seconds of transmission. The Gateway stores its use in flash, so that a restart cannot reset the limit.

- The hour is divided into 64 parts, and the ledger keeps 65. A frame starts only when the hourly limit and the stored reserve cover its longest possible duration.
- The reserve covers 2 seconds for the transmit watchdog and up to 2 seconds above the frame. The Gateway writes and reads back the next reserve before it uses it.
- After a restart the whole stored reserve counts as used. Time without power does not count as waiting time.
- When the ledger is missing, damaged or belongs to another network, the hour counts as fully used. The first transmission then follows after about 61 minutes.
- During a wait the Gateway stores the progress once a minute.
- An operator can skip the wait only before the first transmission since the start, with the statement that this radio was silent for one hour. A false statement can exceed the legal limit.

The ledger covers the Adaptive images only. The wire v1 image does not write to it.

### Radio states

| State | Meaning |
| --- | --- |
| `STARTING`, `RADIO_INITIALIZING` | Start of the runtime and of the SX1262 |
| `NO_VALID_CREDENTIALS` | No network is stored, or it is not valid. The radio is off |
| `RADIO_RECOVERY` | The radio failed. The next attempt follows after 30 seconds |
| `WAITING_FOR_AIRTIME` | The duty cycle does not allow a frame yet. This is not a radio failure |
| `BEACONING_NO_CLIENT_YET` | The Gateway transmits and no Client was authenticated since the start |
| `ONLINE` | A Client was authenticated in the last 5 minutes |
| `STALE` | Clients were authenticated earlier, but none in the last 5 minutes |

The dashboard shows a Client as connected for 5 minutes after its last authenticated packet, or for three cycles of the network if that is longer. A Client without readings sends a status every 2 minutes.

## Record delivery

The outbox keeps durable records until the website has accepted them. [Fig. 3](MANUAL.md#fig-record-delivery) in the manual shows the path. The rules here are the behaviour of the Gateway. The messages and the duties of the website are in the [contract](engineering/WEBSITE_CONTRACT_V0_2_0.md).

### Outbox

`/alora/outbox.bin` is a ring of 2,048 slots with 64 bytes each.

| Bytes | Content |
| --- | --- |
| 0 to 3 | `G`, `W`, slot version 2, payload length |
| 4 to 7 | Sequence |
| 8 to 9 | Client ID |
| 10 to 13 | Credential generation |
| 14 to 17 | Gateway session |
| 18 to 21 | Gateway uptime in seconds |
| 22 to 53 | Payload as received |
| 54 to 57 | Device fingerprint, 0 when unknown |
| 58 to 61 | CRC-32 of bytes 0 to 57 |
| 62 to 63 | Zero |

Slots of version 1 have the CRC at byte 54 and no fingerprint. The Gateway still reads them.

`/alora/outbox.state` stores the result of each record in rows of 16 bytes. `/alora/last` stores the last sequence, and `/alora/consumed` the release cursor. The cursor moves over a continuous row of records that were accepted, rejected by the website, discarded by an operator or confirmed as lost. A slot can be used again only behind the cursor.

| Limit | Value | Reason |
| --- | --- | --- |
| Records of one Client that were not sent | 1,024 | One Client cannot fill the ring |
| Limit for a Client while 1,536 records of all Clients were not sent | 33 | The other Clients keep their place |
| Slots kept free | 8 | Copies during a move |
| Hourly warning in the event log | From 512 records not sent, or 1,792 slots in use | Early notice |

### Moving records out of a full ring

One record that cannot be sent holds all finished records behind it. When 1,792 slots are in use and at least 64 finished records wait behind such records, the storage task copies up to 8 of them to the end of the ring. It verifies each copy before it discards the original. A power failure in between can leave a record twice, and the website accepts the repeat. A ring that is completely full cannot move a record. An operator then has to attach or discard the held records.

### Damaged data

- A slot counts as lost only after three failed reads in at least two starts, or after one day of failed reads in one start. The dashboard shows the number of lost records.
- A read or write error of the file system leaves the record pending.
- A damaged block pointer in the ring file, for which LittleFS has no checksum, can make slots unreadable or impossible to write for ever, and it is not repaired: a copy of the file during returning flash errors could take the whole outbox offline.
- After failed writes or erases of the flash LittleFS keeps the failed bytes in its cache. When such errors come back within a few writes, an acknowledged record can be missing after a restart. A model of the storage found no such case in 25,710 sampled cases, but it did not try every pair of errors. Power cuts alone do not cause it. A new mount after a failed write removes the cause and is not built yet.
- A state row with a wrong CRC is written again as empty after three scans. Its record is sent again.
- The Gateway creates the ring only when the file is missing and no cursor or last sequence exists. A short file is created again only when it contains zeros and none of the other files exists. In every other case the outbox stays offline and the file stays as it is.
- The state file has no second copy. The scan of a large ring is not divided over several turns of the storage task, so slow flash can delay an admission.

A record can still be lost after its acknowledgement when the flash damages a verified slot or the board is destroyed.

### Identity and quarantine

A record is sent only for the website card whose fingerprint equals the fingerprint of the record. Otherwise the Gateway keeps the record in quarantine and never sends it under another card. The record continues to use a slot.

- `record_identity_mismatch`: the fingerprint is 0 or belongs to another device, or the record comes from an earlier network.
- `record_profile_mismatch`: the reading does not fit the meter profile of the card. The Gateway checks these records again after a restart and after each change of the bindings. It releases a record when fingerprint, network and profile of the current card all fit.

When a Client reports its first fingerprint under a credential, its records without a fingerprint from the same credential receive that fingerprint. The event log names the Client and the number of records.

The Gateway cannot detect two cases. In the first, a Client moves to another meter with the same profile, keeps its credential and has not reported a status before the move. Its earlier records then go to the card of the other meter. Provision new credentials when a Client moves, or let it report its status once before the move.

In the second, a Client gets another card, keeps its credential, and its first status after the start is lost on the air. The Gateway then gives its next records the earlier fingerprint, until a status arrives. When the earlier card is still bound, these records go to that card. When the new card is bound already, they go into quarantine. Therefore change the card of the position before the Client starts with the new card, and look at the quarantine afterwards.

### Sync and binding

The website task runs one HTTPS exchange at a time. A sync reports the Clients and receives the bindings and up to 16 free cards. The website sets the interval between 5 and 3,600 seconds, with 60 seconds as default. The storage task stores the bindings in `/alora/website.cache` and verifies them before they are used. They belong to one endpoint, one Gateway ID and one network. A binding row that cannot be read is skipped and counted in `skippedBindings`. Its Client keeps the earlier binding.

Pairing requests are stored before they are sent, so they survive a restart. While the bindings are not loaded or the row of a Client cannot be read, the Gateway keeps its request and refuses to unassign it with `website_binding_not_known`. When a request cannot hold all Clients, the next sync starts with those that were left out.

### Answers of the website

The Gateway looks at 8 records at a time and sends one record per request. It alternates between durable records and live values.

| Answer | Action |
| --- | --- |
| 200 or 201 with the event ID of the record | Accepted. The record is finished |
| 400 `INVALID_IOT_EVENT`, 409 `EVENT_CONFLICT` | Rejected. The record is finished and counted, with the exceptions below |
| 425 `IOT_EVENT_TOO_EARLY` | Hold the record, at least for `Retry-After` |
| 403, 404, 503 `IOT_GAS_NOT_READY` | Hold the Client until the next successful sync |
| Other 4xx except 401, 408 and 429 | Hold the record. Never give it up |
| 401, 408, 429, other 5xx, no answer, invalid receipt | Try again later for the whole Gateway |

The Gateway gives up a record only when the website refused exactly this record and accepts others:

- In the first hour after a start no record is given up, because the counters are in RAM.
- After 5 records of one Client were given up in a row, or 5 different records of any Clients were refused in a row, further refused records are held until the website accepts one.
- After 3 server errors, a record is held as soon as the website accepts another one.
- Clients with refused records take turns after the other Clients. Good records of such a Client can wait for days behind many refused ones.

| Delay | Start | Limit |
| --- | --- | --- |
| Hold of one record | 60 s | 900 s |
| Try again after a path or server error | 2 s | 300 s |
| Refusing Clients after 5 refusals in a row | 2 s | 300 s |
| Not enough memory | 10 s | 10 s |

The delays double, except the one for memory. `Retry-After` is read as a number of seconds, and an unreadable value is ignored. It can make the wait of a path or of one record longer than the limit in the table, but never longer than 3,600 s (`Backoff::kLongestWait`). A failed sync does not use it and follows its own backoff. It never makes the wait of refusing Clients longer, so their good records go on.

A lost answer or a restart can send a record twice. The website recognises it by device ID and event ID. Live values are sent only while the fingerprint matches the card, and a lost live value is not repeated.

### Connection limits

| Item | Limit |
| --- | --- |
| Endpoint | `https://host[:port]/api/iot-gateway`, port 1 to 65535 without leading zeros |
| Trust | Public certificate bundle of ESP-IDF, or one private root CA of at most 4,096 bytes |
| Wait for one read or write | 3.5 s |
| Whole exchange | 10 s |
| Sync request | 32 KiB |
| Answer to an upload | 1,024 bytes |

The Gateway checks the certificate against the host and its validity dates.

### Clock

HTTPS needs a valid time. The Gateway asks the saved time server, then the server from DHCP, then `pool.ntp.org` and `time.google.com`. It uses three of them at a time. It refuses a time earlier than one day before the build date, a time more than ten years after it, and a time more than one day behind a time that the website confirmed. It then tries the next source. Before the first valid time, only the certificate check of the 802.1X login uses the build date.

### Factory Wi-Fi

The access point and the station share one 2.4 GHz radio. The access point follows the channel of the factory network.

The station supports WPA2-Personal and WPA2-Enterprise with PEAP and MSCHAPv2. An Enterprise profile has priority, and the Personal network is the fallback. These rules protect the account:

- The Gateway sends no password before it has checked the certificate of the RADIUS server. A CA certificate is checked with its chain and the optional server domain. Any other certificate is pinned by its SHA-256 and must be inside its validity dates.
- Without a server domain, every certificate of the stored CA is accepted.
- Only a failure after the TLS tunnel opened counts as a wrong password. After 3 such failures the login is locked until a restart or another profile. The count is in RAM, so every restart allows 3 more attempts.
- A failed login is repeated after 30 seconds. The delay doubles up to 900 seconds with a random part. One login may take 40 seconds.
- The Personal fallback is repeated after 15 seconds, doubling up to 300 seconds.
- The Gateway asks the driver at most every 3 seconds whether it is still connected. A lost connection without an event is found this way.

## Wire v1

The image `heltec_v3` speaks Energy Station wire v1 with raw LoRa packets. It has no website connection and no encryption. A 16-byte tag authenticates each packet. The website functions, the outbox and the pairing wizard belong to the Adaptive images.

### Packet

| Bytes | Content |
| --- | --- |
| 0 to 3 | `E`, `S`, version 1, type |
| 4 to 9 | Network, source, destination, 2 bytes each |
| 10, 11 | Payload length (at most 112), zero |
| 12 to 15 | Sequence |
| 16 to 23 | Session |
| 24 onwards | Payload |
| Last 16 | First 16 bytes of HMAC-SHA256 over header and payload |

| Type | Payload |
| --- | --- |
| 1 HELLO | 24 bytes: schema 3, capabilities, version text |
| 2 ACK | 1 byte: acknowledged type. Session and sequence are those of the packet |
| 3 TELEMETRY | 32 bytes: 0 sequence of the POLL or 0, 4 UTC, 8 age of the sample in ms, 12 flags, 13 meter profile, 14 meter ID, 16 day, 20 revision, 24 energy in kWh (binary64) |
| 4 POLL | 5 bytes: mode (0 live, 1 checkpoint), day |
| 5 CHECKPOINT | 0 sequence of the POLL, 4 day, 8 offset, 10 total 446, then 1 to 100 bytes of the record |

Flag 1 in byte 12 marks a valid energy value, and flag 2 a valid UTC. The node scales the energy and clears flag 1 when the sample is older than 15 seconds. The public test vector is [lora-v1-vector.json](lora-v1-vector.json). The firmware refuses its key as a node key.

The checkpoint record of schema 3 has 446 bytes: a 24-byte header, ten points of 42 bytes and a CRC-16 with the Modbus polynomial. The points belong to 06:00, 06:30, 07:00, 07:30, 08:00, 17:00, 17:30, 18:00, 18:30 and 19:00 WIB. The Gateway checks day, times, profile, ratios, reserved fields and energy before it stores the record. Profile IDs never change their meaning. Profile 6 is Schneider PM5100 with delivered energy, and profile 7 is Schneider PM5110 with delivered and received energy.

### Sessions and POLL

[Fig. 5](#fig-poll-sequence) shows a request for a live value and its answer.

<a id="fig-poll-sequence"></a>

![Fig. 5. One POLL and its answer](assets/poll-sequence.svg)

- A node starts with a random session and sends HELLO. The Gateway answers with ACK and treats the session as a candidate. It accepts the session only after the node has answered a POLL in it. A recorded HELLO therefore cannot replace a working session. A node can open one candidate every 120 seconds.
- A POLL reads the last sample of the node. It does not start a Modbus request. The node answers with data and sends no ACK for the POLL.
- The Gateway reserves sequences in flash in blocks of 64 before it sends a POLL. After a restart it skips the rest of the block. When the sequence bank is damaged or all 64 session entries are used, POLL stops. An old sequence is never used again.
- A POLL that was sent is not repeated. Another request uses another sequence.
- An ACK confirms that the packet was received. It does not confirm that a checkpoint is in flash. Request the day again after a power failure.
- The protocol has no answer for a day that does not exist. The request ends with a timeout, which can take several minutes with a high spreading factor.
- Duplicates are acknowledged again and stored once. The replay window has 16 entries per session.

The Gateway asks by itself when the last live value of a node is one hour and two minutes old, or 5 minutes old if it contained no valid energy. It waits 45 seconds between two such requests and 5 minutes before it asks the same node again.

### Channel access

[Fig. 6](#fig-channel-access) shows how the Gateway checks the channel before a POLL.

<a id="fig-channel-access"></a>

![Fig. 6. Access to the shared channel](assets/channel-access.svg)

The SX1262 listens for LoRa activity (CAD) before each POLL. When the channel is busy, the same POLL waits for 300 ms plus a random time and keeps its sequence. The random range is 1.6 seconds after the first busy check and doubles, up to 12 seconds. ACK packets skip this check, because the node is waiting for them.

CAD does not prevent all collisions. Two nodes that cannot hear each other can transmit at the same time. Equal report intervals do not create time slots. The protocol has no time slots, no frequency hopping and no repeater.

After each packet the Gateway waits 100 times the airtime of that packet, so that it uses at most 1 %. The count starts again after a restart. An ACK of 41 bytes takes 87.296 ms and a TELEMETRY of 72 bytes 133.376 ms with SF7 and 125 kHz. Four nodes with one report per minute need about 0.58 % for ACK packets alone.

### Limits of wire v1

| Item | Limit |
| --- | --- |
| Nodes in the inventory | 16. This is not a measured network capacity |
| Transmit queue | 32, of which 16 are reserved for ACK |
| Checkpoint transfers at a time | 1 |
| Stored checkpoint records | 64. A full store refuses more records and never overwrites one |
| Radio range of the configuration | 803 to 930 MHz, 0 to 22 dBm, SF7 to SF12, bandwidth 125, 250 or 500 kHz, coding rate 4/5 to 4/8, preamble 8 to 64 |
| Default | 915 MHz, 125 kHz, SF7, 4/5, preamble 8, sync word 0x12, 14 dBm, radio disabled |

The protocol has no command to change a node ID, the radio settings, the clock or a meter register, and none to restart a node.

### Compatibility with the Client

CI compiles the packet code against two Client revisions with wire v1: `a0e48ba9c1756e655318168d01ffaed10c151ec7` (firmware 3.5.0) and `737cfff590c0cbea33895df17c3e3ffc06449e15`. Other revisions need their own test. The firmware version of a Client is not the protocol version. Both sides need the same network, key and radio settings. The Adaptive images use the pin in [Dependencies](#dependencies).

## Memory

<a id="memory"></a>

The Heltec V3.4 has no external RAM. Program code, caches, LoRa, stored records, web pages, Wi-Fi and HTTPS share the 512 KiB inside the ESP32-S3. The numbers belong to the image `heltec_v3_adaptive`. [Fig. 7](#fig-memory-map) shows where the areas are.

<a id="fig-memory-map"></a>

![Fig. 7. Address map of the internal RAM, to scale](assets/memory-map.svg)

<!-- memory:areas -->

| Area | Bytes | Notes |
| --- | ---: | --- |
| Program code in RAM | 73 984 | code that must run while flash is busy |
| Static data | 106 274 | `.data` and `.bss` |
| Heap area 1, main RAM | 235 240 | largest area |
| Heap area 2, reused boot ROM area | 26 864 |  |
| Heap area 3, separate SRAM | 32 768 |  |
| Heap area 4, RTC fast RAM | 756 | no DMA |
| RTC slow RAM, in use | 7 272 | tables of cards and nodes, kept out of the main RAM |
| Caches | 49 152 | 16 KiB instructions, 32 KiB data |

<!-- /memory -->

One allocation has to fit into one heap area. The firmware therefore checks the free heap and the largest free block.

The last column of the following tables names the source of a number. "Linked firmware" is the size in the build. "Source code" is a constant in the source or the SDK. "Bench board" is a measurement on a board.

[Fig. 8](#fig-memory-blocks) shows all blocks by size. The hatched block is heap that is in use without a known owner, because the Wi-Fi driver does not report its allocations.

<a id="fig-memory-blocks"></a>

![Fig. 8. Use of the internal RAM, grouped by core](assets/memory-blocks.svg)

<!-- memory:static -->

| Block | Bytes | Core | Used for | Source of the number |
| --- | ---: | --- | --- | --- |
| Record index | 33 856 | 0 and 1 | Finds every stored record without reading flash. Core 0 changes it, the radio looks up | linked firmware |
| Log of the last events | 3 584 | 0 and 1 | Text shown on the dashboard | linked firmware |
| Upload state per node | 2 064 | 0 | Next record, holds and refusals of each node | linked firmware |
| Binding check copy | 1 556 | 0 | Read back from flash before a new binding is used | linked firmware |
| Gateway status, writer and shared copy | 1 136 | 0 and 1 | Written by the radio, copied by the other tasks under a lock | linked firmware |
| Gateway status, reader copies | 1 136 | 0 | Dashboard and screen | linked firmware |
| Record page | 1 108 | 0 | 16 records for the dashboard, written by the storage task | linked firmware |
| Console input and status | 1 088 | 1 | Serial console | linked firmware |
| Page buffer | 1 024 | 0 | Every page and the log leave through it | linked firmware |

<!-- /memory -->

[Fig. 9](#fig-memory-cores) shows the tasks. The radio task runs on the other core than the network and flash tasks, so a slow upload does not delay a radio slot.

<a id="fig-memory-cores"></a>

![Fig. 9. Tasks of the two cores, their stacks and the memory they share](assets/memory-cores.svg)

<!-- memory:tasks -->

| Block | Bytes | Core | Used for | Source of the number |
| --- | ---: | --- | --- | --- |
| alora-radio | 12 288 | 1 | LoRa schedule, encryption, radio | source code |
| gw-website | 9 216 | 0 | Sync and uploads over HTTPS, Wi-Fi login | source code |
| httpd | 9 216 | 0 | Dashboard | source code |
| esp_timer | 8 704 | 0 | Timer callbacks | source code |
| loopTask | 8 192 | 1 | Serial console | source code |
| alora-storage | 8 192 | 0 | Writes and reads records in flash | source code |
| wifi | 6 656 | 0 | Wi-Fi driver | source code |
| sys_evt | 4 608 | 0 | Wi-Fi and IP events | source code |
| tcpip | 4 608 | 0 | TCP/IP stack | source code |
| oled | 4 096 | 0 | Screen | source code |
| arduino_events | 4 096 | 1 | Event handlers of the framework | source code |
| Tmr Svc | 3 120 | 0 and 1 | Software timers of FreeRTOS | source code |
| ipc0 | 2 048 | 0 | Calls from core 1 to core 0 | source code |
| ipc1 | 2 048 | 1 | Calls from core 0 to core 1 | source code |
| idle0 | 1 024 | 0 | Idle task and watchdog | source code |
| idle1 | 1 024 | 1 | Idle task | source code |

<!-- /memory -->

<!-- memory:queues -->

| Block | Bytes | Core | Used for | Source of the number |
| --- | ---: | --- | --- | --- |
| Storage jobs | 624 | 0 and 1 | Six jobs, core 1 to core 0 | linked firmware |
| Finished jobs | 128 | 0 and 1 | Eight results, core 0 to core 1 | linked firmware |

<!-- /memory -->

These blocks are allocated once at the start:

<!-- memory:heap -->

| Block | Bytes | Core | Used for | Source of the number |
| --- | ---: | --- | --- | --- |
| LoRa runtime | 32 408 | 1 | Radio driver, session keys and schedule | linked firmware |
| Wi-Fi buffers, fixed | 25 600 | SDK | 8 receive and 8 transmit buffers of the driver | source code |
| Client table and its copy | 3 840 | 0 and 1 | 240 bytes per Client, twice. The size here is for eight Clients | linked firmware |
| Screen buffer | 1 024 | 0 | 128 x 64 pixels | source code |

<!-- /memory -->

These blocks exist only while a function is in use:

<!-- memory:optional -->

| Block | Bytes | Core | Used for | Source of the number |
| --- | ---: | --- | --- | --- |
| Cards offered by the website | 14 528 | 0 | Until they are bound. Dropped when memory is short | source code |
| Enterprise Wi-Fi login state | 10 000 | 0 | While an 802.1X profile is in use, includes the task wpa2T | bench board |
| Website certificate | 4 096 | 0 | Only with a private root CA | source code |
| Login certificate | 4 096 | 0 | Only with a CA for the RADIUS server | source code |

<!-- /memory -->

### Shared turn and limits

Website exchanges, 802.1X logins, pairing and provisioning files need a large part of the heap for a short time. They share one turn (`heap_admission.h`), so two of them do not run together. A pairing request waits up to 4 seconds for the turn and then receives 503. [Fig. 10](#fig-memory-overlap) compares the users with the free heap.

<a id="fig-memory-overlap"></a>

![Fig. 10. Temporary heap users compared with the free heap](assets/memory-overlap.svg)

| Limit in `website_heap.h` | Bytes | Reason |
| --- | ---: | --- |
| Free heap for an exchange | 50,176 | 37 KiB for the peak of an HTTPS session, measured on a Heltec V3.4 with the Client firmware, and 12 KiB for the other tasks |
| Largest block for a sync | 17,396 | One full TLS record of 16 KiB |
| Largest block for an upload | 12,276 | The largest single request with a short answer is below 5 KB. The rest is a margin |
| Free heap in blocks of at least 2,600 | 26,624 | Many small pieces cannot hold a certificate check. 24,576 bytes from tests on a computer and 2 KiB for the socket |

- A refusal for low memory sends nothing and is not a network failure. The record stays in flash, and the next attempt follows after 10 seconds.
- When only the largest block is too small for 10 minutes, the Gateway tries once a minute with the limit of an upload. `/api/status` counts these attempts in `syncRescues`.
- The list of free cards is dropped first when memory is short. The bindings stay.
- The status page and the log leave through one buffer of 1 KiB, so their length does not matter.
- A login that the RADIUS server or the access point starts by itself cannot wait for the turn. Together with an exchange, a page, an open file and full receive buffers it can need about 7 KB more than there is. This value is calculated. By design the exchange or the login then fails and is repeated.

### One HTTPS session

[Fig. 11](#fig-memory-tls) shows the heap over one session. The certificate chain of the server decides the peak.

<a id="fig-memory-tls"></a>

![Fig. 11. Heap use of one HTTPS session](assets/memory-tls.svg)

| Certificate chain | Peak, short answer | Open session | Peak, answer of 16,000 bytes |
| --- | ---: | ---: | ---: |
| Private, EC P-256 | 13,524 | 6,252 | 23,612 |
| Private, RSA-2048 | 15,236 | 7,956 | 25,328 |
| Private, RSA-4096 root and RSA-2048 server | 19,920 | 9,336 | 26,696 |
| Private, RSA-4096 | 20,688 | 10,132 | 27,504 |
| Public, RSA | 22,728 | 9,420 | 26,776 |
| Public, ECDSA | 21,052 | 7,976 | 25,336 |

These bytes were measured on a computer with the SDK sources and cover the TLS library only. The HTTP client adds about 2,300 bytes. The largest single request is 4,770 bytes with a short answer and 16,458 bytes when the answer fills a 16 KiB record.

### Values of a bench board

One Heltec V3.4 ran v0.3.1 with an 802.1X login for 26 minutes on 2026-12-23.

| Value | Bytes |
| --- | ---: |
| Free heap between exchanges | 80,096 |
| Largest free block | 31,732 |
| Lowest free heap since the start, during a sync | 42,552 |
| Lowest free heap during an 802.1X login | 62,788 |
| Stack never used, radio | 5,980 |
| Stack never used, storage | 2,004 |
| Stack never used, website | 3,780 |
| Stack never used, web server | 8,036 |
| Stack never used, main loop | 5,036 |

Without 802.1X the free heap is calculated as 87,000 bytes. The SDK adds the lowest values of the heap areas even when they occurred at different times. The lowest free heap is therefore a lower bound.

### Keeping the numbers correct

`docs/memory/budget.json` contains the blocks, `docs/memory/measured.json` the sizes of a build and `docs/memory/tls-session.json` the session curve. After a change of static data, stacks or queues, build the Adaptive image and run this in the **computer terminal**:

```sh
python tools/memory_docs.py measure firmware/.pio/build/heltec_v3_adaptive/firmware.elf firmware/.pio/build/heltec_v3_adaptive/firmware.map
python tools/generate_docs.py
```

The tool stops when a stack, queue or limit in the source differs from the file. `tools/check_stack.py` stops a build in CI when a task keeps less than 1 KiB of reserve.

## Radio rules in Indonesia

Regulation Permenkomdigi 2/2025, Annex II, describes this class for LPWAN. Read the complete regulation and the equipment requirements before an installation.

| Parameter | Value |
| --- | --- |
| Band | 920 to 923 MHz |
| Channel bandwidth | At most 250 kHz |
| Duty cycle | 1 % uplink and 1 % downlink |
| EIRP of the Gateway | At most 400 mW (26 dBm) |
| EIRP of a node | At most 100 mW (20 dBm) |

EIRP in dBm is the transmit power in dBm, plus the antenna gain in dBi, minus the loss of cable and connectors in dB. For example, 14 dBm with a 6 dBi antenna and 1 dB loss gives 19 dBm.

The default of 915 MHz is a software setting. It is not a permission to transmit. The firmware does not certify an installation. The operator is responsible for frequency, power, antenna, filter and equipment approval.

The Adaptive images refuse a network outside the limits of its profile. They add 1 dB to the selected power as a reserve, because the output power of the board was not measured.

| Profile | Band in MHz | EIRP limit Gateway / Client | Duty cycle | Note |
| --- | --- | --- | --- | --- |
| `ID_920_923` | 920 to 923 | 26 / 20 dBm | 1 % per hour | The Gateway needs a band filter for 920 to 923 MHz |
| `US_FCC_15_249` | 902 to 928 | -1.3 / -1.3 dBm | None | |
| `EU_868_SRD` | 868.0 to 868.6 | 16.1 / 16.1 dBm | 1 % per hour | |
| `US_FCC_15_247_FHSS` | 902 to 928 | 36 / 36 dBm | None | Not available. The firmware uses one channel and cannot hop |

## Dependencies

| Component | Version | Licence |
| --- | --- | --- |
| PlatformIO Core | 6.1.19 | Apache-2.0 |
| pioarduino `platform-espressif32` | 55.03.311 | Apache-2.0 |
| Arduino-ESP32 | 3.3.11 | LGPL-2.1-or-later |
| ESP-IDF | 5.5.5 | Apache-2.0 |
| Xtensa GCC | esp-14.2.0_20260121 | GPL with runtime exception |
| RadioLib | 7.8.1 | MIT |
| ArduinoJson | 7.3.1 | MIT |
| Adafruit SSD1306, GFX, BusIO | 2.5.13, 1.11.11, 1.17.0 | BSD, BSD, MIT |
| React, React DOM | 18.3.1 | MIT |
| ESP Web Tools (browser flasher), unchanged copy | 10.5.2 | Apache-2.0 |
| esbuild, jsdom (computer only) | 0.25.12, 26.1.0 | MIT |
| Adaptive-LoRa, vendored | `c95ee94bd9d8a8faf2d600e053f406cc01cbeabe` | GPL-3.0-only |
| Client headers (`StationContract`), vendored | `d7ede3140f594f2282fabe1e14e677088a3d867a` (4.2.0-rc.17) | GPL-3.0-only |

Never edit the vendored folders by hand. `python tools/check_vendor.py --self-test` compares every file with its hash. Run the radio and compatibility tests again before you change RadioLib.

### SDK options of the Adaptive images

The Adaptive images build their own ESP-IDF libraries from `firmware/sdkconfig.adaptive.ini`. The Client uses the same file. The wire v1 image uses the prebuilt libraries.

| Option | Value | Reason |
| --- | --- | --- |
| TLS receive and transmit content | 16,384 and 4,096 bytes | Accepts full server records and saves RAM for requests |
| TLS dynamic buffers | On, DTLS off | The buffers use heap only while they are needed. The option excludes DTLS |
| Certificate date check | On | An expired certificate is refused |
| Dynamic Wi-Fi receive buffers | 12 | Limits the heap during a burst |
| A-MPDU | Off | Limits the heap |
| TCP send buffer | 2,872 bytes | Limits the heap |
| IP forwarding and NAT | Off | A device on the access point reaches the Gateway and not the factory network behind it |
| PSRAM | Off | The board has none |

`python tools/check_sdkconfig.py heltec_v3_adaptive` compares the built SDK with the approved options. The first build takes longer because it compiles the SDK. The path of the staging folder must not contain spaces. Do not commit generated SDK files.

## Evidence

Host tests, simulations and builds are software evidence. They do not prove the behaviour of a board. A build in CI belongs to its commit only.

| Capability | Proven on | Version and date | Limit of the proof |
| --- | --- | --- | --- |
| LoRa link: Beacon, status and acknowledgement | Two Heltec V3.4 on a desk, 915 MHz | v0.1.0, 2026-12-15 | No meter. Short distance |
| Web server under overload | One Gateway with the stress image, 20 minutes | v0.1.0, 2026-12-15 | No reset. Slowest answer 250 ms. Before the website functions existed |
| Operation without load | Two boards, 30 minutes | v0.1.0, 2026-12-15 | No reset. Not a long run |
| Change of a Client from LoRa to Wi-Fi and back | One Client, development website | v0.2.0, 2026-12-16 | Three status messages, no readings |
| Sync, binding and fingerprint check | One Gateway, one Client, development website | v0.2.1, 2026-12-16 | No upload of a reading |
| HTTPS with 16 KiB receive and 4 KiB transmit buffers | One Gateway on a phone hotspot | v0.2.2, 2026-12-17 | Lowest free heap 17.9 KB. Not the certificate chain of an installation |
| 802.1X login with a stored certificate | One Gateway | v0.3.1, 2026-12-23 | Runs of 26 minutes and 4 minutes |
| Update of the application with all data kept | One Gateway, from v0.3.0 | v0.3.1, 2026-12-23 | One board |
| Idle heap above the limits | One Gateway with 802.1X | v0.3.1, 2026-12-23 | No upload of records |
| Durable records, resets, lost acknowledgements, up to 32 Clients | Host simulation with the real link code | CI | Ideal radio channel. Simulated times are not radio performance |
| Airtime below 36 s per hour over random power cuts | Host test, 10,000 sequences | CI | No real flash or radio |
| Outbox and upload with random faults | Host test | CI | No real flash or network |
| Wire v1 packets, sessions, sequences and archives | Host tests and public vector | CI | No radio |

### Never proven

- A record of a Client that travels over LoRa through the Gateway to the website. In the run of 2026-12-23 the route was not enabled on the website, and the Gateway reported `sync_error`.
- A reading of a real power meter or flow meter over this path, and the comparison with the meter.
- Range, walls, interference, conducted power, antennas and RF switch at an installation.
- More than one Client on real radios, and a comparison of FRESHNESS and ROTATION on real radios.
- 24 hours or more of operation, with or without load.
- Power cuts during flash writes on a board, and the duration of a move in the outbox.
- The worst case of memory with an upload, an 802.1X login and an open page at the same time.
- The time server from DHCP on a site network, and a real RADIUS outage.
- Every radio function of the wire v1 image on the Heltec V3.4: HELLO, POLL, CAD, checkpoint transfer, four nodes and recovery of the radio.

The [checks on a board](MANUAL.md#9-checks-on-a-board) list the open tests.

## Sources

- [Permenkomdigi 2/2025](https://peraturan.bpk.go.id/Download/378118/permenkomdigi-no-2-tahun-2025.pdf), Annex II: LPWAN class in Indonesia.
- [Adaptive-LoRa](https://github.com/gedxxe/Adaptive-LoRa): protocol, schedulers, regional profiles with their legal sources, `tools/secure_provision.py`.
- [Energy Station Client](https://github.com/gedxxe/esp32-modbus-energy): payload, meters and wire v1.
- ESP-IDF 5.5.5: [HTTP client](https://github.com/espressif/esp-idf/blob/v5.5.5/components/esp_http_client/esp_http_client.c), [TLS transport](https://github.com/espressif/esp-idf/blob/v5.5.5/components/esp-tls/esp_tls_mbedtls.c), [mbedTLS options](https://github.com/espressif/esp-idf/blob/v5.5.5/components/mbedtls/Kconfig).
- [Random numbers of the ESP32-S3](https://docs.espressif.com/projects/esp-idf/en/v5.5/esp32s3/api-reference/system/random.html): the Gateway creates keys after Wi-Fi has started.
- Heltec V3.2 schematic and Arduino variant `heltec_wifi_lora_32_V3`: pins of the V3.4.
- [Licence](../LICENSE) and [notices](../NOTICE).
