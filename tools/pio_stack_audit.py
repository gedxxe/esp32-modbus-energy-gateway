# SPDX-License-Identifier: GPL-3.0-only
"""Emit GCC sidecars for stack auditing when explicitly enabled."""
import os

Import("env")

if os.environ.get("MIDEA_STACK_AUDIT") == "1":
    env.AppendUnique(CCFLAGS=["-fstack-usage", "-fcallgraph-info=su"])
