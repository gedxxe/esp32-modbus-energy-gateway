# StationContract provenance

Unmodified application headers from `gedxxe/esp32-modbus-energy`, commit `c8b590e1a16ea9d37152082a94a20bb943a113ab` on `codex/client-v0.2.0`. See `provenance.json` for the source paths and SHA-256 hashes.

`include/lora_app_payload.h` defines wire-v7 application kinds 1–4 (magic 0x4D, application version 1, 32-byte ceiling), both heartbeat lengths and the website event adapter. The Gateway uses the Client's decoder and event builder directly. Update this library from a reviewed Client commit and run `python tools/check_vendor.py` and the cross-repository suite.
