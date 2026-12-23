# ESP32 Modbus Energy — Gateway LoRa

Firmware gateway untuk **Heltec WiFi LoRa 32 V3.4** (ESP32-S3, SX1262 onboard, 902–928 MHz) yang menerima data power meter dan flow meter gas dari [firmware Client Energy Station](https://github.com/gedxxe/esp32-modbus-energy) yang berjalan di board Heltec yang sama.

Gateway menyediakan dashboard lokal melalui **access point Wi-Fi**. Build Adaptive dapat terhubung ke jaringan Wi-Fi 2,4 GHz sebagai station dan mengirim record Client yang sudah terikat ke kartu melalui endpoint API Gateway HTTPS dalam file kredensial yang diunduh. Outbox durable dan unduhan CSV tetap tersedia saat offline.

## Dua stack radio, satu pemilik per image

| Environment build | Protokol radio | Status |
| --- | --- | --- |
| `heltec_v3` (default) | Energy Station wire v1 (HMAC, POLL/TELEMETRY, checkpoint) | Perilaku gateway sebelumnya, dipindah dari ESP32-C3 ke Heltec V3.4 |
| `heltec_v3_adaptive` | Adaptive-LoRa 0.3.0-alpha.1 wire v7, schedule 4, scheduler **FRESHNESS** | LoraExperimental v0.2.0, cocok dengan Client v0.2.0 |
| `heltec_v3_adaptive_rotation` | Stack wire v7 yang sama, scheduler **ROTATION** | Build kontrol untuk perbandingan scheduler |

Gateway Adaptive mengautentikasi seluruh pertukaran Beacon/Request/Grant/DATA/ACK (AES-CCM, tanda tangan P-256, kredensial AL08 terikat profil), mendukung satu Client (point-to-point) atau hingga 128 Client terdaftar (point-to-multipoint), men-decode record aplikasi Client 17/25/29/32 byte dengan codec Client itu sendiri, dan hanya meng-ACK checkpoint daya atau record gas per jam setelah record ditulis dan dibaca ulang dari flash. Dashboard menampilkan Client yang terhubung, data yang diterima beserta waktu capture Client (WIB) dan umur penerimaan di gateway, serta gauge flow meter dengan geometri yang sama dengan firmware Client.

[Catatan engineering Adaptive v0.2.0](docs/engineering/LORA_GATEWAY_EXPERIMENTAL_V0_2_0.md) · [Hardware](docs/HARDWARE.md) · [Protokol wire v1](docs/NODE_COMPATIBILITY.md) · [Peta memori](docs/id/MEMORY.md)

## Build dan uji

Buka folder **`firmware/`** di VS Code dengan PlatformIO. Jalankan satu build PlatformIO dalam satu waktu. Perintah terminal komputer dari root repository:

```powershell
cd dashboard; npm ci; npm run build; npm test; cd ..
python -m platformio run --project-dir firmware -e heltec_v3
python -m platformio run --project-dir firmware -e heltec_v3_adaptive
python -m platformio run --project-dir firmware -e heltec_v3_adaptive_rotation
python tools/check_vendor.py --self-test
```

Uji native butuh g++ 9+ POSIX (WSL di Windows) dan source Mbed TLS 3.6.6:

```bash
python3 tools/test_adaptive_gateway.py --mbedtls <mbedtls-3.6.6>
python3 tools/test_client_gateway_compatibility.py --client-repo <esp32-modbus-energy> \
    --upstream-repo <Adaptive-LoRa> --mbedtls <mbedtls-3.6.6>
```

## Cara pakai Gateway Adaptive

1. Buka [flasher USB](https://gedxxe.github.io/esp32-modbus-energy-gateway/) di Chrome atau Edge desktop. Flash Gateway, lalu flash setiap Client dengan firmware Client yang sama.
2. Sambungkan ke access point lokal Gateway (terbuka saat penyiapan awal) dan buka alamat dashboard yang ditampilkan di terminal serial saat boot. Di **Provisioning → Akses gateway**, atur password Wi-Fi dan kode akses yang tetap. Di **Provisioning**, pilih **Buat jaringan**, atur profil RF dan kapasitas, lalu pilih **Tambah Client** dan unduh filenya. Reboot Gateway untuk mengaktifkan jaringan.
3. Di panel LoRa Client, unggah file tersebut, pilih Adaptive-LoRa, simpan dan reboot. Hapus file unduhan. Biarkan kedua board menyala. Untuk jaringan baru dengan profil Indonesia, tunggu sekitar 61 menit setelah board terakhir menyala, atau tekan "Lewati tunggu" di dashboard masing-masing jika radio itu tidak memancar dalam satu jam terakhir. Reboot melanjutkan sisa waktu tunggu, tidak mengulang dari awal.

Untuk memasangkan Client lain nanti, pilih **Tambah Client** lagi. Cara menjalankan flasher lokal dan opsi CSV lanjutan ada di [panduan commissioning](docs/engineering/LORA_GATEWAY_EXPERIMENTAL_V0_1_0.md#12-browser-flash-and-pairing).

Untuk mengaktifkan pengiriman ke situs web, unggah `gateway_credentials.json` yang telah diunduh melalui tab **Situs web**. Untuk WPA2-Personal, isi SSID dan kata sandi di pengaturan Wi-Fi pada tab tersebut. Untuk WPA2-Enterprise dengan PEAP/MSCHAPv2, jalankan perintah serial `wifi-enterprise` dan masukkan nama jaringan saat diminta mengisi SSID.

Gateway memakai bundel CA publik bawaan secara default. Jika endpoint memakai CA privat, pasang sertifikat root CA berumur panjang dengan `website-ca`. Sertifikat server yang berumur pendek tetap disajikan oleh server. Setelah sinkronisasi pertama, pilih kartu yang tersedia saat menambah Client di **Provisioning**, atau hubungkan kartu ke Client yang sudah dipasangkan. Lihat [panduan penyiapan uplink Adaptive Gateway](docs/COMMISSIONING.md#adaptive-gateway-uplink).

## Batasan penting

- Satu kanal LoRa half-duplex bersama. Scheduler mengoordinasikan Client yang terdengar, tetapi itu bukan bukti kapasitas fisik; performa RF multi-Client belum diukur.
- Record durable baru di-ACK pada giliran berikutnya (ditolak sampai terverifikasi, lalu DUPLICATE). Percobaan pertama memang dilaporkan ke Client sebagai MISSING.
- Outbox menampung 2048 record durable. Jika penuh, record baru tetap tersimpan di Client. Bila kredensial situs web sudah terpasang, slot dilepas setelah pengiriman dikonfirmasi. Untuk Gateway khusus offline, slot dapat dilepas setelah ekspor CSV.
- Default 915 MHz adalah setelan software, **bukan** izin memancar di lokasi instalasi.
- Build firmware dan simulasi host hanya bukti software. Lihat [catatan engineering](docs/engineering/LORA_GATEWAY_EXPERIMENTAL_V0_1_0.md) untuk prosedur commissioning di bench.

[README English](README.md) · [Lisensi](LICENSE)
