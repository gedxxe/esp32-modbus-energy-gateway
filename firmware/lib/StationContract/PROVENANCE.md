# StationContract provenance

Unmodified application headers from `gedxxe/esp32-modbus-energy`, commit `d7ede3140f594f2282fabe1e14e677088a3d867a` (4.2.0-rc.17) on `LoraExperimentalv0.3.4`. See `provenance.json` for the source paths and SHA-256 hashes.

`include/lora_app_payload.h` defines wire-v7 application kinds 1 to 4 (magic 0x4D, application version 1, 32-byte ceiling), both heartbeat lengths and the website event adapter. The Gateway uses the Client's decoder and event builder directly. Update this library from a reviewed Client commit and run `python tools/check_vendor.py` and the cross-repository suite.
