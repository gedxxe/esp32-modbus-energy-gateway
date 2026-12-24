# LoRa Gateway manual

This manual is for the person who installs and operates the Gateway. The [technical reference](REFERENCE.md) explains protocols, limits and evidence.

Each step names its place: **computer terminal**, **dashboard** (the web page of the Gateway) or **Serial Monitor input** (USB serial console, 115200 baud, one command per line).

## 1. What the Gateway does

The Gateway receives power and gas readings from Energy Station Clients over LoRa. It stores power checkpoints and gas hourly records in flash, shows them on a local dashboard and sends them to the website over HTTPS. Without a website it works as a local receiver with CSV download.

The Client reads and scales the meter. The Gateway shows and forwards the value and does not change it. A missing value is shown as a dash, never as zero.

This manual describes the image `heltec_v3_adaptive`. The older image `heltec_v3` has its own part in [first start and pairing](#wire-v1-image). The two images use different radio protocols, so Gateway and Client must use the same one.

## 2. Hardware

The board is a **Heltec WiFi LoRa 32 V3.4** with ESP32-S3, 8 MB flash and an SX1262 radio. The Client uses the same board. Label both boards, so that nobody installs the wrong image.

The radio, the display and the button are on the board. You connect only the antenna and the power supply. [Fig. 2](#fig-wiring-heltec-v3) shows the internal radio connections for a check after a change of the board. The same list is in [wiring-heltec-v3.csv](wiring-heltec-v3.csv).

<a id="fig-wiring-heltec-v3"></a>

![Fig. 2. Onboard radio connections of the Heltec V3.4](assets/wiring-heltec-v3.svg)

| GPIO | Use |
| --- | --- |
| 8, 9, 10, 11 | SX1262 NSS, SCK, MOSI, MISO |
| 12, 13, 14 | SX1262 reset, BUSY, DIO1 |
| 17, 18, 21, 36 | Display SDA, SCL, reset, supply (Vext, on when low) |
| 0 | PRG button. Do not hold it during a reset |
| 35 | White LED, not used |

The SX1262 switches the antenna with DIO2 and supplies its 1.8 V oscillator with DIO3.

Follow these rules:

- **Never transmit without an antenna.** Connect a suitable antenna or a 50 ohm load to the IPEX connector before you switch the board on. The radio can be damaged without it.
- Use an antenna for the frequency of your network. For Indonesia, the Gateway also needs a band filter for 920 to 923 MHz.
- Use the high-band variant of the board, 863 to 928 MHz. A variant for another band has a different antenna circuit.
- Use a stable 5 V USB supply. Wi-Fi and LoRa together can draw several hundred mA. A weak USB hub causes restarts that look like radio faults.
- Check the frequency, power and equipment rules at your site before you transmit. The [radio rules in Indonesia](REFERENCE.md#radio-rules-in-indonesia) are a starting point and not a permission.

## 3. Build and flash

### Browser flasher

The flasher contains the production image `heltec_v3_adaptive` and a matching Client image.

1. Connect the antenna and one board with a USB data cable. Install the CP210x driver when no serial port appears.
2. Open the [USB flasher](https://gedxxe.github.io/esp32-modbus-energy-gateway/) in Chrome or Edge on a computer.
3. Choose the Gateway and the serial port. Check the label of the board.
4. The installer asks about erasing. For the **first installation**, tick **Erase device**. For an **update**, leave the box empty: only then do the records, settings and keys stay.
5. Repeat the steps for each Client with the Client image. The same question appears. This image has no website key, so it is not for a Client that sends to the website over its own Wi-Fi.

A change of the firmware, the dashboard or the flasher in `main` is published there after CI passed on it.

### Build with PlatformIO

You need Python 3, PlatformIO Core 6.1.19 or the PlatformIO extension of VS Code, and Node.js 22 for a change of the dashboard.

1. In VS Code, open the folder **`firmware/`**, not the repository folder. The file `platformio.ini` is there.
2. Select the environment `heltec_v3_adaptive` and choose **Build**, or run this in the **computer terminal** in the repository folder:

```sh
python -m platformio run --project-dir firmware -e heltec_v3_adaptive
```

Run one build at a time. The first build compiles the SDK and takes longer. After a change in `dashboard/src`, build the dashboard before the firmware:

```sh
cd dashboard
npm ci
npm run build
npm test
cd ..
```

Upload in the **computer terminal**. Replace `COMx` with the port of the correct board:

```sh
python -m platformio device list
python -m platformio run --project-dir firmware -e heltec_v3_adaptive -t upload --upload-port COMx
```

Before the upload of a **first installation**, erase the flash. **This deletes all settings, keys and records:**

```sh
python -m platformio run --project-dir firmware -e heltec_v3_adaptive -t erase --upload-port COMx
```

### Update without losing data

An update replaces the application and keeps settings, keys, the LoRa network and stored records.

1. **Serial Monitor input:** enter `status` and `heap`, and save the output. Note the latest record of each Client on the website.
2. Keep the old image, so that you can go back.
3. Upload the application, or use the browser flasher without erasing.
4. Enter `status` again. `storage_online=1` and the same number of `outbox_unsent` records show that the outbox is still there.

**These actions delete data. Do not use them for an update:**

- Erasing the flash deletes everything, including records that were not sent.
- `uploadfs` and the file `littlefs.bin` replace the partition with all stored records.
- A combined factory image fills the gaps between partitions and can delete settings.

Try another image on a bench unit before you install it on a unit in the field.

### Going back to an older image

Download or send all held records first. Firmware before v0.2.1 cannot read the mark of a record with the wrong meter profile. The image `heltec_v3` ignores the Adaptive network and outbox and leaves them in flash. Before you return from it to an Adaptive image, keep the radio silent for one hour, because `heltec_v3` does not write its transmissions into the stored airtime.

### Release images and checks

`python tools/package.py` creates a ZIP with sources, images and hashes, and `python tools/package.py --verify` checks it. It packs the image `heltec_v3` unless the environment variable `GATEWAY_RELEASE_ENV` names another one. Build this image and its file system (`-t buildfs`) first. The offsets are 0x0 for `bootloader.bin`, 0x8000 for `partitions.bin` and 0x20000 for `firmware.bin`. `littlefs.bin` at 0x320000 deletes all stored records and is only for the first installation of `heltec_v3`.

These tests run in the **computer terminal** and need no board. The native tests need a current GCC on Linux or WSL, and the Adaptive tests also need the sources of Mbed TLS 3.6.6:

```sh
python tools/check_vendor.py --self-test
python tools/check_wiring.py
python tools/check_compatibility.py
python tools/check_flash_layout.py heltec_v3_adaptive
python tools/check_sdkconfig.py heltec_v3_adaptive
python tools/security_audit.py --history
python3 tools/test_native.py
python3 tools/test_adaptive_gateway.py --mbedtls <mbedtls>
python3 tools/test_client_gateway_compatibility.py --client-repo <client> --upstream-repo <Adaptive-LoRa> --mbedtls <mbedtls>
```

To test the flasher, build both images, run the target `idedata` in the Client project and then `python tools/make_flasher_site.py --client-project <client>/firmware`. Serve `.build/flasher-site` on `127.0.0.1`.

## 4. First start and pairing

### Open the dashboard and protect it

1. Switch the Gateway on. The display shows the name of the access point, `Midea-Gateway-` and four characters. The line `Wi-Fi pw` above it shows the password, 12 characters without `0`, `1`, `i`, `l` and `o`. Without a display, open the Serial Monitor at 115200 baud and press RESET. The output shows both.
2. Connect a phone or laptop to this Wi-Fi with this password. The dashboard needs no code yet.
3. Open `http://192.168.4.1`.
4. **Dashboard, Provisioning, Gateway access:** set a Wi-Fi password and an access code. Both need 8 to 63 characters without spaces. Clear **Use the Wi-Fi password as the access code** and choose a different code. Otherwise everyone who knows the Wi-Fi password can also use the dashboard. Choose **Save access**.
5. Restart the Gateway at once. The values apply only after a restart. The password on the display then disappears.
6. Join the Wi-Fi with the new password and log in with the new code.

**Only then create the network, add Clients and store Wi-Fi or website credentials.** Until a password is saved, the display shows another one after every start, and anyone who reads it can use the Gateway and download the Client files. The dashboard uses HTTP without encryption, so do not connect the access point to another network. At most 4 devices can connect.

The Gateway limits how often a code can be tried: one try every 20 seconds for each phone or computer, and at most 3 in a row after a pause. The first try counts from the moment when the page opened. The login page waits by itself and sends the code again. A page that is already logged in continues to work, also after a restart of the Gateway, when it waits up to 20 seconds. When the login page never gets through, another device on the access point is trying codes: change the Wi-Fi password.

If you forget the password, press and release RESET, then hold **PRG** at once for more than 3 seconds. This clears password and code only, and the first setup begins again with a password on the display. The serial output confirms it with `PRG held at power-up`. Do not hold PRG during the reset. The chip then waits for an upload and does not start the firmware.

If the saved values cannot be read, the first setup does not begin. It uses a random password and code for this start and prints both on the serial output, with the reason. Log in with them and save new values, or clear the record with **PRG**.

### Create the network

**Another network makes every existing Client file invalid and deletes the stored airtime.** Send or download the stored records first, because records of the earlier network go into quarantine. A profile with a duty cycle waits about 61 minutes again. The dashboard asks for the word `CONFIRM`.

1. **Dashboard, Provisioning, Create network:** choose the **Regional profile** that is permitted at your site. For Indonesia this is `ID_920_923`.
2. Choose **Frequency**, **Antenna**, **Feeder** and **TX power**. The list offers only power values that the profile permits for both boards.
3. For `ID_920_923`, confirm that the Gateway has the band filter. Confirm it only after you have installed or checked the filter.
4. Choose the **Client capacity**. The default is 8. Reserve positions for later, because a larger capacity needs another network and another file for every Client.
5. Leave **Network ID** empty to create it automatically, and choose **Create network**.
6. Restart the Gateway with **Reboot gateway**.

### Add a Client

1. **Dashboard, Provisioning:** enter a label of at most 24 bytes. If the website is connected, choose the card of the meter under **Website card**. Choose **Add Client**.
2. Choose **Download Client file**. The name is `client-<id>.csv`.
3. Open the dashboard of the Client, store the file in its LoRa panel, select Adaptive-LoRa, save and restart the Client. The [Client repository](https://github.com/gedxxe/esp32-modbus-energy) describes these steps.
4. Delete the downloaded file. It contains the secret key of the Client.

You can add more Clients later and existing Clients continue to work.

**Unassign** makes a position free and removes its website card. If the Gateway does not know the card yet, it changes nothing and shows an error. Try again after the next website sync. It does not cancel the old file. Remove the credential from the old board before you use the position again. To cancel a file for certain, create another network.

### Wait for airtime

Profiles with a duty cycle, such as `ID_920_923`, allow 36 seconds of transmission per hour. A board without a stored history has to wait about 61 minutes before its first transmission. The Gateway and each Client wait separately. Leave both switched on. A restart continues the wait.

The dashboard shows the remaining time. You can choose **Skip wait** only when this radio has not transmitted during the last hour. A false confirmation can break the radio rules.

### Check the link

**Connected clients** shows each Client as **Connected** with its signal and last contact. A Client without a meter appears with a heartbeat. **Received data** shows a record after its second offer, about 15 seconds or more after the first one. The Client sends power checkpoints at 06:00 to 08:00 and 17:00 to 19:00 WIB, and gas records every hour. It may send no live values while its own website connection works.

### Pairing files from a computer

The wizard is the normal way. For a prepared installation, `tools/secure_provision.py` of [Adaptive-LoRa](https://github.com/gedxxe/Adaptive-LoRa) creates matching files. Run it in a protected folder outside the repositories:

```sh
python tools/secure_provision.py --out <folder> --network <n> --gateway 1 --clients <count> --frequency-khz <kHz> --tx-power-dbm <dBm> --rf-profile <profile> --antenna-gain-dbi <dBi> --feeder-loss-db <dB> --workload application --payload-bytes 32
```

Paste `gateway-1.csv` under **Provisioning, Advanced · paste Gateway CSV**, choose **Verify and save** and restart. If you use old credentials again after an erase, add `--gateway-session-floor` with the last session number. Otherwise the Clients refuse the Gateway.

### Wire v1 image

Use `heltec_v3` only for Clients that still use wire v1. It has no website connection.

1. Only for an empty board, install the file system once. **This deletes all stored records, also those of an Adaptive image.** Use `-e heltec_v3 -t uploadfs`, then upload the application.
2. The Serial Monitor shows the Wi-Fi password and the access code. Both change at every start, unless readable values from an Adaptive image are stored.
3. **Dashboard, Node inventory, Add node:** enter network, node ID, name and the key of the node, 32 bytes in hexadecimal. Each node needs its own key. Stored keys cannot be read again.
4. **Dashboard, Gateway & radio:** set the same radio values as on the node, enable the radio and save. The defaults are in the [reference](REFERENCE.md#limits-of-wire-v1).
5. Choose **Request live** once and compare the value with the display of the node. **Request checkpoint** reads the ten points of one day. Day 0 is the current day of the node.

`initialized` only shows that the radio chip answers. The link works after a confirmed session with fresh data. A request for a day without data ends with a timeout.

## 5. Website connection

<a id="adaptive-gateway-uplink"></a>

[Fig. 3](#fig-record-delivery) shows the way of a record.

<a id="fig-record-delivery"></a>

![Fig. 3. Path of a record from the Client to the website](assets/record-delivery.svg)

You need the file `gateway_credentials.json` from the Gateway card of the website, a 2.4 GHz Wi-Fi with access to the website, and Gateway ID 1. The wizard always uses ID 1.

### Install the website credential

1. **Dashboard, Website:** select the file under **Gateway credentials (JSON)** and choose **Install credentials**.
2. Delete the file. It contains the access key of the Gateway.

The file names the endpoint, for example `https://example.invalid/api/iot-gateway` or `https://192.0.2.10:8443/api/iot-gateway`. The certificate of the server must match this name or address.

### WPA2-Personal

**Dashboard, Website, Factory Wi-Fi:** enter network name and password, then choose **Save Wi-Fi**. **Forget factory Wi-Fi** removes them.

The local access point changes to the channel of the factory network. The Gateway passes no traffic between the two networks.

### WPA2-Enterprise

The Gateway supports PEAP with MSCHAPv2. The setup uses USB. Switch off local echo and logging in the terminal, because you enter a password.

1. **Serial Monitor input:** `wifi-enterprise`
2. Enter each value after its prompt: SSID (1 to 32 bytes), identity, anonymous identity, username, password and server domain. Anonymous identity and server domain can stay empty. A value has at most 128 bytes, the domain 253. The console shows `*` for each character. **Ctrl+C** cancels. The input ends after 5 minutes without a key.
3. Paste the certificate of the RADIUS server or of its CA in PEM format, at most 4,096 bytes. End with a line that contains only `.`. An empty first line saves the profile without a certificate. The Gateway does not log in without one.
4. Enter `wifi-enterprise-status`. `settings=saved` confirms the write, and `state=connected` the login.

Enter the server domain when you use a CA certificate. Without it, every server with a certificate of this CA is accepted. A certificate that is not a CA is accepted only as exactly this certificate. Replace it when the RADIUS server gets another one.

**If you do not have the certificate:** enter `wifi-enterprise-learn <ssid>`. The Gateway reads the certificates of the server and sends no real name or password. It prints subject, issuer, SHA-1, SHA-256 and PEM. **Compare the fingerprint with a trusted source**, for example the Wi-Fi profile of a managed computer, before you paste the PEM. The command is refused while an Enterprise login is active. `wifi-enterprise-clear` ends the login. It also deletes the profile with its certificate and allows 3 more wrong passwords.

After 3 wrong passwords the login is locked until a restart or another profile. Every restart allows 3 more attempts, which can lock the account in the company directory. Correct the password before you restart. The Personal network from the dashboard is the fallback while the Enterprise login does not work.

### Private certificate of the website

The Gateway knows the public certificate authorities. For a server with a private CA:

1. **Serial Monitor input:** `website-ca`
2. Paste the **root** certificate in PEM format, at most 4,096 bytes, and end with a line that contains only `.`.

Do not install the short-lived certificate of the server itself. The server can renew it under the same root. `website-ca-clear` returns to the public authorities. This setting has nothing to do with the RADIUS certificate.

### Time

HTTPS needs a correct clock. If the site blocks public time servers and offers none over DHCP, enter `wifi-ntp <host>`. `wifi-ntp clear` removes it. On a bench without a time server, `wifi-time <unix-seconds>` sets the clock. It cannot move the clock back behind a confirmed time.

### Connect a Client to its website card

1. Wait until **Dashboard, Website** shows **Online**.
2. For another Client, choose the card under **Website card** in **Add Client**. For a paired Client, choose **Bind website card** in its row.
3. **Connected clients** shows the name of the card, **Match** for the fingerprint and the state of the forwarding.

**Mismatch** means that the Client belongs to another card. The Gateway then keeps its records and does not send them.

### Set up over USB only

When a computer cannot join the access point, use the serial commands `website-credentials`, `website-wifi` and `website-bind` in [Diagnostics](#serial-commands).

## 6. Daily operation

The dashboard has the languages English and Indonesian. The button **EN / ID** changes them.

| Page | Content |
| --- | --- |
| Overview | Number of Clients, stored records, radio state, warnings |
| Connected clients | Contact, signal, fingerprint, forwarding, last value and refusals of each Client |
| Received data | Stored records, live values and CSV download |
| Power meters, Flow meters | Energy with the last checkpoint, gas flow gauge and process values |
| Website | Connection, last sync, last error, rejected and held records |
| Provisioning | Network, Clients, access |
| Diagnostics | Counters, airtime, memory, event log |

Capture times come from the clock of the Client and are shown in WIB. Reception times are ages measured by the Gateway.

The display shows the radio state, frequency, network, Clients that are online, website state, access point, address and uptime. Until a password is stored, the password of the first setup replaces the website state. It changes between the Clients every 10 seconds.

### Export

**Dashboard, Received data:** choose **Load newer records** and then **Download CSV**. One click loads up to 1,024 records. Repeat it until no more appear. The page keeps the latest 2,048.

- **With a website credential** the website releases the records. The CSV is a copy.
- **Without a website credential** the Gateway keeps every record until you choose **Mark downloaded records as exported**. The button works only after **Download CSV**, and again after each reload of the page. It releases the records of the last CSV for good, so check the file first. Records that arrive later stay. If the page names records that it could not read, the release ends before the first of them. Choose **Load newer records** and download again. The Gateway refuses a release that passes a record it has not shown since its last start. Reload the page and download again in that case. When the outbox is full, further records stay on the Clients.

In the wire v1 image, export the JSON of each day under **Checkpoints**. It stores 64 days and takes no more when it is full.

### What to look at

Look at the website page once a day. **Last error** can stay after the problem is solved, so look at the state too. Check the outbox when more records wait every hour. The event log contains a warning from 512 waiting records on.

## 7. Storage and recovery

The outbox has 2,048 slots, of which 8 stay free. One Client can use at most half of it. A Client keeps a record until the Gateway has confirmed it, so a full outbox does not delete data. The [reference](REFERENCE.md#record-delivery) describes the rules.

### Records in quarantine

The Gateway holds a record when it does not belong to the current card of the Client. Reasons are another device, another network or a meter profile that does not fit. If only the meter profile of the card was wrong, correct the card on the website. The Gateway releases the records after the next website sync.

1. Save the records with **Received data, Download CSV**.
2. **Serial Monitor input:** `website-quarantine` lists sequence, Client, identity and reason.
3. If the records belong to the current card, enter `website-attach <node> <device_id>`. The card must be the confirmed card of this Client.
4. **This step gives up all quarantined records of the Client for good.** If they must not be sent, enter `website-discard <node>`.

### A record that cannot be read

**Record blocking outbox release** with `slot_read_error` or `disposition_unreadable` means that the flash does not return this record. The Gateway keeps it and goes on with the records behind it, but it cannot reuse their places. When the ring is full, the Clients keep their new records.

If the message stays for a day:

1. Download the records as described under [Export](#export). The page names the records that it could not read.
2. Save the flash as described below.
3. Replace the board as described under [Replace a Gateway](#replace-a-gateway).

### Outbox offline

The dashboard shows the reason. The Clients keep their records, and the Gateway does not delete the file.

| Reason | What to do |
| --- | --- |
| `littlefs_mount_failed`, `outbox_open_failed`, `outbox_read_failed`, `outbox_create_failed`, `outbox_cursor_unreadable` | The Gateway tries again every 60 seconds. If it stays, save the flash and check the board |
| `outbox_missing_with_sequence`, `outbox_size_mismatch`, `outbox_active_range_invalid` | The stored data do not fit together. Save the flash before any other step |

Save the flash in the **computer terminal** with the esptool of PlatformIO. The file contains keys and passwords, so store it like a password:

```sh
python -m platformio pkg exec --package tool-esptoolpy -- esptool.py --port COMx read_flash 0 0x800000 gateway-backup.bin
```

**The next step deletes the records that are only on the Gateway.** Erase the flash and set up the Gateway again. Create another network, because the session number is gone too.

### Power failure

The Gateway starts again by itself and continues with the outbox. A record can arrive twice at the website, which recognises it. Live values are not stored and start empty.

### Replace a Gateway

Send or download all records first. Set up the other board, create a network and give every Client its file. Then revoke the old credential on the website.

### Recovery of the wire v1 image

- **Configuration damaged:** the Gateway uses the second copy when it is valid. Check all nodes and keys afterwards.
- **Sequence bank damaged or full:** requests to the nodes stop. Never delete only this bank. Save the flash, disable the radio and pair every affected node again, so that it starts another session. Only then may a technician erase the configuration and set it up again.
- **Full erase:** every node needs another session too.
- **Archive damaged:** the Gateway does not format or repair it. Export the readable records, save the flash and request the missing days from the nodes.
- **Archive full:** export the records. The firmware has no function that deletes old ones.
- **Change of a node ID:** change it on the node first and then in the inventory. Stored records keep the old identity.

## 8. Diagnostics

### Serial commands

Use a terminal that keeps DTR and RTS released. Opening a port can restart the board. `python tools/serial_watch.py COMx` records the output with time and restarts. A line has at most 511 bytes.

| Command | Meaning |
| --- | --- |
| `help` | List of commands |
| `status` | State of radio, outbox, website, clock and memory |
| `heap` | Free memory and lowest values per kind of request |
| `website-credentials {"schema":1,"endpoint":"...","gateway_id":"...","bearer":"..."}` | Install the content of `gateway_credentials.json` in one line |
| `website-wifi {"ssid":"...","password":"..."}` | Save the WPA2-Personal network |
| `website-sync` | Start a sync |
| `website-bind <node> <device_id>` | Connect Client 2 to 128 to a website card |
| `website-quarantine` | List held records |
| `website-attach <node> <device_id>` | Send the held records under the confirmed card |
| `website-discard <node>` | Give up the held records of a Client for good |
| `website-ca`, `website-ca-clear` | Install or remove a private root CA |
| `wifi-enterprise` | Enter an 802.1X profile |
| `wifi-enterprise-status` | State, last reason and number of failed logins |
| `wifi-enterprise-clear` | Remove the 802.1X profile |
| `wifi-enterprise-learn [ssid]` | Print the certificates of the RADIUS server |
| `wifi-ntp <host>`, `wifi-ntp clear` | Set or remove a time server, at most 64 characters |
| `wifi-time <unix-seconds>` | Set the clock once |

The image `heltec_v3` has only `status` and `help`.

### Fields of `status`

| Field | Meaning |
| --- | --- |
| `state`, `error` | [Radio state](REFERENCE.md#radio-states) and its reason |
| `rx`, `crc`, `length`, `pre_auth_drop`, `auth_drop` | Packets, damaged packets and packets that were not accepted |
| `data`, `app_ack`, `app_refused` | Received payloads, acknowledged and refused. The first offer of a record is always refused |
| `stored`, `storage_online` | Records in the outbox, and 1 when the outbox works |
| `outbox_unsent`, `outbox_used` | Records that were not sent, and slots in use |
| `ready`, `quarantined`, `unbound`, `node_held`, `delayed` | Why records wait |
| `oldest_node`, `oldest_age_s` | Client and age of the oldest record that was not sent |
| `website`, `website_error` | Present state, and the last error, which stays after a recovery |
| `clock_source`, `clock_refusals` | Time server in use, and number of refused times |
| `free`, `min`, `largest` | Free heap, lowest value since the start, largest block |
| `radio_stack_min` and four others | Bytes of each task stack that were never used |

### Order of a search

1. Radio: does the state show a radio error?
2. Reception: do `rx` or `crc` increase? No reception alone does not show the cause. Antenna, distance, network and Client are all possible.
3. Authentication: do `auth_drop` or `pre_auth_drop` increase?
4. Client: what is the last reason in **Connected clients**?
5. Outbox and website: why do records wait?

For support, save the output of `status` and **Dashboard, Diagnostics, Download event log**. In the image `heltec_v3` the button is **Export bounded log**. Remove passwords, access codes, network names and device IDs before you share them.

### Wi-Fi coverage

The bench image `heltec_v3_wifi_scan` searches three times for one 2.4 GHz network and prints channel, signal and security. It does not connect. Set the build flag `GATEWAY_SCAN_SSID` to the name of the network, upload the application, and install the normal image again afterwards.

## 9. Checks on a board

The [evidence table](REFERENCE.md#evidence) shows what was proven on a board. The checks below are **open** unless the text says otherwise. The numbers are the same in the Client repository. Use a bench unit first, and flash a unit in the field only with the agreement of its owner.

Before you start, CI must be green for the exact commit, and the steps of [Update without losing data](#update-without-losing-data) apply.

### First hour

| No. | Check | Passed when |
| --- | --- | --- |
| 27 | Outbox after an update, `status` | `storage_online=1`, and `outbox_unsent` as before. Otherwise install the old image again. The outbox stayed online in one update on 2026-12-23. The check with waiting records is open |
| 28 | Time from start to `Durable outbox online` in the event log of the dashboard, old and other image | Less than 5 s longer. This limit is an estimate |
| 29 | Idle heap, `heap` | At least 50,176 free and a block of 17,396. **Passed on 2026-12-23** with 80,096 and 31,732 with 802.1X. The value without 802.1X, 87,000, is calculated |
| 30 | Exchanges start, `/api/status` | `website.syncRescues` is 0 and `website.heapSkips` nearly constant |
| 31 | Clock, `status` | `clock_source` names a source. Otherwise use `wifi-ntp` |
| 32 | Records leave, `status` | `outbox_unsent` and `oldest_age_s` fall to nearly 0. On 2026-12-23 this was **not proven** |

### 24 hours

| No. | Check | Passed when |
| --- | --- | --- |
| 33 | LoRa, 802.1X, access point, open page and waiting records together. `heap` every few hours | `worst_min` stops falling and stays above 0 with a reserve. A login at the worst moment can need about 7 KB too much by calculation. One failed and repeated exchange is acceptable |
| 34 | Stacks, `status` | All five `_stack_min` values are at least 1,024 |
| 35 | One power and one gas Client on the website | All 24 gas records and all checkpoints of a day arrive |

### Faults, bench unit only

| No. | Check | Passed when |
| --- | --- | --- |
| 36 | Leave one Client without a card and fill the outbox to seven eighths | The log shows `[Outbox] ... moved to the end in X ms`, and the other Clients continue |
| 37 | Duration X of check 36 | Below 1,000 ms. Otherwise look for late LoRa acknowledgements |
| 38 | A test server refuses all records of three Clients | A fourth Client arrives within 10 minutes per record |
| 39 | A test server answers 400 for 20 records of one Client | At most 5 are given up. The rest arrives after the correction |
| 40 | A Client sends a record before its first status | The record arrives, and the log names the Client |
| 41 | Stop RADIUS for ten attempts, then use a wrong password three times | No lock after the outage, and a lock after the third wrong password. **Use a test account** |
| 42 | Switch the access point of the factory off for 10 minutes while records wait | The state changes within a minute, and uploads continue afterwards |
| 43 | `wifi-enterprise-learn <ssid>`, then `wifi-enterprise-clear` | `heap` shows no user of the turn, and uploads continue over the fallback |
| 44 | Cut the power ten times during uploads and during a move | The outbox is online after each start, and no record is missing on the website |
| 46 | A test server refuses 40 records of one Client while two others send live values | At most about 25 refused requests per hour after the first hour |
| 47 | As 46, and one answer 425 for another Client | Later readings of that Client arrive within 30 minutes |

### Radio link

| Check | Passed when |
| --- | --- |
| Start without a network | State `NO_VALID_CREDENTIALS`, no restart loop |
| Beacon, Request, Grant, DATA and bitmap in the serial output | All steps appear, and the Client is connected |
| Records | First reason `durable_queued_refused_until_verified`, then `durable_verified_ack`. One entry per record |
| Restart of the Gateway between the two offers, restart of the Client, short loss of the signal | One entry per record, and the Client continues |
| Energy and gas values of a real meter | The same value on meter, Client, Gateway and website |
| Two or more Clients, FRESHNESS and ROTATION | No Client is left out. Compare age of the data, airtime and heap |
| Range at the site | RSSI, SNR, losses, output power, antenna gain and cable loss are recorded |
| 24 and 72 hours with an open dashboard | No watchdog restart, no failed allocation, no double entry |

### Wire v1 image

All of these checks are open on the Heltec V3.4:

- Supply, antenna and board markings, with photos.
- One node: HELLO, confirmed session, POLL and answer in both serial logs.
- A checkpoint compared with the export of the node, and a day without data that ends with a timeout.
- Three nodes with separate keys, then four with simultaneous transmissions. No values are mixed.
- Restart of the Gateway and of a node: no sequence is used twice, and a recorded HELLO is not accepted.
- Radio fault, blocked BUSY line and low supply voltage: the dashboard stays available, and the radio recovers.
- Power cuts while a setting, a sequence and an archive are written.
- Capacity and range with real intervals and losses.

Write the results with date, image and unit into the evidence table. Only then reduce a stack, change a memory limit or call a problem in the field solved.

## 10. Troubleshooting

| Symptom | Possible cause | What to do |
| --- | --- | --- |
| No serial port | Charging cable or missing driver | Use a data cable and install the CP210x driver |
| Display shows `Wi-Fi pw` | No password is stored | Follow [the first setup](#open-the-dashboard-and-protect-it) |
| Page does not open at the address in the factory network | The Gateway answers only on its own access point | Join `Midea-Gateway-…` and open `http://192.168.4.1` |
| Login page waits some seconds | The Gateway limits how often a code can be tried | Wait. The page sends the code again by itself |
| Dashboard disappears after the factory Wi-Fi is saved | The access point changed its channel | Join it again |
| Warning about restarts, `BROWNOUT` | Weak supply | Use a stable 5 V supply and a short cable |
| `NO_VALID_CREDENTIALS` | No network, or a damaged one | Create a network and restart |
| `WAITING_FOR_AIRTIME` | Duty cycle | Leave the board on, about 61 minutes at most |
| `RADIO_RECOVERY` stays | Radio or supply fault | Switch the board off and on, check the supply, then use another board |
| `BEACONING_NO_CLIENT_YET` | The Client is off, waits for airtime, or has another file | Read the serial output of the Client. Load the file of the present network again |
| Client was connected and then refuses the Gateway | The session number was lost after an erase | Create another network, or restore the session floor |
| `durable_conflict_refused` | The Client offers other data for a stored record | Save both versions and find the cause at the Client. The stored record stays. Until then the Client sends no other record or live value over LoRa. A Client with Wi-Fi goes on over Wi-Fi |
| `quota_not_admitted` | Many records of this Client wait | Look at its card, fingerprint and quarantine |
| Website **Waiting for factory Wi-Fi** | Wrong name or password, 5 GHz network, or login locked | Check the network and `wifi-enterprise-status` |
| Enterprise `needs_ca` or `needs_time` | Certificate or clock is missing | Enter the certificate again, or set the time |
| Enterprise `CERT_PIN_MISMATCH` | The RADIUS server has another certificate | Ask the network administrator before you store another one |
| Enterprise `locked` | Three wrong passwords | Correct the profile. Do not only restart |
| Website **Waiting for network time** | Time server blocked | `wifi-ntp <host>` |
| Website **Waiting for active LoRa network** | No active network, or Gateway ID is not 1 | Create the network with the wizard and restart |
| Website **Waiting for memory** | Another request uses the memory | Wait. If it stays for more than 10 minutes, save `heap` and `status` |
| Website **Sync failed**, HTTP 401 | Credential was replaced or disabled | Download and install the file again |
| Website **Sync failed**, HTTP 503 | The Gateway function of the website is off, or the server is not ready | Ask the operator of the website |
| Certificate failures under **Local TLS diagnostics** | Private CA, wrong host name or expired certificate | Check the certificate and `website-ca` |
| Records wait although the website is online | No card, quarantine or refusal | Read `ready`, `unbound`, `quarantined`, `node_held` in `status` |
| Energy shows a dash | The Client has no valid reading | Check meter and Client. The Gateway does not replace the value |
