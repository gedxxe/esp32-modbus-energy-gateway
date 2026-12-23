"""Figures of the Gateway: data path, tasks, records, radio."""
import csv, math, re

from figures import INK, PAPER, ROOT, RULE, SOFT, Figure

ON_AIR = "#d9d9d9"
LORA, LIFELINE = "7 4", "2 4"  # dash patterns


def source(path, pattern):
    """The text that the pattern finds in a source file. Stops when the source has changed."""
    found = re.search(pattern, (ROOT / path).read_text(encoding="utf-8"))
    if not found:
        raise SystemExit(f"{path}: '{pattern}' not found, tools/figures_gateway.py needs an update")
    return found[1]


def system_overview():
    f = Figure("system-overview", 1200, 316, "From the meter to the website",
               "Path of a reading from the meter to the website, over Wi-Fi or over LoRa and a Gateway. "
               "The Client stores a record in flash before it sends it.")
    f.zone(218, 20, 292, 274, "Client, Heltec V3.4")
    f.zone(660, 164, 200, 130, "Gateway, Heltec V3.4")
    f.box(40, 88, 108, 64, ["Meter", "power or gas"], bold=True)
    f.box(234, 88, 118, 64, ["Core 1", "reads, stores"], "core1", bold=True)
    f.box(380, 88, 106, 64, ["Core 0", "network, page"], "core0", bold=True, size=16)
    f.box(234, 216, 118, 56, ["Flash", "records"], "code", bold=True)
    f.box(684, 208, 152, 64, ["Outbox", "stores, forwards"], "code", bold=True)
    f.box(1010, 88, 150, 64, ["Website", "checks, stores once"], bold=True, size=16)
    f.arrow([(148, 120), (234, 120)], "RS485", at=(183, 113), both=True)
    f.arrow([(352, 120), (380, 120)], both=True)
    f.arrow([(293, 152), (293, 216)], both=True)
    f.arrow([(486, 108), (1010, 108)], "Wi-Fi, HTTPS")
    f.arrow([(433, 152), (433, 240), (684, 240)], "LoRa, encrypted", at=(585, 233), dash="7 4")
    f.arrow([(836, 240), (1085, 240), (1085, 152)], "Wi-Fi, HTTPS", at=(970, 233))
    f.save()


def wiring_heltec_v3():
    with (ROOT / "docs/wiring-heltec-v3.csv").open(newline="", encoding="utf-8") as file:
        nets = {row["net"]: row for row in csv.DictReader(file)}
    volt = source("firmware/include/board/reference.h", r"tcxoVoltage = ([\d.]+)f")
    f = Figure("wiring-heltec-v3", 1200, 400, "Onboard radio connections of the Heltec V3.4",
               "Connections between the ESP32-S3 and the SX1262 radio on the Heltec V3.4. All of them are traces on the board, so nobody wires them. "
               "Only the antenna is fitted by hand, and it must be in place before the board transmits.")
    f.rect(60, 30, 250, 350, lw=1.6)
    f.rect(590, 30, 250, 350, lw=1.6)
    f.text(76, 58, "ESP32-S3", bold=True)
    f.text(715, 58, "SX1262", bold=True, anchor="middle")
    for n, (net, use, out) in enumerate((("NSS", "chip select", True), ("SCK", "clock", True), ("MOSI", "data to the radio", True),
                                         ("MISO", "data from the radio", False), ("RESET", "reset, active low", True),
                                         ("BUSY", "radio busy", False), ("DIO1", "interrupt", False))):
        y = 100 + 42 * n
        f.arrow([(315, y), (585, y)] if out else [(585, y), (315, y)], use)
        f.text(296, y + 5, nets[net]["esp32_s3_gpio"], anchor="end")
        f.text(604, y + 5, nets[net]["sx1262_signal"])
        for x in (305, 585):
            f.rect(x, y - 5, 10, 10, lw=1.2)
    f.line([(212, 90), (204, 90), (204, 236), (212, 236)])
    f.text(192, 168, "SPI bus", anchor="end")
    f.box(960, 80, 120, 82, ["TCXO", "clock source"], bold=True)
    f.box(960, 248, 120, 82, ["RF switch", "send, receive"], bold=True)
    f.arrow([(845, 100), (960, 100)], f"{volt} V")
    f.arrow([(960, 142), (845, 142)], "clock")
    f.arrow([(845, 268), (960, 268)], "control")
    f.arrow([(845, 310), (960, 310)], both=True)
    for y, name in ((100, nets["DIO3"]["sx1262_signal"]), (142, "XTA"), (268, nets["DIO2"]["sx1262_signal"]), (310, "RF")):
        f.text(826, y + 5, name, anchor="end")
        f.rect(835, y - 5, 10, 10, lw=1.2)
    f.line([(1080, 289), (1130, 289), (1130, 215)], lw=1.2)
    f.line([(1108, 187), (1130, 215), (1152, 187)], lw=1.2)
    f.parts.append(f'<circle cx="1105" cy="289" r="6" fill="{PAPER}" stroke="{INK}" stroke-width="1.2"/>')
    f.text(1130, 172, "Antenna", bold=True, anchor="middle")
    f.text(1125, 316, "IPEX", 15, anchor="middle")
    f.text(1125, 335, "connector", 15, anchor="middle")
    f.save()


def gateway_architecture():
    runtime = "firmware/src/adaptive/runtime.cpp"
    jobs = source(runtime, r"storageQ = xQueueCreate\((\d+)")
    done = source(runtime, r"completionQ = xQueueCreate\((\d+)")
    f = Figure("gateway-architecture", 1200, 512, "Tasks, queues and hardware of the Gateway",
               "Tasks of the Adaptive image and what each of them owns. Only alora-radio uses the radio, only alora-storage opens the record files, "
               "and only gw-website talks to the website. The green parts are the paths between the cores. Pairing and changes of saved settings use the queue of storage jobs. The command that skips the airtime wait goes directly to alora-radio.")
    f.zone(210, 16, 220, 480, "Core 1")
    f.zone(690, 16, 300, 480, "Core 0")
    f.box(236, 56, 168, 270, ["alora-radio", "schedule,", "encryption,", "check of records"], "core1", bold=True)
    f.box(236, 404, 168, 64, ["loopTask", "serial console"], "core1", bold=True)
    f.box(716, 56, 248, 198, ["alora-storage", "outbox, index,", "settings"], "core0", bold=True)
    f.box(716, 330, 112, 64, ["httpd, oled", "page, screen"], "core0", bold=True)
    f.box(852, 330, 112, 64, ["gw-website", "uploads, sync"], "core0", bold=True)
    for y, h, name, use in ((56, 58, "Storage jobs", f"queue of {jobs}"), (126, 58, "Finished jobs", f"queue of {done}"),
                            (196, 58, "Record index", "in RAM"), (330, 64, "Status copy", "under a lock")):
        f.box(484, y, 152, h, [name, use], "both", bold=True)
    f.arrow([(404, 85), (484, 85)])
    f.arrow([(636, 85), (716, 85)])
    f.arrow([(716, 155), (636, 155)])
    f.arrow([(484, 155), (404, 155)])
    f.arrow([(716, 225), (636, 225)])
    f.arrow([(484, 225), (404, 225)])
    f.arrow([(404, 300), (560, 300), (560, 330)])
    f.arrow([(636, 362), (716, 362)])
    f.arrow([(560, 394), (560, 436), (404, 436)])
    f.arrow([(772, 330), (772, 254)], "commands", at=(764, 296), anchor="end")
    f.arrow([(908, 254), (908, 330)], "records", at=(900, 296), anchor="end", both=True)
    f.box(30, 56, 126, 64, ["SX1262", "LoRa radio"], bold=True)
    f.arrow([(236, 88), (156, 88)], "SPI", at=(183, 81), both=True)
    f.box(30, 186, 126, 78, ["Flash", "session number,", "airtime"], "code", bold=True)
    f.arrow([(236, 225), (156, 225)], both=True)
    f.box(30, 404, 126, 64, ["USB", "Serial Monitor"], bold=True)
    f.arrow([(236, 436), (156, 436)], both=True)
    f.box(1044, 106, 126, 98, ["Flash", "records,", "bindings,", "settings"], "code", bold=True)
    f.arrow([(964, 155), (1044, 155)], both=True)
    f.box(1044, 330, 126, 64, ["Website", "Gateway API"], bold=True)
    f.arrow([(964, 362), (1044, 362)], "HTTPS", at=(1017, 355), both=True)
    f.box(1044, 416, 126, 64, ["Browser", "local page"], bold=True)
    f.arrow([(772, 394), (772, 448), (1044, 448)], "own access point, HTTP", at=(882, 441), both=True)
    f.save()


def lifelines(f, *actors):
    """Heads of a sequence diagram with their vertical lines."""
    for x, w, bottom, lines, group in actors:
        f.box(x - w / 2, 16, w, 52, lines, group, bold=True)
        f.parts.append(f'<path d="M{x} 68V{bottom}" stroke="{RULE}" stroke-width="1.1" stroke-dasharray="{LIFELINE}"/>')


def record_delivery():
    contract = "firmware/include/adaptive/website_contract.h"
    first, longest = source(contract, r"!previous \? (\d+)"), source(contract, r"previous >= 150 \? (\d+)")
    source(contract, r"(kSettled = 3600);")  # "first hour" in the text
    row = source(contract, r"kRetiredInRow = (\d+)")
    hold, hold_max = source(contract, r"kFirstHold = (\d+)"), source(contract, r"kLongestHold = (\d+)")
    slot = source("firmware/include/adaptive/outbox.h", r"kSlotBytes = (\d+)")
    again = source("firmware/include/adaptive/station_sink.h", r"re-offers the same bytes after (\d+) s")
    f = Figure("record-delivery", 1200, 684, "Path of a record from the Client to the website",
               "Delivery of one durable record. The Client keeps its copy until the Gateway acknowledges, and the Gateway acknowledges only a record that it has written "
               "and read back. A slot becomes free when its record and all earlier ones are finished. Dashed arrows are LoRa messages.")
    c, r, s, u, w = 110, 370, 640, 880, 1110
    lifelines(f, (c, 150, 342, ["Client", "keeps the record"], None), (r, 150, 342, ["alora-radio", "Gateway"], "core1"),
              (s, 150, 672, ["alora-storage", "Gateway"], "core0"), (u, 150, 616, ["gw-website", "Gateway"], "core0"), (w, 130, 616, ["Website", "stores once"], None))
    f.arrow([(c, 102), (r, 102)], "record", dash=LORA)
    f.arrow([(r, 124), (s, 124)], "storage job")
    f.arrow([(r, 146), (c, 146)], "not acknowledged", dash=LORA)
    f.box(s - 100, 146, 200, 48, [f"Write a slot of {slot} bytes,", "read it back"], "code", size=16)
    f.arrow([(s, 216), (r, 216)], "in the index")
    f.arrow([(c, 246), (r, 246)], f"same record, {again} s later", dash=LORA)
    f.arrow([(r, 276), (c, 276)], "acknowledged", dash=LORA)
    f.box(c - 86, 294, 172, 30, "Go to the next record", size=16)
    f.arrow([(s, 309), (u, 309)], "next record")
    f.arrow([(u, 336), (w, 336)], "one event, HTTPS")
    for y, h, name, lines in ((356, 72, "Accepted", ["The website has stored the event, now or before."]),
                              (428, 88, "Refused", ["The website never takes this record. The Gateway still keeps it in the", f"first hour after a start, and after {row} refusals without an acceptance."]),
                              (516, 88, "Anything else", ["The Gateway keeps the record. If the event has arrived, the website knows its ID and", f"stores it only once. A record refused for another reason waits {hold} to {hold_max} s."])):
        f.rect(24, y, 1160, h, "none", RULE)
        f.text(36, y + 21, name, 16, bold=True)
        for n, line in enumerate(lines):
            f.text(36, y + 43 + 20 * n, line, 15, SOFT)
    f.arrow([(w, 386), (u, 386)], "200 or 201 with the event ID")
    f.arrow([(u, 412), (s, 412)], "mark as accepted")
    f.arrow([(w, 476), (u, 476)], "400 invalid event or|409 event conflict", at=((u + w) / 2, 451))
    f.arrow([(u, 502), (s, 502)], "mark as rejected")
    f.arrow([(w, 546), (u, 546)], "no answer or server error")
    f.box(u - 130, 560, 260, 32, f"Keep, send again after {first} to {longest} s", size=16)
    f.box(s - 100, 620, 200, 48, ["Release finished slots,", "oldest first"], "code", size=16)
    f.save()


def poll_sequence():
    block = source("firmware/include/storage/sequences.h", r"SequenceBlock = (\d+)")
    f = Figure("poll-sequence", 700, 650, "One POLL and its answer",
               "One request in wire v1. The Gateway reserves the sequence number *n* in flash before it sends, so a restart never uses a number twice. "
               "The answer carries *n*. It is the latest sample of the node, not a new meter reading.")
    g, n = 170, 550
    lifelines(f, (g, 150, 640, ["Gateway", "wire v1"], None), (n, 150, 640, ["Node", "Client, wire v1"], None))
    f.box(g - 130, 90, 260, 50, ["Reserve number *n* in flash,", f"in blocks of {block}"], "code", size=16)
    f.box(g - 130, 152, 260, 32, "Check that the channel is free", size=16)
    f.arrow([(g, 214), (n, 214)], "POLL, number *n*", dash=LORA)
    f.arrow([(n, 248), (g, 248)], "TELEMETRY, answer to *n*", dash=LORA)
    f.box(g - 130, 262, 260, 50, ["Check tag, session, sequence", "and number *n*"], size=16)
    f.arrow([(g, 342), (n, 342)], "ACK", dash=LORA)
    f.rect(24, 366, 652, 140, "none", RULE)
    f.text(36, 387, "ACK lost", 16, bold=True)
    f.arrow([(n, 418), (g, 418)], "same TELEMETRY, same bytes", dash=LORA)
    f.box(g - 130, 430, 260, 32, "Known packet: do not use it again", size=16)
    f.arrow([(g, 490), (n, 490)], "ACK again", dash=LORA)
    f.rect(24, 506, 652, 118, "none", RULE)
    f.text(36, 527, "No answer", 16, bold=True)
    f.box(g - 130, 540, 260, 68, ["The request ends at its time limit.", "It is not sent again. The next", "request gets a new number."], size=16)
    f.save()


def airtime(size):
    """Airtime in ms of a packet with the default radio settings, as airtimeUs() in scheduler.cpp."""
    phy = {k: int(source("firmware/include/core/config.h", rf"\b{k} = (\d+)")) for k in ("bw", "preamble", "sf", "cr")}
    symbol = 2 ** phy["sf"] / phy["bw"]
    low = 1 if symbol >= 16 else 0
    payload = 8 + max(0, math.ceil((8 * size - 4 * phy["sf"] + 44) / (4 * (phy["sf"] - 2 * low))) * phy["cr"])
    return (phy["preamble"] + 4.25 + payload) * symbol


def channel_access():
    access = "firmware/include/core/channel_access.h"
    base = int(source(access, r"CadBaseDelayMs = (\d+)"))
    window = int(source(access, r"window = (\d+)u")) * 2  # first attempt: factor 1
    limit = int(source(access, r"CadMaxWindowMs = (\d+)"))
    pause = int(source("firmware/include/core/scheduler.h", r"uint64_t\(airtimeMs\) \* (\d+)"))
    ack, poll, data = (airtime(24 + payload + 16) for payload in (1, 5, 32))
    f = Figure("channel-access", 1200, 366, "Access to the shared channel",
               "Access to the channel in wire v1, not to scale. The ACK goes out before the POLL that has waited longer, and without a channel check. "
               f"After every transmission the Gateway stays silent for {pause} times the airtime. A POLL needs a free channel. On a busy channel it waits for a random time and tries again with the same sequence number. "
               f"The random time grows with each attempt, up to {(base + limit) / 1000:.1f} s. Airtimes with the default radio settings.")
    for y, name, part in ((30, "Nodes", "on the channel"), (120, "Gateway", "radio"), (210, "Gateway", "transmit queue")):
        f.text(40, y + 22, name, bold=True)
        f.text(40, y + 41, part, 15, SOFT)

    def block(x, y, w, lines, air=False):
        f.rect(x, y, w, 50, ON_AIR if air else PAPER, INK, 1.1)
        for n, line in enumerate(lines):
            f.text(x + w / 2, y + 21 + 19 * n, line, 15, anchor="middle")

    block(170, 30, 110, ["TELEMETRY", f"{data:.0f} ms"], True)
    block(540, 30, 110, ["packet of", "another node"], True)
    block(970, 30, 110, ["TELEMETRY", f"{data:.0f} ms"], True)
    block(170, 120, 110, ["listens", ""])
    block(280, 120, 80, ["ACK", f"{ack:.0f} ms"], True)
    block(360, 120, 200, ["silent, listens", f"{math.ceil(ack) * pause / 1000:.1f} s"])
    block(560, 120, 60, ["check:", "busy"])
    block(620, 120, 190, ["listens, random time", f"{base / 1000:.1f} to {(base + window) / 1000:.1f} s"])
    block(810, 120, 60, ["check:", "free"])
    block(870, 120, 80, ["POLL", f"{poll:.0f} ms"], True)
    block(950, 120, 210, ["silent, listens", f"{math.ceil(poll) * pause / 1000:.1f} s"])
    f.rect(170, 208, 700, 24)
    f.text(520, 225, "POLL", 15, anchor="middle")
    f.rect(250, 238, 30, 24)
    f.text(290, 255, "ACK", 15)
    f.line([(170, 290), (1160, 290)], INK, 1.2, arrow=True)
    f.text(1160, 312, "time", 15, anchor="end")
    f.rect(170, 330, 28, 16, ON_AIR, INK, 1.0)
    f.text(208, 343, "transmission", 15)
    f.save()


DRAWINGS = {"system-overview": system_overview, "wiring-heltec-v3": wiring_heltec_v3, "gateway-architecture": gateway_architecture,
            "record-delivery": record_delivery, "poll-sequence": poll_sequence, "channel-access": channel_access}
