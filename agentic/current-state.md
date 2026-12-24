# Current state

Last updated: 24 December 2026. Only what is true today and what is open. Replace old facts here. History is in `git log` and [CHANGELOG.md](../CHANGELOG.md).

## Versions

- v0.3.4 corrects the findings of the second audit of 24 December 2026, see [CHANGELOG.md](../CHANGELOG.md). No board has run v0.3.3 or v0.3.4. The browser flasher offers the version of `main`, so run it on a bench unit before a unit in use gets it.
- The last image that ran on a board is v0.3.1. v0.3.2 changed documents and tests only.
- Vendored: Adaptive-LoRa `c95ee94` (0.3.0-alpha.1, wire v7) and the Client contract `d7ede31` (4.2.0-rc.17). The browser flasher builds the Client from that same commit.

## Measured on a board

On 23 December 2026, v0.3.1 ran on one bench unit: the build `75e559e` for 26 minutes, then the final image `c2beb7f` for 4 minutes without a Client. The update of the application kept the stored data. In the first run the idle heap was 80,096 bytes free with a largest block of 31,732, the lowest free heap was 42,552 bytes, and the Gateway reported `sync_error` without a reason. In the second run the lowest free heap was 42,460 bytes. The website answered 503, because its Gateway route was not enabled. No upload was proven.

## Not proven on hardware

- A record from a Client over LoRa and the Gateway to the website, with a real meter.
- 24 hours of operation with all functions active.
- Power cuts during uploads and during a move of records in the outbox.
- Several Clients in the factory, radio range and collisions.
- The duration of a storage pass that moves records, and the time server from DHCP on the site network.
- The random access point password on the OLED at the first setup, and the refusal of the dashboard from the factory network.

The [board checks](../docs/MANUAL.md#9-checks-on-a-board) are open: first hour 27, 28 and 30 to 32, 24 hours 33 to 35, faults 36 to 44, 46 and 47. Write the results with date, image and unit into the [evidence](../docs/REFERENCE.md#evidence).

## Next

1. Enable the Gateway route on the website. This changes production and needs the owner.
2. Do the first hour of the checks on a bench unit with one Client.
3. Change no heap limit and no stack before the 24-hour check is measured.

## Open in the code

Flash errors that come back within a few writes can still lose an outbox record: LittleFS keeps the bytes of a failed write in its cache until the next mount.

- Cure: after a failed change close both outbox files and mount LittleFS again before the next access. The model had no loss with it.
- It needs a lock with the website task, which uses the bindings file on the same mount, also during a sync.
- It needs a limit: a few mounts, then one every 60 seconds, and an entry in the event log.
- It needs a board test with injected write errors, during a sync and during a power cut.
- Only after that try a copy of a ring file with a damaged block pointer again (`6f2d251`, reverted in `fd0833f`).
