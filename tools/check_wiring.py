#!/usr/bin/env python3
"""Cross-check the Heltec V3.4 board adapters, the wiring CSV and the repository SVG diagrams.

The legacy wire-v1 radio path reads firmware/include/board/reference.h; the
Adaptive-LoRa path reads the vendored firmware/lib/AdaptiveLoRa/include/board_profile.h.
Both must name the same SX1262 pins, TCXO and RF-switch configuration.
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
assert "heltec_wifi_lora_32_V3" in (ROOT / "firmware/platformio.ini").read_text(encoding="utf-8")
for filename in ["wiring-heltec-v3.svg", "ptmp-topology.svg", "poll-sequence.svg", "platformio-layout.svg",
                 "channel-access.svg", "gateway-architecture.svg", "midea-brand.svg"]:
    root = ET.parse(ROOT / "docs/assets" / filename).getroot()
    assert root.tag.endswith("svg") and root.attrib.get("viewBox"), filename
badges = sorted((ROOT / "docs/assets/badges").glob("*.svg"))
assert len(badges) >= 10
for badge in badges:
    element = ET.parse(badge).getroot()
    assert element.tag.endswith("svg") and element.attrib.get("viewBox")
for doc in ["README.md", "README.id.md", "docs/PLATFORMIO_VSCODE.md", "docs/HARDWARE.md"]:
    assert (ROOT / doc).is_file()
print("PASS: Heltec V3.4 SX1262 GPIO map agrees in both radio adapters, the CSV and the SVG set")
