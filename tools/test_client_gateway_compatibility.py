# SPDX-License-Identifier: GPL-3.0-only
"""Cross-repository Client <-> Gateway compatibility test (host state machines).

    python3 tools/test_client_gateway_compatibility.py \
        --client-repo <esp32-modbus-energy checkout> \
        --upstream-repo <Adaptive-LoRa checkout> [--mbedtls DIR] [--sanitize] [--json FILE]

Both checkouts are only read: the pinned commits are exported with
`git archive` into a disposable directory, so uncommitted edits, .pio folders
and local credentials never enter the build. The runner

1. verifies that both commits exist and that this Gateway's vendored
   Adaptive-LoRa and Station contract files are byte-identical to them;
2. compiles the upstream production sources (src/common, src/app) with the
   upstream host fixtures, the Client's encoder, sender and profile gate, and
   this Gateway's sink, outbox and provisioning headers;
3. runs tests/adaptive/test_client_gateway.cpp for FRESHNESS (1) and
   ROTATION (0), each built with the matching ADAPTIVE_LORA_SCHEDULER.

Synthetic credentials only: besides fixture keys, the runner calls upstream
tools/secure_provision.py (needs the Python `cryptography` package) for a bench
profile and the Indonesian ID_920_923 profile, and feeds the resulting CSV files
through the Gateway and Client gates before running the link with the real
airtime accountant (tests/adaptive/test_provisioned_link.cpp). Exit status is nonzero on any failure. Needs a
POSIX g++ 9+ (use WSL on Windows) and Mbed TLS 3.6.6 sources.
"""
import argparse
import json
import subprocess
import sys
import tarfile
import tempfile
import time
from pathlib import Path

from adaptive_build import ROOT, SUPPORT, cxx_flags, find_mbedtls, mbedtls_objects
from check_vendor import CLIENT_COMMIT, UPSTREAM_COMMIT, compare_with_checkouts


def export(repo, commit, target, paths=()):
    archive = target.with_suffix(".tar")
    subprocess.run(["git", "-C", str(repo), "archive", commit, "-o", str(archive), *paths], check=True)
    target.mkdir(parents=True)
    with tarfile.open(archive) as tar:
        tar.extractall(target, filter="data")
    archive.unlink()


def wizard_credentials(tmp, upstream, includes, flags, sources, objects):
    binary = tmp / "pairing-wizard"
    subprocess.run(["g++", *flags, *includes, str(ROOT / "tests/adaptive/test_pairing_wizard.cpp"),
                    *map(str, sources), *map(str, objects), "-o", str(binary)], check=True)
    generated = tmp / "wizard"
    subprocess.run([str(binary), str(generated)], check=True)
    sys.path.insert(0, str(upstream / "tools"))
    import secure_provision as reference
    from cryptography.hazmat.primitives import serialization
    from cryptography.hazmat.primitives.asymmetric import ec

    golden = tmp / "golden"
    golden.mkdir()
    private = (7).to_bytes(32, "big")
    public = ec.derive_private_key(7, ec.SECP256R1()).public_key().public_bytes(
        serialization.Encoding.X962, serialization.PublicFormat.UncompressedPoint)
    generation = bytes(range(16, 32))
    pairs = [bytes(range(32 + i * 16, 48 + i * 16)) for i in range(8)]
    credentials = {}
    for profile, frequency, power, band_filter in (
        ("ID_920_923", 922000, 10, True), ("US_FCC_15_249", 915000, -9, False)
    ):
        radio = dict(rf_profile=profile, frequency_khz=frequency, tx_power_dbm=power, antenna_gain_ddbi=20,
                     feeder_loss_ddb=5, payload_bytes=32, workload="application", band_filter=band_filter)
        digest = reference.network_profile_digest(dict(
            frequency_khz=frequency, tx_power_dbm=power, payload_bytes=32,
            regional_profile_id=reference.regional_profiles.PROFILES[profile]["id"]))
        for capacity in (1, 2, 8):
            name = f"{profile}-{capacity}"
            (golden / name).mkdir()
            entries = [("gateway-1.csv", 1, 1, private + b"".join(pairs[:capacity]))]
            entries.extend((f"client-{node}.csv", 2, node, public + pair)
                           for node, pair in enumerate(pairs[:capacity], 2))
            for filename, role, node, keys in entries:
                expected = golden / name / filename
                reference.write_board(expected, reference.config_blob(role, 7, node, 1, 3000, **radio),
                                      reference.credential_blob(role, 7, node, 1, capacity, generation,
                                                                keys, profile_digest=digest))
                if (generated / name / filename).read_bytes() != expected.read_bytes():
                    raise ValueError(f"wizard CSV diverged from upstream: {name}/{filename}")
            print(f"PASS byte-identical upstream and wizard CSV: {profile} capacity={capacity}", flush=True)
        credentials[f"wizard_{profile}_incremental"] = [
            str(generated / f"{profile}-8" / filename)
            for filename in ("gateway-1.csv", "client-2.csv", "client-3.csv")
        ] + ["incremental"]
    return credentials


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--client-repo", type=Path, required=True)
    parser.add_argument("--upstream-repo", type=Path, required=True)
    parser.add_argument("--mbedtls")
    parser.add_argument("--sanitize", action="store_true")
    parser.add_argument("--json", type=Path, help="write a machine-readable summary")
    parser.add_argument("--investigate-sweep", action="store_true",
                        help="also run the upstream seed-228 128-Client sweep under both schedulers")
    parser.add_argument("--wizard", action="store_true", help="verify golden CSVs and run incremental pairing")
    args = parser.parse_args()
    for repo, commit in ((args.upstream_repo, UPSTREAM_COMMIT), (args.client_repo, CLIENT_COMMIT)):
        subprocess.run(["git", "-C", str(repo), "cat-file", "-e", f"{commit}^{{commit}}"], check=True)
    adaptive, station = compare_with_checkouts(args.upstream_repo, args.client_repo)
    print(f"Provenance: {adaptive} Adaptive-LoRa files = upstream {UPSTREAM_COMMIT[:7]} = Client vendor copy; "
          f"{station} Station contract files = Client {CLIENT_COMMIT[:7]}", flush=True)
    mbed = find_mbedtls(args.mbedtls)
    cache = ROOT / ".build/adaptive"
    cache.mkdir(parents=True, exist_ok=True)
    objects, _ = mbedtls_objects(mbed, cache, args.sanitize)
    summary = {"upstream": UPSTREAM_COMMIT, "client": CLIENT_COMMIT, "runs": []}
    with tempfile.TemporaryDirectory(prefix="client-gateway-") as directory:
        tmp = Path(directory)
        upstream, client = tmp / "upstream", tmp / "client"
        export(args.upstream_repo, UPSTREAM_COMMIT, upstream)
        export(args.client_repo, CLIENT_COMMIT, client, ("firmware/include", "firmware/lib/FortMeter/src"))
        sources = sorted((upstream / "src/common").rglob("*.cpp")) + sorted((upstream / "src/app").glob("*.cpp"))
        includes = [f"-I{SUPPORT}", f"-I{upstream / 'test/support'}", f"-I{upstream / 'test/support/platform'}",
                    f"-I{upstream / 'src'}", f"-I{upstream / 'include'}", f"-I{client / 'firmware/include'}",
                    f"-I{ROOT / 'firmware/include'}", f"-I{mbed / 'include'}",
                    '-DMBEDTLS_CONFIG_FILE="secure_mbedtls_config.h"']
        failed = False
        # Real provisioning artifacts from the pinned upstream tool, generated
        # into private temporary directories (synthetic keys, never reused).
        profiles = {
            # Bench: very low power, no duty limit (attenuated / short range).
            "bench_US_FCC_15_249": ["--frequency-khz", "915000", "--tx-power-dbm", "-9", "--rf-profile", "US_FCC_15_249",
                                    "--antenna-gain-dbi", "2.0", "--feeder-loss-db", "0.5"],
            # Indonesia 920-923 MHz, 1 % per hour; the Gateway must declare a band filter.
            "field_ID_920_923": ["--frequency-khz", "922000", "--tx-power-dbm", "10", "--rf-profile", "ID_920_923",
                                 "--antenna-gain-dbi", "2.0", "--feeder-loss-db", "0.5", "--band-filter"],
        }
        credentials = {}
        for label, options in profiles.items():
            out = tmp / f"creds-{label}"
            subprocess.run([sys.executable, str(upstream / "tools/secure_provision.py"), "--out", str(out),
                            "--network", "7", "--gateway", "1", "--clients", "2", "--interval-ms", "3000",
                            "--workload", "application", "--payload-bytes", "32", *options],
                           check=True, capture_output=True, text=True)
            credentials[label] = [str(out / name) for name in ("gateway-1.csv", "client-2.csv", "client-3.csv")]
        print(f"Generated real AL08 credential sets with upstream secure_provision.py: {', '.join(credentials)}")
        if args.wizard:
            credentials.update(wizard_credentials(tmp, upstream, includes, cxx_flags(args.sanitize), sources, objects))
        for rule, name in ((1, "FRESHNESS"), (0, "ROTATION")):
            binary = tmp / f"cross-{rule}"
            flags = cxx_flags(args.sanitize) + ["-O2", f"-DADAPTIVE_LORA_SCHEDULER={rule}", f"-DCROSS_RULE={rule}",
                                                "-DUNITY_SUPPORT_64", "-Wno-error=unused-parameter"]
            print(f"Compiling Client+Gateway for {name}", flush=True)
            subprocess.run(["g++", *flags, *includes, str(ROOT / "tests/adaptive/test_client_gateway.cpp"),
                            *map(str, sources), *map(str, objects), "-o", str(binary)], check=True)
            started = time.monotonic()
            result = subprocess.run([str(binary)], capture_output=True, text=True)
            print(result.stdout, end="")
            if result.stderr:
                print(result.stderr, end="", file=sys.stderr)
            summary["runs"].append({"scheduler": name, "exit": result.returncode,
                                    "seconds": round(time.monotonic() - started, 1),
                                    "result": result.stdout.strip().splitlines()[-1] if result.stdout else ""})
            failed |= result.returncode != 0
            link = tmp / f"provisioned-{rule}"
            subprocess.run(["g++", *flags, *includes, str(ROOT / "tests/adaptive/test_provisioned_link.cpp"),
                            *map(str, sources), *map(str, objects), "-o", str(link)], check=True)
            for label, files in credentials.items():
                run = subprocess.run([str(link), label, *files], capture_output=True, text=True)
                print(run.stdout, end="")
                if run.stderr:
                    print(run.stderr, end="", file=sys.stderr)
                summary["runs"].append({"scheduler": name, "provisioned_profile": label, "exit": run.returncode,
                                        "result": run.stdout.strip().splitlines()[-1] if run.stdout else ""})
                failed |= run.returncode != 0
            if args.investigate_sweep:
                probe = tmp / f"sweep-{rule}"
                subprocess.run(["g++", *flags, *includes, str(ROOT / "tests/adaptive/test_upstream_sweep.cpp"),
                                *map(str, sources), *map(str, objects), "-o", str(probe)], check=True)
                sweep = subprocess.run([str(probe)], capture_output=True, text=True)
                print(sweep.stdout, end="")
                summary["runs"].append({"scheduler": name, "probe": "upstream_seed228_sweep", "exit": sweep.returncode,
                                        "result": sweep.stdout.strip().splitlines()[0] if sweep.stdout else ""})
                failed |= sweep.returncode != 0
    summary["pass"] = not failed
    if args.json:
        args.json.write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")
    print(("FAIL" if failed else "PASS") + ": Client-Gateway compatibility for FRESHNESS and ROTATION")
    return 1 if failed else 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (subprocess.CalledProcessError, ValueError) as error:
        sys.exit(f"FAIL: {error}")
