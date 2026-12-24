#!/usr/bin/env python3
"""Repository hygiene gate. Never print candidate private values."""
from __future__ import annotations

import hashlib
import re
import subprocess
import sys
from pathlib import Path

PATHS = re.compile(
    rb"(?i)(?:[a-z]:[\\/](?:users|documents and settings)[\\/]|"
    rb"/(?:users|home)/[^\s/]{2,}/|"
    rb"\\\\(?:users|home)\\\\[^\s]+|"
    rb"\blenovo\b)"
)
SECRET_PATTERNS = (
    ("private_key", re.compile(rb"-----BEGIN (?:RSA |EC |OPENSSH |DSA )?PRIVATE KEY-----")),
    ("provider_key", re.compile(rb"\b(?:gh[pousr]_[A-Za-z0-9_]{30,}|github_pat_[A-Za-z0-9_]{30,}|"
                                 rb"AKIA[A-Z0-9]{16}|AIza[A-Za-z0-9_-]{30,}|sk-[A-Za-z0-9_-]{28,})\b")),
    ("embedded_password_url", re.compile(rb"(?i)(?:postgres(?:ql)?|mysql|mongodb(?:\+srv)?):"
                                         rb"//[^\s:/@]+:[^\s/@]{6,}@")),
    ("auth_header", re.compile(rb"(?i)Authorization\s*:\s*(?:Bearer|Basic)\s+[A-Za-z0-9+/_=-]{24,}")),
    # The bearer of a Gateway: 32 random bytes in base64url. Either named, or a
    # bare value with upper case, lower case and a digit.
    ("gateway_bearer", re.compile(rb"(?i:bearer)\W{0,12}[A-Za-z0-9_-]{43}(?![A-Za-z0-9_-])")),
    ("gateway_bearer", re.compile(rb"(?<![A-Za-z0-9_+/=-])(?=[A-Za-z0-9_-]{0,42}[a-z])(?=[A-Za-z0-9_-]{0,42}[A-Z])"
                                  rb"(?=[A-Za-z0-9_-]{0,42}[0-9])[A-Za-z0-9_-]{43}(?![A-Za-z0-9_+/=-])")),
    # A radio credential as the provisioning files hold it, AL07 or AL08.
    ("radio_credential", re.compile(rb"(?i)414c303[78][0-9a-f]{40,}|\bv7,data,hex2bin,[0-9a-f]{16,}")),
    ("mac_address", re.compile(rb"(?<![0-9A-Fa-f:-])[0-9A-Fa-f]{2}([:-])(?:[0-9A-Fa-f]{2}\1){4}[0-9A-Fa-f]{2}"
                               rb"(?![0-9A-Fa-f]|[:-][0-9A-Fa-f])")),
    # 192.168.4.1 is the fixed address of the Gateway's own access point.
    ("private_ipv4", re.compile(rb"(?<![\d.])(?!192\.168\.4\.1(?!\d))(?:10\.OCT|172\.(?:1[6-9]|2\d|3[01])|192\.168)"
                                rb"\.OCT\.OCT(?!\d|\.\d)".replace(b"OCT", rb"(?:25[0-5]|2[0-4]\d|1?\d?\d)"))),
)
SENSITIVE_NAMES = re.compile(
    r"(?i)(?:^|/)(?:\.env(?:\.[^/]+)?|\.netrc|id_rsa|id_ed25519|secrets|credentials)"
    r"(?:$|/)|\.(?:p12|pfx|key|pem|elf|local\.h)$|"
    r"(?:^|/)(?:gateway_credentials[^/]*\.json|client-\d+\.csv)$"
)
# Public test vectors, each as (path, name of the pattern, SHA-256 of the found
# text). Add exactly one line for one vector. Never exempt a whole file.
PUBLIC_VECTORS: set[tuple[str, str, str]] = set()
MAX_DISPLAY = 40


def git(*args: str) -> bytes:
    return subprocess.check_output(["git", *args], stderr=subprocess.DEVNULL)


def scan(path: str, data: bytes) -> list[str]:
    found = []
    if path != "tools/security_audit.py" and PATHS.search(data):
        found.append("personal_machine_path")
    for name, pattern in SECRET_PATTERNS:
        if name not in found and any((path, name, hashlib.sha256(m.group()).hexdigest()) not in PUBLIC_VECTORS
                                     for m in pattern.finditer(data)):
            found.append(name)
    if SENSITIVE_NAMES.search(path):
        found.append("sensitive_filename")
    return found


def self_test() -> int:
    """Synthetic values, put together here so that this file has no finding."""
    token = b"aB3" + b"x" * 40
    credential = b"414c30" + b"38" + b"00" * 40
    mac, colon = [b"02", b"00", b"5e", b"10", b"20", b"30"], b":"
    caught = {
        "gateway_bearer": [b'{"bearer":"' + b"A" * 43 + b'"}', b"Bearer " + token, b"value " + token + b"\n"],
        "radio_credential": [credential, credential.upper(), b"v7,data,hex2" + b"bin," + b"00" * 20],
        "mac_address": [colon.join(mac), b"-".join(mac).upper(), b"MAC " + colon.join(mac) + b"."],
        "private_ipv4": [b"10." + b"1.2.3", b"172." + b"16.0.1", b"172." + b"31.255.254.", b"192." + b"168.4.10",
                         b"192." + b"168.4.2", b"https://192." + b"168.1.1:8443/"],
        "private_key": [b"-----BEGIN " + b"PRIVATE KEY-----"],
    }
    clean = [b"192.168.4.1", b"http://192.168.4.1/", b"192.0.2.10", b"172.32.0.1", b"110.1.2.3", b"10.5.2",
             b"1.10.1.2.3", b"a" * 43, b"CONFIG_" + b"A" * 36, token + b"x", b"sha512-" + token + b"==", b"ab" * 32,
             b"12:34:56", b'"bearer":"..."', b"v7,data,hex2" + b"bin,"]
    path = "example.txt"
    failed = [f"missed {name} #{i}" for name, samples in caught.items() for i, sample in enumerate(samples)
              if name not in scan(path, sample)]
    failed += [f"false finding in clean sample #{i}" for i, sample in enumerate(clean) if scan(path, sample)]
    # An exemption is valid for one value in one file only.
    entry = (path, "mac_address", hashlib.sha256(colon.join(mac)).hexdigest())
    PUBLIC_VECTORS.add(entry)
    if scan(path, colon.join(mac)):
        failed.append("a listed vector is still a finding")
    if not scan("other.txt", colon.join(mac)) or not scan(path, colon.join(mac[::-1])):
        failed.append("a listed vector exempts another file or value")
    PUBLIC_VECTORS.discard(entry)
    for text in failed:
        print(f"FAIL self-test: {text}", file=sys.stderr)
    if not failed:
        print(f"PASS: self-test, {sum(map(len, caught.values()))} findings and {len(clean)} clean samples")
    return 1 if failed else 0


def main() -> int:
    if "--self-test" in sys.argv[1:]:
        return self_test()
    paths = [p.decode() for p in git("ls-files", "-z").split(b"\0") if p]
    hits = []
    for path in paths:
        for name in scan(path, Path(path).read_bytes()):
            hits.append((path, name))
    for path, label in hits[:MAX_DISPLAY]:
        print(f"FAIL {path}: {label}", file=sys.stderr)
    if len(hits) > MAX_DISPLAY:
        print(f"... {len(hits) - MAX_DISPLAY} further hits (redacted)", file=sys.stderr)
    print(f"Current tracked files scanned: {len(paths)}. Findings: {len(hits)}.")
    if "--history" in sys.argv:
        historic = 0
        flagged = 0
        for row in git("rev-list", "--objects", "--all").splitlines():
            sha, _, hint = row.partition(b" ")
            if not hint or git("cat-file", "-t", sha.decode()).strip() != b"blob":
                continue
            size = int(git("cat-file", "-s", sha.decode()))
            if size > 20_000_000:
                continue
            historic += 1
            if PATHS.search(git("cat-file", "blob", sha.decode())):
                flagged += 1
        # Existing historical leaks cannot be removed by an ordinary commit.
        # Force-pushing rewritten history has irreversible effects on clones.
        print(f"Reachable history: {historic} named blobs reviewed; "
              f"{flagged} blobs contain private-path indicators (report only).")
    return 1 if hits else 0


if __name__ == "__main__":
    raise SystemExit(main())
