#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Assemble same-origin ESP Web Tools assets from locally built firmware.

Build both FRESHNESS images and run the Client's PlatformIO 'idedata' target.
Pass the Client firmware project directory with --client-project. --check only
verifies the page, its version and the copy of ESP Web Tools, without a build.
"""
import argparse
import hashlib
import json
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys

from check_vendor import CLIENT_COMMIT, CLIENT_VERSION

ROOT = Path(__file__).resolve().parents[1]
FLASH_BYTES = 0x800000
S3_CHIP_ID = 9


def require(condition, message):
    if not condition:
        raise ValueError(message)


def number(value):
    return int(value, 0) if isinstance(value, str) else int(value)


def read_partitions(binary):
    data = binary.read_bytes()
    require(0 < len(data) <= 0x1000 and len(data) % 32 == 0, "invalid partition image size")
    parts = {}
    for at in range(0, len(data), 32):
        magic, kind, subtype, start, size, label, _ = struct.unpack_from("<HBBII16sI", data, at)
        if magic == 0xEBEB:
            require(data[at + 16:at + 32] == hashlib.md5(data[:at], usedforsecurity=False).digest(),
                    "partition table MD5 mismatch")
            break
        require(magic == 0x50AA, "unexpected partition-table marker")
        label = label.split(b"\0", 1)[0].decode("ascii")
        require(label not in parts and start >= 0x9000 and size > 0 and start + size <= FLASH_BYTES,
                f"invalid partition {label}")
        parts[label] = (kind, subtype, start, size)
    else:
        raise ValueError("partition table has no MD5 record")
    extents = sorted((p[2], p[2] + p[3]) for p in parts.values())
    require(all(a[1] <= b[0] for a, b in zip(extents, extents[1:])), "overlapping partitions")
    return parts


def image_size(path, max_bytes, esp=False):
    size = path.stat().st_size
    require(0 < size <= max_bytes, f"{path.name} is outside its partition capacity")
    if esp:
        with path.open("rb") as image:
            header = image.read(24)
        require(len(header) == 24 and header[0] == 0xE9 and header[1] > 0 and
                struct.unpack_from("<H", header, 12)[0] == S3_CHIP_ID,
                f"{path.name} lacks the ESP32-S3 image header")
    return size


def images(gateway_build, client_project):
    gateway = json.loads((gateway_build / "flash-layout.json").read_text(encoding="utf-8"))
    gateway_images = {number(item["offset"]): gateway_build / item["name"] for item in gateway["extra_images"]}
    require(gateway["chip"] == "esp32s3" and gateway["boot_app0_removed"], "unexpected Gateway upload layout")
    require(set(gateway_images) == {0, 0x8000}, "Gateway extra image offsets changed")
    gateway_parts = read_partitions(gateway_images[0x8000])
    require(gateway_parts.get("factory") == (0, 0, 0x20000, 0x300000), "unexpected Gateway factory partition")
    require(not any(p[:2] == (1, 0) for p in gateway_parts.values()), "unexpected Gateway OTA data partition")
    app_offset = number(gateway["app_offset"])
    require(app_offset == gateway_parts["factory"][2], "Gateway upload offset differs from factory partition")
    gateway_images[app_offset] = gateway_build / "firmware.bin"

    pinned = subprocess.check_output(["git", "-C", str(client_project), "rev-parse", "HEAD"], text=True).strip()
    require(pinned == CLIENT_COMMIT, "Client build must come from the pinned commit")
    client_build = client_project / ".pio" / "build" / "heltec_v3"
    meta = json.loads((client_build / "idedata.json").read_text(encoding="utf-8"))
    require(meta["env_name"] == "heltec_v3" and "ADAPTIVE_LORA_SCHEDULER=1" in meta["defines"],
            "Client PlatformIO upload manifest is not the FRESHNESS environment")
    extra = meta["extra"]
    client_images = {number(item["offset"]): client_project / item["path"] for item in extra["flash_images"]}
    require(len(client_images) == len(extra["flash_images"]) and set(client_images) == {0, 0x8000, 0xe000},
            "Client PlatformIO extra image offsets changed")
    require(client_images[0xe000].name == "boot_app0.bin", "Client PlatformIO boot_app0 changed")
    client_parts = read_partitions(client_images[0x8000])
    require(client_parts.get("otadata") == (1, 0, 0xe000, 0x2000), "Client boot_app0 does not target OTA data")
    require(client_parts.get("app0") == (0, 0x10, 0x10000, 0x300000), "unexpected Client OTA slot 0")
    client_images[client_parts["app0"][2]] = client_build / "firmware.bin"
    if "application_offset" in extra:
        require(number(extra["application_offset"]) == client_parts["app0"][2],
                "Client upload offset differs from OTA slot 0")

    for role, parts in (("gateway", gateway_images), ("client", client_images)):
        build = gateway_build if role == "gateway" else client_build
        combined = (build / "firmware.factory.bin").read_bytes()
        require(len(combined) <= FLASH_BYTES, f"{role} combined image exceeds 8 MB flash")
        for offset, image in parts.items():
            content = image.read_bytes()
            require(combined[offset:offset + len(content)] == content,
                    f"{role} combined image disagrees with upload offset for {image.name}")
        offsets = sorted(parts)
        for offset, next_offset in zip(offsets, offsets[1:]):
            capacity = min(next_offset - offset, 0x1000) if offset == 0x8000 else next_offset - offset
            image_size(parts[offset], capacity, esp=offset == 0)
        image_size(parts[offsets[-1]], 0x300000, esp=True)
        yield role, parts


def check_gateway_version(source):
    header = (ROOT / "firmware/include/adaptive/website_contract.h").read_text(encoding="utf-8")
    version = re.search(r'kVersion\[\] = "([^"]+)"', header).group(1)
    require(json.loads((source / "gateway.json").read_text(encoding="utf-8"))["version"] == version and
            f"Flash Gateway ({version} " in (source / "index.html").read_text(encoding="utf-8"),
            f"flasher/ does not name the Gateway version {version}")


def check_client_version(source):
    require(json.loads((source / "client.json").read_text(encoding="utf-8"))["version"] == CLIENT_VERSION and
            f"Flash Client ({CLIENT_VERSION} " in (source / "index.html").read_text(encoding="utf-8"),
            f"flasher/ does not name the Client version {CLIENT_VERSION}")


def check_erase_question(source):
    """Without this option ESP Web Tools erases the whole flash and does not ask."""
    for name in ("gateway.json", "client.json"):
        manifest = json.loads((source / name).read_text(encoding="utf-8"))
        require(manifest.get("new_install_prompt_erase") is True, f"flasher/{name} would erase the board without a question")


def check_web_tools(source):
    """The page runs only the listed files of ESP Web Tools, unchanged, from its own site."""
    folder = source / "esp-web-tools"
    listed = dict(reversed(line.split("  ", 1)) for line in
                  (folder / "SHA256SUMS").read_text(encoding="utf-8").splitlines())
    present = {path.name for path in folder.iterdir()} - {"SHA256SUMS", ".gitattributes"}
    require(present == set(listed), f"flasher/esp-web-tools/ differs from its list: {sorted(present ^ set(listed))}")
    for name, digest in listed.items():
        content = (folder / name).read_bytes()
        require(hashlib.sha256(content).hexdigest() == digest, f"flasher/esp-web-tools/{name} was changed")
        for target in re.findall(r"""(?:\bfrom|\bimport\(?)\s*["']([^"']+)["']""", content.decode("utf-8")):
            require(name == "LICENSE" or target.removeprefix("./") in listed, f"{name} loads {target}, which is not listed")
    page = (source / "index.html").read_text(encoding="utf-8")
    require(re.findall(r"<script\b[^>]*>", page) ==
            ['<script type="module" src="./esp-web-tools/install-button.js">'] and
            "default-src 'none'; script-src 'self';" in page, "flasher/index.html may load another script")
    return sorted(listed)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--client-project", type=Path, help="pinned Client firmware/ directory")
    mode.add_argument("--check", action="store_true", help="only verify flasher/")
    args = parser.parse_args()
    source = ROOT / "flasher"
    check_gateway_version(source)
    check_client_version(source)
    check_erase_question(source)
    web_tools = check_web_tools(source)
    if args.check:
        print(f"PASS flasher/ and {len(web_tools)} files of ESP Web Tools")
        return
    target = ROOT / ".build" / "flasher-site"
    gateway_build = ROOT / "firmware" / ".pio" / "build" / "heltec_v3_adaptive"
    plans = dict(images(gateway_build, args.client_project.resolve()))
    assets = {}
    for role, parts in plans.items():
        manifest_name = f"{role}.json"
        manifest = json.loads((source / manifest_name).read_text(encoding="utf-8"))
        (build,) = manifest["builds"]
        require(build["chipFamily"] == "ESP32-S3", f"invalid chip family for {role}")
        expected = {offset: f"firmware/{role}/{path.name}" for offset, path in parts.items()}
        declared = {item["offset"]: item["path"] for item in build["parts"]}
        require(declared == expected and len(declared) == len(build["parts"]), f"manifest differs from {role} upload layout")
        for offset, path in parts.items():
            assets[expected[offset]] = path
        print(f"PASS {role} ESP32-S3: " + ", ".join(f"{p.name} @0x{x:x} ({p.stat().st_size} B)"
                                                   for x, p in sorted(parts.items())))
    for name, path in assets.items():
        dest = target / name
        dest.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(path, dest)
    (target / "esp-web-tools").mkdir(exist_ok=True)
    for name in ("index.html", "gateway.json", "client.json", *(f"esp-web-tools/{name}" for name in web_tools)):
        shutil.copyfile(source / name, target / name)
    print("PASS assembled .build/flasher-site/")


if __name__ == "__main__":
    try:
        main()
    except (OSError, KeyError, ValueError, subprocess.CalledProcessError) as error:
        sys.exit(f"FAIL flasher assembly: {error}")
