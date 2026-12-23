# SPDX-License-Identifier: GPL-3.0-only
"""Native tests of the Adaptive Gateway application layer.

Compiles the tests in tests/adaptive with the production headers in
firmware/include/adaptive, the vendored Client codec (StationContract) and the
vendored Adaptive-LoRa security/config sources, for both scheduler selectors.
Requires a POSIX g++ 9+ (WSL on Windows) and Mbed TLS 3.6.6 sources.

    python3 tools/test_adaptive_gateway.py [--mbedtls DIR] [--sanitize]
"""
import argparse
import subprocess
import sys

from adaptive_build import ROOT, SUPPORT, cxx_flags, find_mbedtls, mbedtls_objects
from check_vendor import verify_adaptive, verify_station

LIB = ROOT / "firmware/lib/AdaptiveLoRa"
SOURCES = ("common/config/device_config.cpp", "common/config/rf_compliance.cpp",
           "common/protocol/frame_codec.cpp", "common/protocol/multiclient_protocol.cpp",
           "common/protocol/freshness_scheduler.cpp", "common/protocol/secure_crypto.cpp",
           "app/secure_link.cpp")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--mbedtls")
    parser.add_argument("--sanitize", action="store_true", help="AddressSanitizer + UBSan")
    args = parser.parse_args()
    verify_adaptive()
    verify_station()
    mbed = find_mbedtls(args.mbedtls)
    build = ROOT / ".build/adaptive"
    build.mkdir(parents=True, exist_ok=True)
    objects, cflags = mbedtls_objects(mbed, build, args.sanitize)
    includes = [f"-I{LIB / 'include'}", f"-I{LIB / 'src'}", f"-I{ROOT / 'firmware/lib/StationContract/include'}",
                f"-I{ROOT / 'firmware/include'}", f"-I{mbed / 'include'}", f"-I{SUPPORT}",
                '-DMBEDTLS_CONFIG_FILE="secure_mbedtls_config.h"']
    ledger = build / f"airtime-ledger{'-san' if args.sanitize else ''}"
    subprocess.run(["g++", *cxx_flags(args.sanitize), *includes,
                    str(ROOT / "tests/adaptive/test_airtime_ledger.cpp"), "-o", str(ledger)], check=True)
    subprocess.run([str(ledger)], check=True)
    # Fixed seeds. For others: BINARY FIRST COUNT [SLOTS DAYS]
    faults = build / f"outbox-faults{'-san' if args.sanitize else ''}"
    subprocess.run(["g++", *cxx_flags(args.sanitize), "-O2", "-DADAPTIVE_LORA_SCHEDULER=1", *includes,
                    str(ROOT / "tests/adaptive/test_outbox_faults.cpp"), "-o", str(faults)], check=True)
    subprocess.run([str(faults)], check=True)
    for rule in (1, 0):
        binary = build / f"gateway-core-s{rule}{'-san' if args.sanitize else ''}"
        cmd = ["g++", *cxx_flags(args.sanitize), f"-DADAPTIVE_LORA_SCHEDULER={rule}", *includes,
               str(ROOT / "tests/adaptive/test_gateway_core.cpp"), *[str(LIB / "src" / s) for s in SOURCES],
               *[str(o) for o in objects], "-o", str(binary)]
        if args.sanitize:
            cmd.insert(1, "-fsanitize=address,undefined")
        print(f"Compiling gateway core tests, ADAPTIVE_LORA_SCHEDULER={rule}", flush=True)
        subprocess.run(cmd, check=True)
        subprocess.run([str(binary)], check=True)
    print("PASS: gateway core native suite for FRESHNESS and ROTATION builds")


if __name__ == "__main__":
    try:
        main()
    except subprocess.CalledProcessError as error:
        sys.exit(f"FAIL: {error}")
