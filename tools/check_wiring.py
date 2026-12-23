#!/usr/bin/env python3
"""Cross-check the Heltec V3.4 board adapters, the wiring CSV and the wiring figure.

The legacy wire-v1 radio path reads firmware/include/board/reference.h; the
Adaptive-LoRa path reads the vendored firmware/lib/AdaptiveLoRa/include/board_profile.h.
Both must name the same SX1262 pins, TCXO and RF-switch configuration.
tools/check_docs.py checks all other figures and documents.
"""
import csv
import re
import xml.etree.ElementTree as ET
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
legacy = (ROOT / "firmware/include/board/reference.h").read_text(encoding="utf-8")
adaptive = (ROOT / "firmware/lib/AdaptiveLoRa/include/board_profile.h").read_text(encoding="utf-8")
nets = {"NSS": ("cs", "nss", 8), "SCK": ("sck", "sck", 9), "MOSI": ("mosi", "mosi", 10),
        "MISO": ("miso", "miso", 11), "RESET": ("reset", "reset", 12), "BUSY": ("busy", "busy", 13),
        "DIO1": ("dio1", "dio1", 14)}
with (ROOT / "docs/wiring-heltec-v3.csv").open(newline="", encoding="utf-8") as f:
    rows = {r["net"]: r for r in csv.DictReader(f)}
for signal, (legacy_name, adaptive_name, gpio) in nets.items():
    assert re.search(rf"\b{legacy_name}\s*=\s*{gpio}\b", legacy), f"legacy {signal}"
    assert re.search(rf"\b{adaptive_name}\s*=\s*{gpio};", adaptive), f"adaptive {signal}"
    assert rows[signal]["esp32_s3_gpio"] == f"GPIO{gpio}", f"CSV {signal}"
assert "tcxoVoltage = 1.8f" in legacy and "tcxoVoltage = 1.8f" in adaptive
assert "dio2RfSwitch = true" in legacy
assert "RF switch" in rows["DIO2"]["connection"] and "1.8 V" in rows["DIO3"]["note"], "CSV DIO2 and DIO3"
assert "heltec_wifi_lora_32_V3" in (ROOT / "firmware/platformio.ini").read_text(encoding="utf-8")
figures = {path.name: ET.parse(path).getroot() for path in (ROOT / "docs/assets").glob("*.svg")}
for filename in ["wiring-heltec-v3.svg", "poll-sequence.svg", "channel-access.svg", "gateway-architecture.svg",
                 "record-delivery.svg", "system-overview.svg"]:
    assert filename in figures, filename
for filename, root in figures.items():
    assert root.tag.endswith("svg") and root.attrib.get("viewBox"), filename
# In the wiring figure the two ends of a net stand on one line.
labels = {}
for element in figures["wiring-heltec-v3.svg"].iter("{http://www.w3.org/2000/svg}text"):
    labels.setdefault(element.get("y"), set()).add("".join(element.itertext()))
for signal, (_, _, gpio) in nets.items():
    assert any({f"GPIO{gpio}", rows[signal]["sx1262_signal"]} <= line for line in labels.values()), f"figure {signal}"
print("PASS: Heltec V3.4 SX1262 GPIO map agrees in both radio adapters, the CSV and the figure")
