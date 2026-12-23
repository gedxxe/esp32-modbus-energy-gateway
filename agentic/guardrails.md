# Guardrails

For work near a board, stored records or secrets. The binding rules and the list of approvals are in [AGENTS.md](../AGENTS.md). An approval covers one action, not the next one. When a permission is denied, report it and do not work around it.

## Boards

- Do not open a serial port, flash or restart a board unless the task says so. Opening a port restarts the board.
- Confirm the board behind the port before each flash. A Client looks the same and holds its own stored readings.
- Never erase the flash of an installed unit, upload a file system (`uploadfs`, `littlefs.bin`) or write a combined factory image. Each of these can destroy records, keys or sequence numbers.
- Keep the old image and the output of `status` and `heap` before an update.
- Never transmit without an antenna or load, or with a radio profile that the site has not approved.
- Do fault tests, power cuts and tests with a refusing server on a bench unit only. Test a RADIUS failure with a test account, because wrong logins can lock the account of an employee. After three wrong passwords the Gateway stops, but every restart allows three more. Do not restart a unit in the state `locked`.

## Stored records

- A record in the outbox can be the only copy that still reaches the website. Do not discard it to make a queue shorter.
- `website-discard` is final. Export the original bytes first and ask the owner.
- Leave an outbox that does not open as it is. Save the event log. Never format to make the error disappear.
- Before a rollback, check that the older image can read the stored records. `heltec_v3` does not write its transmissions into the airtime ledger. After it has transmitted, keep the radio silent for one hour before an Adaptive image starts.
- Never lower a session number, sequence number or cursor, and never copy one from one board to another.

## Secrets

- A Client CSV, a Gateway credential and an enterprise password are secrets. Do not read them into a chat, log, test or commit. Delete a downloaded file after its installation.
- Remove network names, identifiers and addresses before you share serial output.

## Claims

- Say "tested on a computer", "built in CI" or "measured on a board". The word "tested" alone is not enough.
- A connected Client does not prove that its records arrive. Look for the record on the website.
- A silent radio can be waiting for airtime. Read the state before you search for a fault.

## Lessons

- **2026-12-14, records.** An ACK before the verified write would lose a record at a power cut. That is why the first offer is refused.
- **2026-12-16, memory.** The first v0.2.1 build left too little heap and never reached the website. Measure the heap on a board after a change of static data.
- **2026-12-17, reserve.** A reserve that was 4 KiB larger stopped every upload on the bench. A limit that is too strict also stops delivery.
- **2026-12-22, uploads.** An upload failure on a Client led to the audit of both firmwares and to the memory and delivery rules.
- **2026-12-24, documents.** Old texts and figures still showed the ESP32-C3 and old limits. The figures read their values from the source for this reason.
