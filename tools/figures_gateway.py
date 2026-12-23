"""Figures of the Gateway: data path, tasks, records, radio."""
from figures import Figure


def system_overview():
    f = Figure("system-overview", 1200, 316, "From the meter to the website",
               "Path of a reading from the meter to the website. The Client sends over Wi-Fi or over LoRa, not over both at the same time. "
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


DRAWINGS = {"system-overview": system_overview}
