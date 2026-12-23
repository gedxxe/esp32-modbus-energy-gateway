# Current state

Last updated: 24 December 2026. Only what is true today and what is open. Replace old facts here. History is in `git log` and [CHANGELOG.md](../CHANGELOG.md).

## Versions

- `main` is `LoraExperimentalv0.3.2`, merged on 23 December 2026 (`67da2b6`). CI passed on that commit.
- The firmware still names itself `LoraExperimental v0.3.1`. v0.3.2 changed documents, one host test and an unused script. The browser flasher also shows v0.3.1.
- Vendored: Adaptive-LoRa `c95ee94` (0.3.0-alpha.1, wire v7) and the Client contract `8da957c`. The browser flasher builds the Client from that same commit.
- In work: shorter documents, figures from the source and `tools/check_docs.py`. No firmware change.

## Measured on a board

On 23 December 2026, v0.3.1 ran on one bench unit: the build `75e559e` for 26 minutes, then the final image `c2beb7f` for 4 minutes without a Client. The update of the application kept the stored data. In the first run the idle heap was 80,096 bytes free with a largest block of 31,732, the lowest free heap was 42,552 bytes, and the Gateway reported `sync_error` without a reason. In the second run the lowest free heap was 42,460 bytes. The website answered 503, because its Gateway route was not enabled. No upload was proven.

## Not proven on hardware

- A record from a Client over LoRa and the Gateway to the website, with a real meter.
- 24 hours of operation with all functions active.
- Power cuts during uploads and during a move of records in the outbox.
- Several Clients in the factory, radio range and collisions.
- The duration of a storage pass that moves records, and the time server from DHCP on the site network.

The [board checks](../docs/MANUAL.md#9-checks-on-a-board) are open: first hour 27, 28 and 30 to 32, 24 hours 33 to 35, faults 36 to 44, 46 and 47. Write the results with date, image and unit into the [evidence](../docs/REFERENCE.md#evidence).

## Next

1. Enable the Gateway route on the website. This changes production and needs the owner.
2. Do the first hour of the checks on a bench unit with one Client.
3. Change no heap limit and no stack before the 24-hour check is measured.
4. With the next firmware change, correct texts that disagree with the code. `dashboard/src/PairingWizard.jsx`, `flasher/index.html` and `firmware/include/board/reference.h` still say 902 to 928 MHz instead of 863 to 928. `uplink.cpp` prints one fixed network name for every `wifi-enterprise-learn`. `server.cpp` says "under Access", but the page is Provisioning, Gateway access. `dashboard/src/Adaptive.jsx` advises a flash erase whenever the outbox is offline. On a unit in use this deletes the stored records.
5. With the next firmware change: `dashboard/src/Adaptive.jsx`, `dashboard/src/Website.jsx` and `dashboard/test/adaptive.test.mjs` hold a separator dot (byte 0xB7) that is not UTF-8. The dashboard shows a replacement character there. Save the files as UTF-8 and build the dashboard again.
