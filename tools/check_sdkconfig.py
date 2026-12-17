#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Compare the Adaptive image's linked SDK configuration with its prebuilt baseline."""

import argparse
import configparser
import hashlib
from io import StringIO
from pathlib import Path
import os
import re
import shutil
import subprocess
import sys
import unittest

TARGETS = ("heltec_v3_adaptive", "heltec_v3_adaptive_rotation", "heltec_v3_adaptive_stress")
TLS = {
    "CONFIG_MBEDTLS_ASYMMETRIC_CONTENT_LEN": "y",
    "CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN": "16384",
    "CONFIG_MBEDTLS_SSL_OUT_CONTENT_LEN": "4096",
}
SYMMETRIC = "CONFIG_MBEDTLS_SSL_MAX_CONTENT_LEN"
FIXED = {
    "CONFIG_MBEDTLS_SSL_KEEP_PEER_CERTIFICATE": "y",
    "CONFIG_MBEDTLS_DYNAMIC_BUFFER": "n",
    "CONFIG_MBEDTLS_DYNAMIC_FREE_CONFIG_DATA": "n",
    "CONFIG_MBEDTLS_DYNAMIC_FREE_CA_CERT": "n",
}

# The hybrid dummy project omits these optional Arduino lib-builder components.
# A value change to a key appearing in both files is forbidden even in these menus.
PREBUILT_ONLY_MENUS = {
    "Arduino TinyUSB", "Camera configuration", "CHIP Core", "CHIP Device Layer",
    "CMake Utilities", "ESP Matter", "ESP Matter Bridge", "ESP Matter Console",
    "ESP Matter Controller", "ESP Matter OTA Provider", "ESP-NN", "ESP serial flasher",
    "Espressif Camera Sensors Configurations", "Espressif SCCB Configurations",
    "Espressif Video Configuration", "JPEG Decoder", "OpenThread RCP Update", "USB HOST UVC",
}
PREBUILT_ONLY = {
    "CONFIG_LIB_BUILDER_COMPILE", "CONFIG_LIB_BUILDER_FLASHFREQ", "CONFIG_LIB_BUILDER_FLASHMODE",
}
# These similarly named settings are specific to Matter's commissioning layer.
MATTER_WIFI = {
    "CONFIG_WIFI_CONNECTIVITY_TIMEOUT", "CONFIG_WIFI_NETWORK_COMMISSIONING_DRIVER",
    "CONFIG_WIFI_NETWORK_ENDPOINT_ID", "CONFIG_WIFI_SCAN_COMPLETION_TIMEOUT",
    "CONFIG_WIFI_STATION_RECONNECT_INTERVAL",
}
# Some camera symbols appear again as compatibility aliases outside their menu.
PREBUILT_ONLY_ALIAS = re.compile(r"CONFIG_CAMERA_\w+_\d+x\d+_\d+FPS")
HYBRID_ONLY = {
    "CONFIG_ESP_RMAKER_CONSOLE_USE_REPL", "CONFIG_ESP_RMAKER_MQTT_NETWORK_TIMEOUT_MS",
    "CONFIG_ESP_RMAKER_MQTT_TCP_KEEPALIVE_ENABLE", "CONFIG_ESP_RMAKER_WORK_QUEUE_PREFER_EXT_RAM",
    "CONFIG_ESP_RMAKER_WORK_QUEUE_SIZE", "CONFIG_FMB_MASTER_TIMEOUT_COOLDOWN_MS",
    "CONFIG_LITTLEFS_EXPOSE_RAW_API", "CONFIG_MDNS_ENABLE_BROWSE", "CONFIG_MDNS_TX_QUEUE_MAX",
    "CONFIG_SR_NSN_NSNET3",
}
HYBRID_ONLY_FAMILY = re.compile(r"CONFIG_(?:PIX_CVT_\w+_SUPPORT|SR_WN_WN10S?_\w+)")
# These key families must match even if a future Kconfig moves one into an optional menu.
PROTECTED = re.compile(
    r"CONFIG_(?:(?:ESP(?:32S?\d?|_SYSTEM)?_)?WIFI_|BT_|BLUEDROID_|NIMBLE_|LWIP_|"
    r"FREERTOS_|(?:ESP32S3?_)?SPIRAM|PARTITION_TABLE_|SPI_FLASH_|ESPTOOLPY_|"
    r"FLASH(?:MODE|FREQ|SIZE)_|BOOTLOADER_)"
)
SETTING = re.compile(r"(CONFIG_\w+)=(.*)|# (CONFIG_\w+) is not set")


def bootstrap_ini(options, partition_name):
    # Reproduce the board options that pioarduino incorporates into sdkconfig
    # and its fingerprint, without pulling application source into the IDF pass.
    config = configparser.ConfigParser(interpolation=None)
    selected = ("platform", "platform_packages", "board", "framework", "custom_sdkconfig", "build_unflags")
    values = {}
    for key, value in options.items():
        if key in selected or key.startswith("board_"):
            values[key] = "\n".join(map(str, value)) if isinstance(value, (list, tuple)) else str(value)
    values["board_build.partitions"] = partition_name
    config["env:sdk"] = values
    output = StringIO()
    config.write(output)
    return output.getvalue()


def prepare_hybrid_for_spaced_path(env):
    project = Path(env.subst("$PROJECT_DIR")).resolve()
    if not any(char.isspace() for char in str(project)) or env.IsIntegrationDump() or env.IsCleanTarget():
        return

    # pioarduino 55.03.311 rejects spaces in IDF build paths and resolves
    # Windows aliases before adding CMake component paths. Prime its library
    # cache in a small physical project beside the packages. The original
    # PlatformIO invocation then builds the real Arduino app in this worktree.
    platform = env.PioPlatform()
    package = Path(platform.get_package_dir("framework-arduinoespressif32-libs")).resolve()
    options = env.GetProjectConfig().items(env=env["PIOENV"], as_dict=True)
    partition = project / options["board_build.partitions"]
    ini = bootstrap_ini(options, partition.name)
    fingerprint = hashlib.sha256(ini.encode("utf-8") + partition.read_bytes()).hexdigest()[:16]
    staging = package.parent.parent / "midea-hybrid" / fingerprint
    if any(char.isspace() for char in str(staging)):
        raise ValueError("ESP-IDF needs a PlatformIO packages directory whose physical path has no spaces")

    defaults = staging / "sdkconfig.defaults"
    sdk = package / env.BoardConfig().get("build.mcu") / "sdkconfig"
    generated = staging / "sdkconfig.sdk"
    if not (defaults.is_file() and generated.is_file() and (package / "sdkconfig").is_file()
            and sdk.read_bytes() == generated.read_bytes()):
        print("Preparing Adaptive Arduino IDF libraries in a space-free build directory", flush=True)
        (staging / "src").mkdir(parents=True, exist_ok=True)
        (staging / "platformio.ini").write_text(ini, encoding="utf-8")
        (staging / "src/main.cpp").write_text("void setup() {}\nvoid loop() {}\n", encoding="utf-8")
        shutil.copyfile(partition, staging / partition.name)
        child_env = os.environ.copy()
        child_env["PLATFORMIO_PACKAGES_DIR"] = str(package.parent)
        for key in ("PLATFORMIO_WORKSPACE_DIR", "PLATFORMIO_BUILD_DIR", "PLATFORMIO_SRC_DIR", "PLATFORMIO_INCLUDE_DIR",
                    "PLATFORMIO_LIB_DIR", "PLATFORMIO_LIBDEPS_DIR", "PLATFORMIO_EXTRA_SCRIPTS",
                    "PLATFORMIO_BUILD_FLAGS", "PLATFORMIO_BUILD_SRC_FLAGS"):
            child_env.pop(key, None)
        subprocess.run([env.subst("$PYTHONEXE"), "-m", "platformio", "run", "-e", "sdk"],
                       cwd=staging, env=child_env, check=True)
        if not defaults.is_file() or not generated.is_file() or sdk.read_bytes() != generated.read_bytes():
            raise ValueError("Hybrid SDK bootstrap did not install the generated libraries")
    for source, name in ((defaults, "sdkconfig.defaults"), (generated, f"sdkconfig.{env['PIOENV']}")):
        target = project / name
        if not target.is_file() or target.read_bytes() != source.read_bytes():
            shutil.copyfile(source, target)


def parse_config(text):
    values, menus = {}, {}
    stack = []
    lines = text.splitlines()
    for i, line in enumerate(lines):
        if match := SETTING.fullmatch(line):
            key = match[1] or match[3]
            value = match[2] if match[1] else "n"
            if key in values and values[key] != value:
                raise ValueError(f"conflicting values for {key}")
            values[key] = value
            menus[key] = tuple(stack)
        elif line.startswith("# end of ") and line[9:] in stack:
            while stack.pop() != line[9:]:
                pass
        elif 0 < i < len(lines) - 1 and lines[i - 1] == lines[i + 1] == "#" and line.startswith("# "):
            stack.append(line[2:])
    return values, menus


def audit(prebuilt, effective):
    before, menus = prebuilt
    after, _ = effective
    failures = []
    for key, value in TLS.items():
        if after.get(key) != value:
            failures.append(f"{key}: expected {value}, got {after.get(key, '<absent>')}")
    if SYMMETRIC in after:
        failures.append(f"{SYMMETRIC}: must be absent with asymmetric records")
    for key, value in FIXED.items():
        if after.get(key, "n") != value:
            failures.append(f"{key}: expected {value}, got {after[key]}")

    removed, added = 0, 0
    for key in sorted(before.keys() | after.keys()):
        old, new = before.get(key), after.get(key)
        if old == new or key in TLS or key == SYMMETRIC:
            continue
        if not PROTECTED.match(key) or key in MATTER_WIFI:
            if new is None and (key in PREBUILT_ONLY or PREBUILT_ONLY_MENUS.intersection(menus[key])
                                or PREBUILT_ONLY_ALIAS.fullmatch(key)):
                removed += 1
                continue
            if old is None and (key in HYBRID_ONLY or HYBRID_ONLY_FAMILY.fullmatch(key)):
                added += 1
                continue
        failures.append(f"{key}: {old if old is not None else '<absent>'} -> "
                        f"{new if new is not None else '<absent>'}")
    return failures, removed, added


def linked_sdk(project, link_map):
    # pioarduino copies the rebuilt archives, sdkconfig and sdkconfig.orig into
    # the shared Arduino-libs package. Rotation reuses them on a warm build.
    # The linker map finds the actual package, including an overridden packages_dir.
    with link_map.open(encoding="utf-8", errors="replace") as entries:
        for line in entries:
            entry = line.rstrip().replace("\\", "/")
            if entry.startswith("LOAD ") and entry.endswith("/lib/libmbedtls.a"):
                archive = project / entry[5:]
                return archive.resolve(strict=True).parents[1]
    raise ValueError(f"no linked mbedTLS archive in {link_map}")


def check(env):
    project = Path(__file__).resolve().parents[1] / "firmware"
    build_dir = Path(os.environ.get("PLATFORMIO_BUILD_DIR", project / ".pio/build"))
    link_map = build_dir / env / "firmware.map"
    elf = link_map.with_suffix(".elf")
    if not elf.is_file():
        raise ValueError(f"missing {elf}; build {env} first")
    sdk = linked_sdk(project, link_map)
    prebuilt = parse_config((sdk / "sdkconfig.orig").read_text(encoding="utf-8"))
    effective = parse_config((sdk / "sdkconfig").read_text(encoding="utf-8"))
    failures, removed, added = audit(prebuilt, effective)
    generated = project / f"sdkconfig.{env}"
    if generated.is_file() and parse_config(generated.read_text(encoding="utf-8"))[0] != effective[0]:
        failures.append(f"{generated.name} disagrees with the linked SDK's sdkconfig")

    header = (sdk / "qio_qspi/include/sdkconfig.h").read_text(encoding="utf-8")
    defines = dict(re.findall(r"^#define (CONFIG_\w+) (.+)$", header, re.MULTILINE))
    for key, value in (TLS | FIXED).items():
        expected = {"y": "1", "n": None}.get(value, value)
        if defines.get(key) != expected:
            failures.append(f"compiled sdkconfig.h: {key} must be {expected or '<absent>'}")
    if SYMMETRIC in defines:
        failures.append(f"compiled sdkconfig.h: {SYMMETRIC} must be absent")

    if failures:
        raise ValueError("unexpected SDK configuration:\n  " + "\n  ".join(failures))
    print(f"PASS: {env}: 16384-byte RX and 4096-byte TX, fixed buffers, "
          f"{removed} prebuilt-only and {added} hybrid-only managed/build symbols")


class CheckSdkconfigTest(unittest.TestCase):
    baseline = """# CONFIG_MBEDTLS_ASYMMETRIC_CONTENT_LEN is not set
CONFIG_MBEDTLS_SSL_MAX_CONTENT_LEN=16384
CONFIG_MBEDTLS_SSL_KEEP_PEER_CERTIFICATE=y
CONFIG_ESP_WIFI_STATIC_RX_BUFFER_NUM=10
CONFIG_BT_ENABLED=y
CONFIG_LWIP_MAX_SOCKETS=10
CONFIG_FREERTOS_HZ=1000
CONFIG_PARTITION_TABLE_OFFSET=0x8000
CONFIG_ESPTOOLPY_FLASHSIZE="16MB"
#
# Camera configuration
#
CONFIG_CAMERA_TASK_STACK_SIZE=4096
# end of Camera configuration
"""

    def setUp(self):
        self.before = parse_config(self.baseline)
        self.after, _ = parse_config(self.baseline)
        self.after.pop(SYMMETRIC)
        self.after.update(TLS)
        self.after.pop("CONFIG_CAMERA_TASK_STACK_SIZE")
        self.after["CONFIG_SR_NSN_NSNET3"] = "n"

    def inspect(self):
        return audit(self.before, (self.after, {}))

    def test_expected_diff(self):
        self.assertEqual(self.inspect(), ([], 1, 1))

    def test_bootstrap_forwards_sdk_options(self):
        options = {
            "platform": "https://example.test/platform.zip",
            "framework": ["arduino"],
            "board": "heltec_wifi_lora_32_V3",
            "board_build.arduino.memory_type": "qio_qspi",
            "custom_sdkconfig": "\n" + "\n".join(f"{key}={value}" for key, value in TLS.items()),
            "extra_scripts": ["pre:../tools/check_sdkconfig.py"],
            "build_src_flags": ["-Iinclude/core"],
        }
        config = configparser.ConfigParser(interpolation=None)
        config.read_string(bootstrap_ini(options, "partitions.csv"))
        sdk = config["env:sdk"]
        self.assertEqual(sdk["platform"], options["platform"])
        self.assertEqual(sdk["framework"], "arduino")
        self.assertEqual(sdk["board_build.arduino.memory_type"], "qio_qspi")
        self.assertEqual(sdk["board_build.partitions"], "partitions.csv")
        self.assertEqual(sdk["custom_sdkconfig"], options["custom_sdkconfig"])
        self.assertNotIn("extra_scripts", sdk)
        self.assertNotIn("build_src_flags", sdk)

    def test_missing_or_wrong_tls(self):
        self.after.pop("CONFIG_MBEDTLS_ASYMMETRIC_CONTENT_LEN")
        self.after["CONFIG_MBEDTLS_SSL_OUT_CONTENT_LEN"] = "16384"
        self.after["CONFIG_MBEDTLS_DYNAMIC_BUFFER"] = "y"
        self.after[SYMMETRIC] = "16384"
        self.assertEqual(len(self.inspect()[0]), 5)

    def test_protected_keys_and_unknown_changes(self):
        for key in self.before[0].keys() - TLS.keys() - FIXED.keys() - {SYMMETRIC}:
            with self.subTest(key=key):
                initial = self.after.copy()
                self.after[key] = "unexpected"
                self.assertEqual(len(self.inspect()[0]), 1)
                self.after = initial
        self.after["CONFIG_NEW_OPTION"] = "y"
        self.assertEqual(len(self.inspect()[0]), 1)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("env", nargs="?", choices=TARGETS)
    mode.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        unittest.main(argv=[sys.argv[0]])
    try:
        check(args.env)
    except (OSError, ValueError) as exc:
        parser.exit(1, f"FAIL: {exc}\n")


if "Import" in globals():
    Import("env")  # SCons build hook
    prepare_hybrid_for_spaced_path(env)
elif __name__ == "__main__":
    main()
