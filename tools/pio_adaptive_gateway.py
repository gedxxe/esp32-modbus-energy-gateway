# SPDX-License-Identifier: GPL-3.0-only
"""PlatformIO pre-script for the Adaptive-LoRa Gateway environments.

Refuses to build when a vendored Adaptive-LoRa or Station contract byte has
changed, and reports the scheduler that this image compiles. No ESP-IDF
configuration (custom_sdkconfig) is changed, so the shared SDK cache stays valid.
"""
import sys
from pathlib import Path

Import("env")  # noqa: F821  SCons-provided build environment

tools = Path(env.subst("$PROJECT_DIR")).resolve().parent / "tools"  # noqa: F821
sys.path.insert(0, str(tools))
from check_vendor import verify_adaptive, verify_station  # noqa: E402

verify_adaptive()
verify_station()
defines = {}
for item in env.get("CPPDEFINES", []):  # noqa: F821
    if isinstance(item, (list, tuple)):
        defines[str(item[0])] = str(item[1])
    else:
        defines[str(item)] = "1"
flags = " ".join(str(x) for x in env.get("BUILD_FLAGS", []))  # noqa: F821
rule = defines.get("ADAPTIVE_LORA_SCHEDULER")
if rule is None:
    for token in flags.replace("-D ", "-D").split():
        if token.startswith("-DADAPTIVE_LORA_SCHEDULER="):
            rule = token.split("=", 1)[1]
if rule not in ("0", "1"):
    raise ValueError("Adaptive Gateway builds must set ADAPTIVE_LORA_SCHEDULER to 0 (ROTATION) or 1 (FRESHNESS)")
print("Adaptive-LoRa Gateway build: vendor hashes verified, scheduler="
      + ("FRESHNESS" if rule == "1" else "ROTATION"))
