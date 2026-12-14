# Adaptive-LoRa Gateway dependency

Unmodified blobs from https://github.com/gedxxe/Adaptive-LoRa.git commit `c95ee94bd9d8a8faf2d600e053f406cc01cbeabe` (0.3.0-alpha.1, wire 7, schedule 4). The file list and every SHA-256 in [provenance.json](provenance.json) are identical to the vendored copy in the Energy Station Client branch `LoraExperimentalv0.1.0` at `6a9ad29f954b203cb22b253547893d3899b95be8`, so both peers compile the same protocol, scheduler, security and radio sources. See the [license](LICENSE).

The Gateway owns startup, credential loading, the application sink and persistence. No upstream console, display driver, FirmwareRuntime or entry point is included. The Gateway builds RadioLib with RADIOLIB_STATIC_ONLY=1 and uses ADAPTIVE_LORA_SECURE_APP_ONLY=1. ADAPTIVE_LORA_SCHEDULER selects 1 for FRESHNESS or 0 for ROTATION; only the Gateway ranks registry positions. Verify with `python tools/check_vendor.py`.
