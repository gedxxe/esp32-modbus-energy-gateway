"""Validate the built Heltec V3.4 layout, image placement and absence of fixture credentials.

    python tools/check_flash_layout.py [ENV ...]   (default: every built heltec_v3* environment)
"""
from pathlib import Path
import json, struct, sys
root = Path(__file__).resolve().parent.parent
envs = sys.argv[1:] or sorted(p.name for p in (root / 'firmware/.pio/build').glob('heltec_v3*')
                              if (p / 'flash-layout.json').is_file())
assert envs, 'No built heltec_v3* environment found'
fixture = json.loads((root / 'docs/lora-v1-vector.json').read_text(encoding='utf-8'))
for name in envs:
    build = root / 'firmware/.pio/build' / name
    layout = json.loads((build / 'flash-layout.json').read_text(encoding='utf-8'))
    assert layout['chip'] == 'esp32s3', name
    assert layout['app_offset'] == 0x20000 and layout['app_capacity'] == 0x300000
    assert layout['boot_app0_removed']
    assert {x['offset'] for x in layout['extra_images']} == {0, 0x8000}
    parts = {}
    data = (build / 'partitions.bin').read_bytes()
    for i in range(0, len(data), 32):
        if struct.unpack_from('<H', data, i)[0] != 0x50aa:
            break
        _, kind, subtype, offset, size, label, flags = struct.unpack_from('<HBBII16sI', data, i)
        parts[label.split(b'\0')[0].decode()] = (kind, subtype, offset, size)
    assert parts['factory'] == (0, 0, 0x20000, 0x300000)
    assert parts['gw_nvs'] == (1, 2, 0xe000, 0xb000)
    assert parts['alora_nvs'] == (1, 2, 0x1a000, 0x5000)
    assert parts['archives'][2:] == (0x320000, 0x4e0000)
    assert 'ota_0' not in parts and 'otadata' not in parts
    app = (build / 'firmware.bin').read_bytes()
    assert len(app) <= 0x300000
    combined = build / 'firmware.factory.bin'
    if combined.is_file():
        image = combined.read_bytes()
        assert image[0x20000:0x20000 + len(app)] == app
        assert set(image[0xe000:0x19000]) <= {255}, 'Unexpected factory content over gateway NVS'
        assert set(image[0x1a000:0x1f000]) <= {255}, 'Unexpected factory content over Adaptive-LoRa NVS'
    assert fixture['key_hex'].encode() not in app
    assert bytes.fromhex(fixture['packet_hex']) not in app
    print(f'PASS {name}: ESP32-S3 factory app @0x20000 ({len(app)} of 3 MiB), gw_nvs, alora_nvs and '
          f'archives at the 8 MB offsets; no boot_app0; no fixture packet/key text')
