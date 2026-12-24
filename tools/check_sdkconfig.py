#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Build or reuse the verified Client/Gateway SDK and check what the image links."""

import argparse
import configparser
import hashlib
from io import StringIO
import json
from pathlib import Path
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

TARGETS = ("heltec_v3_adaptive", "heltec_v3_adaptive_rotation", "heltec_v3_adaptive_stress")
TLS = {
    "CONFIG_MBEDTLS_ASYMMETRIC_CONTENT_LEN": "y",
    "CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN": "16384",
    "CONFIG_MBEDTLS_SSL_OUT_CONTENT_LEN": "4096",
}
SYMMETRIC = "CONFIG_MBEDTLS_SSL_MAX_CONTENT_LEN"
SHARED = {
    **TLS,
    "CONFIG_ARDUINO_EVENT_RUNNING_CORE": "0",
    "CONFIG_ARDUINO_EVENT_RUN_CORE0": "y",
    "CONFIG_ARDUINO_EVENT_RUN_CORE1": "n",
    "CONFIG_ARDUINO_RUNNING_CORE": "0",
    "CONFIG_ARDUINO_RUN_CORE0": "y",
    "CONFIG_ARDUINO_RUN_CORE1": "n",
    "CONFIG_ESP32S3_SPIRAM_SUPPORT": "n",
    "CONFIG_ESP32_WIFI_AMPDU_RX_ENABLED": "n",
    "CONFIG_ESP32_WIFI_AMPDU_TX_ENABLED": "n",
    "CONFIG_ESP32_WIFI_DYNAMIC_RX_BUFFER_NUM": "12",
    "CONFIG_ESPTOOLPY_FLASHSIZE": '"8MB"',
    "CONFIG_ESPTOOLPY_FLASHSIZE_16MB": "n",
    "CONFIG_ESPTOOLPY_FLASHSIZE_8MB": "y",
    "CONFIG_ESP_HTTP_CLIENT_ENABLE_HTTPS": "y",
    "CONFIG_ESP_SLEEP_POWER_DOWN_FLASH": "n",
    "CONFIG_ESP_SYSTEM_PD_FLASH": "n",
    "CONFIG_ESP_WIFI_AMPDU_RX_ENABLED": "n",
    "CONFIG_ESP_WIFI_AMPDU_TX_ENABLED": "n",
    "CONFIG_ESP_WIFI_DISABLE_KEY_USAGE_CHECK": "n",
    "CONFIG_ESP_WIFI_DYNAMIC_RX_BUFFER_NUM": "12",
    "CONFIG_ESP_WIFI_ENTERPRISE_SUPPORT": "y",
    "CONFIG_ESP_WIFI_MBEDTLS_TLS_CLIENT": "y",
    "CONFIG_LWIP_IP_FORWARD": "n",
    "CONFIG_LWIP_IPV4_NAPT": "n",
    "CONFIG_LWIP_IPV4_NAPT_PORTMAP": "n",
    "CONFIG_LWIP_TCP_SND_BUF_DEFAULT": "2872",
    "CONFIG_MBEDTLS_CERTIFICATE_BUNDLE": "y",
    "CONFIG_MBEDTLS_CERTIFICATE_BUNDLE_DEFAULT_FULL": "y",
    "CONFIG_MBEDTLS_DYNAMIC_BUFFER": "y",
    "CONFIG_MBEDTLS_DYNAMIC_FREE_CONFIG_DATA": "n",
    "CONFIG_MBEDTLS_DYNAMIC_FREE_CA_CERT": "n",
    "CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC": "n",
    "CONFIG_MBEDTLS_HAVE_TIME_DATE": "y",
    "CONFIG_MBEDTLS_INTERNAL_MEM_ALLOC": "y",
    "CONFIG_MBEDTLS_SSL_KEEP_PEER_CERTIFICATE": "y",
    "CONFIG_MBEDTLS_SSL_PROTO_DTLS": "n",
    "CONFIG_SPIRAM": "n",
    "CONFIG_TCP_SND_BUF_DEFAULT": "2872",
}
SHARED_REMOVALS = {
    "CONFIG_BLE_MESH_ALLOC_FROM_PSRAM_FIRST", "CONFIG_BLE_MESH_MEM_ALLOC_MODE_EXTERNAL",
    "CONFIG_BT_NIMBLE_MEM_ALLOC_MODE_EXTERNAL", "CONFIG_DEFAULT_PSRAM_CLK_IO", "CONFIG_DEFAULT_PSRAM_CS_IO",
    "CONFIG_ESP32_WIFI_RX_BA_WIN", "CONFIG_ESP32_WIFI_TX_BA_WIN", "CONFIG_ESP_COREDUMP_USE_STACK_SIZE",
    "CONFIG_ESP_SLEEP_PSRAM_LEAKAGE_WORKAROUND", "CONFIG_ESP_WIFI_RX_BA_WIN", "CONFIG_ESP_WIFI_TX_BA_WIN",
    "CONFIG_FATFS_ALLOC_PREFER_EXTRAM", "CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM",
    "CONFIG_LITTLEFS_MALLOC_STRATEGY_SPIRAM", "CONFIG_MBEDTLS_SSL_DTLS_CONNECTION_ID", "CONFIG_MBEDTLS_SSL_DTLS_SRTP",
    "CONFIG_MDNS_MEMORY_ALLOC_SPIRAM", "CONFIG_MDNS_TASK_CREATE_FROM_SPIRAM", "CONFIG_NIMBLE_MEM_ALLOC_MODE_EXTERNAL",
    "CONFIG_NVS_ALLOCATE_CACHE_IN_SPIRAM", "CONFIG_PM_SLP_SPIRAM_HALFSLEEP_ENABLED",
    "CONFIG_PM_SLP_SPIRAM_HALFSLEEP_EXIT_WAIT_DELAY", "CONFIG_STDATOMIC_S32C1I_SPIRAM_WORKAROUND",
}
PROVENANCE_FILES = (
    "sdkconfig", "esp32s3/qio_qspi/include/sdkconfig.h", "esp32s3/lib/libmbedx509.a",
    "esp32s3/lib/libwpa_supplicant.a",
)
TLS_WRAPS = (
    "mbedtls_ssl_write_client_hello", "mbedtls_ssl_handshake_client_step", "mbedtls_ssl_tls13_handshake_client_step",
    "mbedtls_ssl_handshake_server_step", "mbedtls_ssl_tls13_handshake_server_step", "mbedtls_ssl_read",
    "mbedtls_ssl_write", "mbedtls_ssl_session_reset", "mbedtls_ssl_free", "mbedtls_ssl_setup",
    "mbedtls_ssl_send_alert_message", "mbedtls_ssl_close_notify",
)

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
    selected = ("platform", "platform_packages", "board", "framework", "custom_sdkconfig", "custom_component_add", "build_unflags")
    values = {}
    for key, value in options.items():
        if key in selected or key.startswith("board_"):
            values[key] = "\n".join(map(str, value)) if isinstance(value, (list, tuple)) else str(value)
    values["board_build.partitions"] = partition_name
    config["env:sdk"] = values
    output = StringIO()
    config.write(output)
    return output.getvalue()


def provenance(package):
    return {name: hashlib.sha256((package / name).read_bytes()).hexdigest() for name in PROVENANCE_FILES}


def client_seed(core, active, options, sdk):
    if active is None:
        return None
    for stamp in sorted((core / "midea-sdk-cache").glob("*/firmware/verified-sdk.json")):
        try:
            expected = {name.replace("\\", "/"): digest for name, digest in json.loads(stamp.read_text(encoding="utf-8")).items()}
            if expected != active:
                continue
            seed = configparser.ConfigParser(interpolation=None)
            seed.read(stamp.parent / "platformio.ini", encoding="utf-8")
            config = seed["env:heltec_v3"]
            keys = ("platform", "board", "custom_sdkconfig", "custom_component_add", "board_build.memory_type",
                    "board_build.arduino.memory_type", "board_build.psram_type")
            if any(config.get(key, "").strip() != str(options.get(key, "")).strip() for key in keys):
                continue
            defaults = stamp.parent / "sdkconfig.defaults"
            generated = stamp.parent / "sdkconfig.heltec_v3"
            if defaults.is_file() and generated.read_bytes() == sdk.read_bytes():
                return defaults, generated
        except (OSError, ValueError, AttributeError, configparser.Error, KeyError):
            continue
    return None


def prepare_shared_sdk(env):
    project = Path(env.subst("$PROJECT_DIR")).resolve()
    if env.IsIntegrationDump() or env.IsCleanTarget():
        return

    # pioarduino 55.03.311 rejects spaces in IDF build paths and resolves
    # Windows aliases before adding CMake component paths. Prime its library
    # cache in a small physical project beside the packages. The original
    # PlatformIO invocation then builds the real Arduino app in this worktree.
    platform = env.PioPlatform()
    package = Path(platform.get_package_dir("framework-arduinoespressif32-libs")).resolve()
    options = env.GetProjectConfig().items(env=env["PIOENV"], as_dict=True)
    for key in ("custom_sdkconfig", "custom_component_add"):
        options[key] = env.GetProjectOption(key, "")
    sdk = package / env.BoardConfig().get("build.mcu") / "sdkconfig"
    core = Path(env.subst("$PROJECT_CORE_DIR"))
    try:
        active = provenance(package)
    except FileNotFoundError:
        active = None
    shared = client_seed(core, active, options, sdk)
    if shared:
        print("Using the verified Energy Station Client SDK seed", flush=True)
        defaults, generated = shared
    else:
        defaults, generated = prepare_gateway_seed(env, project, package, options, sdk)
        active = provenance(package)

    failures, _, _ = audit(parse_config(sdk.with_name("sdkconfig.orig").read_text(encoding="utf-8")),
                           parse_config(sdk.read_text(encoding="utf-8")))
    if failures:
        raise ValueError("unexpected shared SDK configuration:\n  " + "\n  ".join(failures))
    for source, name in ((defaults, "sdkconfig.defaults"), (generated, f"sdkconfig.{env['PIOENV']}")):
        target = project / name
        if not target.is_file() or target.read_bytes() != source.read_bytes():
            shutil.copyfile(source, target)

    env.Append(LINKFLAGS=["-Wl,--wrap=" + name for name in TLS_WRAPS])
    build = Path(env.subst("$BUILD_DIR"))
    build.mkdir(parents=True, exist_ok=True)
    (build / "sdk-provenance.json").write_text(json.dumps(active, indent=2) + "\n", encoding="utf-8")


def prepare_gateway_seed(env, project, package, options, sdk):
    partition = project / options["board_build.partitions"]
    ini = bootstrap_ini(options, partition.name)
    fingerprint = hashlib.sha256(ini.encode("utf-8") + partition.read_bytes()).hexdigest()[:16]
    staging = package.parent.parent / "midea-hybrid" / fingerprint
    if any(char.isspace() for char in str(staging)):
        raise ValueError("ESP-IDF needs a PlatformIO packages directory whose physical path has no spaces")

    defaults = staging / "sdkconfig.defaults"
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
    return defaults, generated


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
    for key, value in SHARED.items():
        if after.get(key, "n") != value:
            failures.append(f"{key}: expected {value}, got {after.get(key, '<absent>')}")
    if SYMMETRIC in after:
        failures.append(f"{SYMMETRIC}: must be absent with asymmetric records")

    removed, added = 0, 0
    for key in sorted(before.keys() | after.keys()):
        old, new = before.get(key), after.get(key)
        if old == new or key in SHARED or key == SYMMETRIC:
            continue
        if new is None and (key in SHARED_REMOVALS or key.startswith("CONFIG_SPIRAM_")):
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
    for key, value in SHARED.items():
        expected = {"y": "1", "n": None}.get(value, value)
        actual = defines.get(key)
        # The compiled header expresses legacy aliases as CONFIG references.
        if actual and actual.startswith("CONFIG_"):
            actual = defines.get(actual)
        if actual != expected:
            failures.append(f"compiled sdkconfig.h: {key} must be {expected or '<absent>'}")
    if SYMMETRIC in defines:
        failures.append(f"compiled sdkconfig.h: {SYMMETRIC} must be absent")

    stamp = json.loads((link_map.parent / "sdk-provenance.json").read_text(encoding="utf-8"))
    if stamp != provenance(sdk.parent):
        failures.append("linked SDK differs from the four-file build provenance")
    with link_map.open(encoding="utf-8", errors="replace") as entries:
        if not any("__wrap_mbedtls_ssl_setup" in line for line in entries):
            failures.append("dynamic TLS record wrappers are missing from the link map")

    if failures:
        raise ValueError("unexpected SDK configuration:\n  " + "\n  ".join(failures))
    print(f"PASS: {env}: shared SDK provenance, PEAP and 16384-byte RX / 4096-byte TX dynamic records, "
          f"{removed} prebuilt-only and {added} hybrid-only managed/build symbols")


class CheckSdkconfigTest(unittest.TestCase):
    baseline = """# CONFIG_MBEDTLS_ASYMMETRIC_CONTENT_LEN is not set
CONFIG_MBEDTLS_SSL_MAX_CONTENT_LEN=16384
CONFIG_MBEDTLS_SSL_KEEP_PEER_CERTIFICATE=y
CONFIG_ESP_WIFI_STATIC_RX_BUFFER_NUM=10
CONFIG_BT_ENABLED=y
CONFIG_LWIP_MAX_SOCKETS=10
CONFIG_LWIP_IP_FORWARD=y
CONFIG_LWIP_IPV4_NAPT=y
CONFIG_LWIP_IPV4_NAPT_PORTMAP=y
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
        self.after.update(SHARED)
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

    def test_client_seed_matches_four_files_and_sdk_options(self):
        with tempfile.TemporaryDirectory() as directory:
            core = Path(directory)
            seed = core / "midea-sdk-cache" / "fixture" / "firmware"
            seed.mkdir(parents=True)
            options = {"board": "heltec_wifi_lora_32_V3", "custom_sdkconfig": "CONFIG_SPIRAM=n"}
            (seed / "platformio.ini").write_text("[env:heltec_v3]\nboard = heltec_wifi_lora_32_V3\n"
                                               "custom_sdkconfig = CONFIG_SPIRAM=n\n", encoding="utf-8")
            defaults = seed / "sdkconfig.defaults"
            defaults.touch()
            generated = seed / "sdkconfig.heltec_v3"
            generated.write_text("sdk\n", encoding="utf-8")
            stamp = {name: "fixture" for name in PROVENANCE_FILES}
            (seed / "verified-sdk.json").write_text(json.dumps({name.replace("/", "\\"): value
                                                              for name, value in stamp.items()}), encoding="utf-8")
            self.assertEqual(client_seed(core, stamp, options, generated), (defaults, generated))
            self.assertIsNone(client_seed(core, {**stamp, PROVENANCE_FILES[3]: "stale"}, options, generated))
            self.assertIsNone(client_seed(core, stamp, {**options, "custom_sdkconfig": "CONFIG_SPIRAM=y"}, generated))

    def test_missing_or_wrong_tls(self):
        self.after.pop("CONFIG_MBEDTLS_ASYMMETRIC_CONTENT_LEN")
        self.after["CONFIG_MBEDTLS_SSL_OUT_CONTENT_LEN"] = "16384"
        self.after["CONFIG_MBEDTLS_DYNAMIC_BUFFER"] = "n"
        self.after[SYMMETRIC] = "16384"
        self.assertEqual(len(self.inspect()[0]), 4)

    def test_access_point_is_no_router(self):
        # Without forwarding, Kconfig leaves the two NAT options out.
        for key in ("CONFIG_LWIP_IPV4_NAPT", "CONFIG_LWIP_IPV4_NAPT_PORTMAP"):
            self.after.pop(key)
        self.after["CONFIG_LWIP_IP_FORWARD"] = "n"
        self.assertEqual(self.inspect()[0], [])
        self.after["CONFIG_LWIP_IP_FORWARD"] = "y"
        self.assertEqual(len(self.inspect()[0]), 1)
        options = configparser.ConfigParser(interpolation=None)
        options.read(Path(__file__).parents[1] / "firmware" / "sdkconfig.adaptive.ini", encoding="utf-8")
        for line in options["tls-record-budget"]["custom_sdkconfig"].split():
            key, value = line.split("=")
            self.assertEqual(SHARED.get(key), value, key)
        self.assertIn("CONFIG_LWIP_IP_FORWARD=n", options["tls-record-budget"]["custom_sdkconfig"])

    def test_protected_keys_and_unknown_changes(self):
        for key in self.before[0].keys() - SHARED.keys() - {SYMMETRIC}:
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
    prepare_shared_sdk(env)
elif __name__ == "__main__":
    main()
