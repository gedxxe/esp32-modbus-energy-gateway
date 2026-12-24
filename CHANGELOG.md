# Changelog

This file lists what a user or an integrator notices. The versions belong to the Adaptive images. The radio protocol has its own version number. The [evidence table](docs/REFERENCE.md#evidence) shows what was tested on a board.

## v0.3.4, 2026-12-24

Not run on a board.

**Records**

- An acknowledged record could disappear after an error of the flash file system, because later writes went to a wrong place. The storage files are now opened again after any such error.
- After a failed read, a healthy record state could look damaged. The Gateway now reads it from the flash again before it writes anything.
- The old copy of the bindings is deleted from the settings memory. It took more than half of the space that new Clients need.
- A first start that failed on one flash access tries again by itself.
- A single record waits at most one hour, also when the website asks for longer.
- `Retry-After` holds only the refused record. Before, the good records of the same Client could wait for hours too.

**Security**

- Wrong access codes are slowed down. Only a device that knows the Wi-Fi password and uses several addresses can keep others out, and only while it is connected.
- Before the first setup, the access point has a random password that the OLED shows. **After the update this also applies to a Gateway without a stored password.**
- The page answers only when it is opened by its IP address.
- The access point no longer forwards packets to the factory network.
- The browser flasher loads all of its files from its own site.

**Browser flasher**

- The page erased a Client completely and did not ask. Records, settings and pairing were lost, also in an update. It now asks, as for the Gateway. **For an update, leave the box "Erase device" empty.**
- The page installs Client 4.2.0-rc.17. Before, it installed 4.2.0-rc.12.

## v0.3.3, 2026-12-24

- When the saved Wi-Fi password and access code cannot be read, the access point stays closed. The Gateway uses random values for that start and prints them on USB serial. Before, it opened.
- The manual describes a first setup that keeps the password secret: set it, restart, and set new values over the encrypted Wi-Fi before the network and the credentials.
- **Mark downloaded records as exported** releases only the records in the last downloaded CSV. Before, a record that arrived after the download was released too. The page names records that could not be read, and a release never passes them.
- One answer of the website or a proxy can stop the uploads for at most one hour. Before, a long `Retry-After` stopped them until a restart.
- **Unassign** shows an error when the website card of the Client is not known yet. Before, it could report success while the card stayed bound.
- Records with a meter profile that did not fit are released when the card is corrected.
- The browser flasher publishes an image only after CI passed on the same commit of `main`.
- Corrected texts: the advice for an offline outbox warns that an erase deletes the stored records, the board range is 863 to 928 MHz, `wifi-enterprise-learn` names the network it probes, and the first start names the page **Provisioning, Gateway access**.

## v0.3.2, 2026-12-23

- Tests and documents only. The firmware is the same as v0.3.1 and still reports `LoraExperimental v0.3.1`.

## v0.3.1, 2026-12-23

**Delivery**

- One record or one Client that the website refuses no longer stops the others.
- A record is given up only when the website refuses exactly this record and accepts others. In the first hour after a start nothing is given up.
- Records that arrive before the first status of a Client are sent after that status.
- When the outbox is nearly full, held records move to its end, so that finished slots become free.
- The outbox recovers from an interrupted creation, a failed open and damaged state rows.

**Memory and network**

- Website requests, 802.1X logins and pairing take turns. Low memory delays a request by 10 seconds and does not count as a network error.
- A wrong password is counted only when a password could have been sent. A RADIUS outage does not lock the login.
- The clock uses the time server of the site from DHCP or a saved one. `wifi-ntp` sets it.
- A lost Wi-Fi connection without an event is found within seconds.

**Diagnostics**

- `status` shows how many records wait, for how long and why, and the last website error.
- `heap` shows the memory before and after each kind of request.

## v0.3.0, 2026-12-20

- WPA2-Enterprise with PEAP and MSCHAPv2 for any network name, set up with `wifi-enterprise` over USB.
- `wifi-enterprise-learn` prints the certificates of the RADIUS server without sending a password. A certificate that is not a CA is pinned.
- `website-ca` installs a private root CA for the website.
- The endpoint in the credential can contain a port.
- `heltec_v3_wifi_scan` checks the Wi-Fi coverage on a bench.

## v0.2.2, 2026-12-17

- HTTPS uses a smaller transmit buffer, which leaves more free memory during a request.
- The Gateway checks the free memory before each request and shows TLS diagnostics on the website page.

## v0.2.1, 2026-12-16

- Records of another device, another network or another meter profile are held in quarantine. `website-quarantine`, `website-attach` and `website-discard` handle them over USB. Older firmware cannot read the mark of a record with the wrong meter profile, so resolve held records before you go back.
- One Client can use at most half of the outbox.
- An existing outbox file is never replaced after a read error.
- The Gateway reports rejected, held and lost records to the website.

## v0.2.0, 2026-12-16

- The Gateway joins a WPA2-Personal network and sends records to the website over HTTPS. The local access point stays on.
- Clients can be bound to website cards. The dashboard and the display show their names.
- The station status contains a fingerprint of the device. A status without it is still accepted.
- Website settings and bindings can be installed over USB.

## v0.1.0, 2026-12-15

- The board is the Heltec WiFi LoRa 32 V3.4. The ESP32-C3 is no longer supported. Its last version is under the tag `archive/backup-main`.
- Adaptive-LoRa wire v7 for up to 128 Clients, in the images `heltec_v3_adaptive` and `heltec_v3_adaptive_rotation`. It does not work with Clients that use wire v1.
- Durable outbox for 2,048 records with CSV download. A record is confirmed only after it was read back from flash.
- Pairing on the dashboard, and a USB flasher in the browser.
- Permanent Wi-Fi password and access code. Holding PRG for 3 seconds directly after a reset clears them.
- The airtime of the last hour survives a restart. The remaining wait continues.
- Status page on the display, and heartbeat of Clients without a meter.
- The board accepts 863 to 928 MHz, which allows the profile `EU_868_SRD`.

## Wire v1

The image `heltec_v3` speaks Energy Station wire v1. The packet format is the same as on the earlier ESP32-C3 Gateway.
