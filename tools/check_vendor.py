# SPDX-License-Identifier: GPL-3.0-only
"""Verify the vendored dependencies and shared airtime ledger of the Gateway.

firmware/lib/AdaptiveLoRa     Adaptive-LoRa c95ee94 (identical to the Client copy)
firmware/lib/StationContract  Pinned Energy Station Client application headers
firmware/include/airtime_ledger.h  Header shared with the pinned Client

Without options only the recorded SHA-256 values are checked. With --upstream
and/or --client, every recorded file is also compared with the blob at the
pinned commit of that read-only checkout (git cat-file; nothing is written to
the checkout). --self-test proves that a changed byte is rejected.
"""
import argparse
import hashlib
import json
import shutil
import subprocess
import sys
from pathlib import Path, PurePosixPath
from tempfile import TemporaryDirectory

ROOT = Path(__file__).resolve().parents[1]
ADAPTIVE = ROOT / "firmware/lib/AdaptiveLoRa"
STATION = ROOT / "firmware/lib/StationContract"
UPSTREAM_REPOSITORY = "https://github.com/gedxxe/Adaptive-LoRa.git"
UPSTREAM_COMMIT = "c95ee94bd9d8a8faf2d600e053f406cc01cbeabe"
CLIENT_REPOSITORY = "https://github.com/gedxxe/esp32-modbus-energy.git"
CLIENT_COMMIT = "d7ede3140f594f2282fabe1e14e677088a3d867a"
CLIENT_VERSION = "4.2.0-rc.17"  # FIRMWARE_VERSION of that commit
LEDGER_PATH = "firmware/include/airtime_ledger.h"
LEDGER_SHA256 = "73efb6323427b73577329c8607be3071571187f449bec75461066fc85db5e6c6"
STRESS_PATH = "firmware/include/app/self_http_stress.h"
STRESS_SHA256 = "f8a69e714b857cf479938be72d672f7d69320edd39cbfb5ea676ecf14dc7d0e9"
# Files kept byte-identical with the pinned Client: Gateway path -> (Client path, SHA-256).
SHARED = {
    LEDGER_PATH: ("firmware/include/airtime_ledger.h", LEDGER_SHA256),
    STRESS_PATH: ("firmware/include/self_http_stress.h", STRESS_SHA256),
}
LOCAL_FILES = {".gitattributes", "PROVENANCE.md", "provenance.json", "library.json"}


def _manifest(root, repository, commit):
    manifest = json.loads((root / "provenance.json").read_text(encoding="utf-8"))
    if manifest["repository"] != repository or manifest["commit"] != commit:
        raise ValueError(f"{root.name}: repository or pinned commit mismatch")
    files = manifest["files"]
    if not isinstance(files, dict) or not files:
        raise ValueError(f"{root.name}: empty manifest")
    return manifest, files


def _check_tree(root, files):
    for name, expected in sorted(files.items()):
        path = PurePosixPath(name)
        if ".." in path.parts or "\\" in name or path.as_posix() != name:
            raise ValueError(f"{root.name}: invalid path {name}")
        actual = hashlib.sha256((root / name).read_bytes()).hexdigest()
        if actual != expected:
            raise ValueError(f"{root.name}: SHA-256 mismatch {name}")
    for path in sorted(root.rglob("*")):
        name = path.relative_to(root).as_posix()
        if path.is_symlink() or (path.is_file() and name not in files and name not in LOCAL_FILES):
            raise ValueError(f"{root.name}: unexpected vendor file {name}")


def verify_adaptive(root=ADAPTIVE):
    _, files = _manifest(root, UPSTREAM_REPOSITORY, UPSTREAM_COMMIT)
    if "LICENSE" not in files:
        raise ValueError("AdaptiveLoRa: manifest must include the upstream LICENSE")
    _check_tree(root, files)
    return files


def verify_station(root=STATION):
    _, files = _manifest(root, CLIENT_REPOSITORY, CLIENT_COMMIT)
    _check_tree(root, files)
    return files


def _blob(checkout, commit, path):
    return subprocess.run(["git", "-C", str(checkout), "cat-file", "blob", f"{commit}:{path}"],
                          check=True, capture_output=True).stdout


def verify_shared(path, contents):
    if hashlib.sha256(contents).hexdigest() != SHARED[path][1]:
        raise ValueError(f"{Path(path).name} SHA-256 differs from its shared pin")


def verify_ledger(contents):
    verify_shared(LEDGER_PATH, contents)


def verify_client_texts():
    """The firmware and the dashboard name the pinned Client."""
    for path, text in (("firmware/src/adaptive/runtime.cpp", f'clientCommit() {{ return "{CLIENT_COMMIT}"; }}'),
                       ("dashboard/src/Adaptive.jsx", f"{CLIENT_VERSION} · {{String(view.clientCommit)")):
        if text not in (ROOT / path).read_text(encoding="utf-8"):
            raise ValueError(f"{path} does not name Client {CLIENT_VERSION} ({CLIENT_COMMIT[:7]})")


def compare_with_checkouts(upstream=None, client=None):
    adaptive = verify_adaptive()
    station = verify_station()
    verify_client_texts()
    for path in SHARED:
        verify_shared(path, (ROOT / path).read_bytes())
    # Owner-approved local patches are listed in provenance.json with the hash
    # of the upstream blob they replace; every other file must equal upstream.
    patches = _manifest(ADAPTIVE, UPSTREAM_REPOSITORY, UPSTREAM_COMMIT)[0].get("local_patches", {})
    if upstream:
        for name in adaptive:
            blob = _blob(upstream, UPSTREAM_COMMIT, name)
            if name in patches:
                if hashlib.sha256(blob).hexdigest() != patches[name]["upstream_sha256"]:
                    raise ValueError(f"AdaptiveLoRa/{name}: recorded upstream hash of the local patch is stale")
            elif blob != (ADAPTIVE / name).read_bytes():
                raise ValueError(f"AdaptiveLoRa/{name} differs from upstream {UPSTREAM_COMMIT[:7]}")
    if client:
        header = _blob(client, CLIENT_COMMIT, "firmware/include/version.h").decode("utf-8")
        if f'FIRMWARE_VERSION[] = "{CLIENT_VERSION}"' not in header:
            raise ValueError(f"Client {CLIENT_COMMIT[:7]} is not version {CLIENT_VERSION}")
        for name in adaptive:
            if _blob(client, CLIENT_COMMIT, f"firmware/lib/AdaptiveLoRa/{name}") != (ADAPTIVE / name).read_bytes():
                raise ValueError(f"AdaptiveLoRa/{name} differs from the Client vendored copy")
        for name in station:
            if _blob(client, CLIENT_COMMIT, f"firmware/{name}") != (STATION / name).read_bytes():
                raise ValueError(f"StationContract/{name} differs from Client {CLIENT_COMMIT[:7]}")
        for path, (client_path, _) in SHARED.items():
            verify_shared(path, _blob(client, CLIENT_COMMIT, client_path))
    return len(adaptive), len(station)


def self_test():
    ledger = bytearray((ROOT / LEDGER_PATH).read_bytes())
    ledger[0] ^= 1
    try:
        verify_ledger(ledger)
    except ValueError:
        pass
    else:
        raise AssertionError("a changed byte in airtime_ledger.h was accepted")
    with TemporaryDirectory() as temporary:
        for source, verify, name in ((ADAPTIVE, verify_adaptive, "include/board_profile.h"),
                                     (STATION, verify_station, "include/lora_app_payload.h")):
            copy = Path(temporary) / source.name
            shutil.copytree(source, copy)
            verify(copy)
            data = bytearray((copy / name).read_bytes())
            data[0] ^= 1
            (copy / name).write_bytes(data)
            try:
                verify(copy)
            except ValueError:
                continue
            raise AssertionError(f"a changed byte in {name} was accepted")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--upstream", type=Path, help="read-only Adaptive-LoRa checkout")
    parser.add_argument("--client", type=Path, help="read-only esp32-modbus-energy checkout")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    adaptive, station = compare_with_checkouts(args.upstream, args.client)
    if args.self_test:
        self_test()
    scope = []
    if args.upstream:
        scope.append(f"upstream {UPSTREAM_COMMIT[:7]}")
    if args.client:
        scope.append(f"Client {CLIENT_COMMIT[:7]}")
    print(f"PASS: {adaptive} Adaptive-LoRa and {station} Station contract files match their manifests"
          + (" and " + ", ".join(scope) if scope else "") + (" (self-test passed)" if args.self_test else ""))
    for path, (_, digest) in SHARED.items():
        print(f"PASS: shared {Path(path).name} SHA-256 {digest}")


if __name__ == "__main__":
    try:
        main()
    except (ValueError, AssertionError, subprocess.CalledProcessError) as error:
        sys.exit(f"FAIL: {error}")
