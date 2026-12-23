# Board checks, Gateway v0.3.1

For the day a board is available. Host tests and CI builds are software evidence only, so nothing in v0.3.1 is proven on hardware before these checks pass. A merge to `main` publishes the image in the browser flasher, so do the first hour before the merge.

Read the serial lines at 115200 baud. Only the owner decides when a unit is flashed.

Where a number comes from: **source** is a limit in the code, **calculated** comes from the sizes in the linked image, **estimate** needs this check. The check numbers are shared by the Client and Gateway repositories.

## Before the first flash

- [ ] CI is green on the exact commit, including the stack and memory checks.
- [ ] Update the application only. Do not erase the flash: the stored records must survive.
- [ ] Try the image on a bench unit first, not on an installed one.
- [ ] Write down from the old firmware, before the update: the output of `status` and `heap`, and the newest record of each node on the website.
- [ ] Keep the old image, so that you can go back.

## First hour

| # | Check | Command or line | Pass | Fail |
|---|---|---|---|---|
| 27 | Outbox survived | `Durable outbox online`; `status`: `outbox_unsent= outbox_used=` | Online, and unsent as before the update | `Durable outbox offline`. Put the old image back |
| 28 | Boot scan | Time from boot to `Durable outbox online`, old and new image | Less than 5 s longer (estimate; the 512-byte buffer reads more flash) | Longer: note both times and look for the cause before more units are updated |
| 29 | Idle heap | `heap`: `now free= largest=` | Free at least 50,176 and largest at least 17,396 (source). Expected about 80,000 with 802.1X (measured 2026-12-23: 80,096), or 87,000 without (calculated) | Below 50,176 between exchanges |
| 30 | Exchanges start | `/api/status`: `website.heapSkips`, `website.syncRescues` | `syncRescues` 0, `heapSkips` nearly constant | Both grow |
| 31 | Clock | `status`: `clock_source= clock_refusals=` | A source is named | No source: set one with `wifi-ntp <host>` |
| 32 | Records leave | `status`: `outbox_unsent= oldest_age_s=` | Both fall to nearly 0 | `oldest_age_s` keeps growing |

## 24 hours

| # | Check | How | Pass |
|---|---|---|---|
| 33 | Memory with everything active | LoRa, 802.1X, own access point, page open and a backlog; `heap` every few hours | `worst_min` stops falling and stays above 0 with room to spare. Calculated for a RADIUS login at the worst moment: about 7 KB too little, so a failed and repeated exchange is possible there |
| 34 | Stacks | `status`: the five `..._stack_min` values | At least 1,024 each |
| 35 | Every node arrives | Website, one power and one gas node | All 24 hourly records; all checkpoints |

## Faults, bench unit only

| # | Check | How | Pass |
|---|---|---|---|
| 36 | One node without a card | Leave one node unbound and fill the outbox to three quarters | `[Outbox] ... moved to the end in X ms`. The other nodes continue |
| 37 | Duration of a move | X from check 36 | Below 1,000 ms. Above that, look for late LoRa acknowledgements |
| 38 | Several refusing nodes | Bench server refuses all records of three nodes | A fourth node arrives within 10 minutes per record |
| 39 | Wrong server rule | Bench server answers 400 for one node, 20 records | At most 5 are given up. After the correction the rest arrives |
| 40 | First status after the first record | New node, record before status | The record is delivered. A log line names the node |
| 41 | RADIUS outage | Stop RADIUS for ten attempts, then enter a wrong password three times | No lock after the outage, a lock after the third wrong password. **Use a test account, not an employee's** |
| 42 | Access point off | Switch it off for 10 minutes while a backlog is sent | The state leaves "connected" within a minute, and uploads continue afterwards |
| 43 | Certificate check and profile change | `wifi-enterprise-learn <ssid>`, then `wifi-enterprise-clear` | `heap` shows no user of the turn, uploads continue on the fallback network |
| 44 | Power cuts | Ten times, during uploads and during a move | Outbox online after each start, no record missing on the website |
| 46 | Refused node next to live readings | Bench server refuses all 40 records of one node, two other nodes send live readings | At most about 25 refused requests per hour after the first hour |
| 47 | One refused record of a healthy node | As check 46, and the server also answers 425 once for another node | The later readings of that node arrive within 30 minutes |

## After the checks

Write the measured values with date, image and unit into [VERIFICATION.md](VERIFICATION.md) and the [memory map](MEMORY.md). Only then reduce task stacks, change a heap limit, or call a problem of an installed unit solved.

The checks of the Client are in its repository, `agentic/workflows/board-checklist.md`.
