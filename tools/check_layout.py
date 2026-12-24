#!/usr/bin/env python3
"""Enforce conventional firmware/ PlatformIO workspace and include ownership."""
from pathlib import Path
import re
import configparser
import subprocess

def option(cfg, section, key, fallback=None):
    """Read a PlatformIO option, following `extends` (configparser does not)."""
    seen = set()
    while section and section not in seen:
        seen.add(section)
        if cfg.has_option(section, key):
            return cfg.get(section, key)
        parent = cfg.get(section, "extends", fallback="").strip()
        section = parent if parent.startswith("env:") or cfg.has_section(parent) else ("env:" + parent if parent else "")
    if fallback is not None:
        return fallback
    raise KeyError(f"{key} not found")


ROOT = Path(__file__).resolve().parent.parent
FW = ROOT / "firmware"
assert not (ROOT / "platformio.ini").exists(), "Root PlatformIO config must not exist"
assert (FW / "platformio.ini").is_file()
assert (FW / "partitions.csv").is_file()
assert (FW / ".vscode/extensions.json").is_file()
assert (FW / ".vscode/settings.json").is_file()
assert (FW / "include/web/assets.h").is_file()
cfg = configparser.ConfigParser(interpolation=None)
cfg.read(FW / "platformio.ini", encoding="utf-8")
assert cfg.get("platformio", "src_dir", fallback="src") == "src"
assert cfg.get("platformio", "include_dir", fallback="include") == "include"
assert cfg.get("platformio", "default_envs") == "heltec_v3"
for env in ("env:heltec_v3", "env:heltec_v3_adaptive", "env:heltec_v3_adaptive_rotation"):
    assert option(cfg, env, "board") == "heltec_wifi_lora_32_V3", env
    assert option(cfg, env, "board_build.partitions") == "partitions.csv", env
    assert "post:../tools/pio_flash_guard.py" in option(cfg, env, "extra_scripts"), env
assert "ADAPTIVE_LORA_SCHEDULER=1" in option(cfg, "env:heltec_v3_adaptive", "build_flags")
assert "ADAPTIVE_LORA_SCHEDULER=0" in option(cfg, "env:heltec_v3_adaptive_rotation", "build_flags")
assert "GATEWAY_STACK_ADAPTIVE" not in option(cfg, "env:heltec_v3", "build_flags")
assert (FW / "src/main.cpp").is_file()
sources = sorted((FW / "src").rglob("*.cpp"))  # vendored lib/ files are checked by check_vendor.py
headers = sorted((FW / "include").rglob("*.h"))
assert len(sources) >= 12 and len(headers) >= 15
# Legacy directories may not be reintroduced as parallel C++ compilation units.
for folder in ("app", "core", "storage", "board", "radio", "web"):
    assert not list((FW / folder).glob("*.cpp"))
    assert not list((FW / folder).glob("*.h"))
check = re.compile(r'^\s*#\s*include\s+"([^"]+)"', re.M)
includes = [FW / "include"] + [FW / "include" / x for x in
           ("app", "core", "storage", "web", "board", "adaptive")]
includes += [FW / "lib/StationContract/include", FW / "lib/AdaptiveLoRa/include", FW / "lib/AdaptiveLoRa/src"]
for source in sources + headers:
    content = source.read_text(encoding="utf-8")
    for name in check.findall(content):
        if not any((parent / name).is_file() for parent in [source.parent, *includes]):
            raise AssertionError(f"Unresolved project include in {source.relative_to(ROOT)}: {name}")
# Every tracked text file is UTF-8. A replacement character shows that an editor
# already lost a byte. check_vendor.py compares the bytes of the vendored files.
BINARY = {".png", ".jpg", ".jpeg", ".gif", ".ico", ".webp", ".woff2", ".pdf", ".bin", ".gz", ".zip"}
tracked = subprocess.check_output(["git", "ls-files", "-z"], cwd=ROOT).decode("utf-8").split("\0")
not_utf8 = []
for name in filter(None, tracked):
    path = ROOT / name
    vendored = name.startswith("firmware/lib/") and path.name != "PROVENANCE.md"  # that text is ours
    if vendored or path.suffix.lower() in BINARY or not path.is_file():
        continue
    for number, line in enumerate(path.read_bytes().split(b"\n"), 1):
        if "\ufffd" in line.decode("utf-8", errors="replace"):
            not_utf8.append(f"{name}:{number}")
if not_utf8:
    raise SystemExit("FAIL: not valid UTF-8, save the file as UTF-8: " + ", ".join(not_utf8))
print(f"PASS: firmware/ PlatformIO workspace, {len(sources)} recursively compiled sources, "
      f"{len(headers)} headers, all local includes resolved, text files are UTF-8")
