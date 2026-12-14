# SPDX-License-Identifier: GPL-3.0-only
"""Shared host-build helpers for the Adaptive Gateway native tests.

The tests need a POSIX C++17 compiler (g++ 9 or newer; the repository's
Windows MinGW 6.3 is too old, so on Windows run them inside WSL) and the
Mbed TLS 3.6.6 sources that the pinned ESP-IDF ships. They are found in
ADAPTIVE_LORA_MBEDTLS_DIR, --mbedtls, or the PlatformIO framework-espidf
package below PLATFORMIO_CORE_DIR (default ~/.platformio).
"""
import hashlib
import os
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SUPPORT = ROOT / "tests/adaptive/support"
MBED_SOURCES = (
    "aes", "aesni", "asn1parse", "asn1write", "bignum", "bignum_core", "bignum_mod",
    "bignum_mod_raw", "ccm", "cipher", "cipher_wrap", "constant_time", "ctr_drbg",
    "ecdsa", "ecp", "ecp_curves", "ecp_curves_new", "hkdf", "hmac_drbg",
    "md", "platform", "platform_util", "sha256",
)


def find_mbedtls(explicit=None):
    candidates = [explicit, os.environ.get("ADAPTIVE_LORA_MBEDTLS_DIR")]
    core = Path(os.environ.get("PLATFORMIO_CORE_DIR", Path.home() / ".platformio"))
    candidates.append(core / "packages/framework-espidf/components/mbedtls/mbedtls")
    for candidate in candidates:
        if not candidate:
            continue
        path = Path(candidate)
        info = path / "include/mbedtls/build_info.h"
        if info.is_file() and '"3.6.6"' in info.read_text(encoding="utf-8", errors="replace"):
            return path
    raise SystemExit("Mbed TLS 3.6.6 sources not found: set ADAPTIVE_LORA_MBEDTLS_DIR or pass --mbedtls")


def mbedtls_objects(mbed, build, sanitize=False):
    """Compile the Mbed TLS subset once per configuration and return the objects."""
    flags = ["-O2", f"-I{mbed / 'include'}", f"-I{mbed / 'library'}", f"-I{SUPPORT}",
             '-DMBEDTLS_CONFIG_FILE="secure_mbedtls_config.h"']
    if sanitize:
        flags += ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
    key = hashlib.sha256((str(mbed) + " ".join(flags)).encode()).hexdigest()[:12]
    out = build / f"mbedtls-{key}"
    out.mkdir(parents=True, exist_ok=True)
    objects = []
    for name in MBED_SOURCES + ("mbedtls_zeroize",):
        source = SUPPORT / f"{name}.c" if name == "mbedtls_zeroize" else mbed / "library" / f"{name}.c"
        obj = out / f"{name}.o"
        if not obj.is_file() or obj.stat().st_mtime < source.stat().st_mtime:
            subprocess.run(["gcc", *flags, "-c", str(source), "-o", str(obj)], check=True)
        objects.append(obj)
    return objects, flags


def cxx_flags(sanitize=False):
    flags = ["-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-DADAPTIVE_LORA_NATIVE_TEST=1",
             "-DADAPTIVE_LORA_SECURE_APP_ONLY=1"]
    if sanitize:
        flags += ["-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-sanitize-recover=all"]
    return flags
