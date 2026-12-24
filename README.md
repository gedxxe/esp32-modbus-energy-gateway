# ESP32 Modbus Energy LoRa Gateway

This firmware turns a **Heltec WiFi LoRa 32 V3.4** into a LoRa receiver for power meters and gas flow meters. Each meter is connected to an [Energy Station Client](https://github.com/gedxxe/esp32-modbus-energy) on the same type of board. [Fig. 1](#fig-system-overview) shows the way of a reading.

<a id="fig-system-overview"></a>

![Fig. 1. From the meter to the website](docs/assets/system-overview.svg)

The Gateway

- receives encrypted readings from up to 128 registered Clients,
- confirms a power checkpoint or a gas hourly record only after it was written to flash and read back,
- sends stored records to the website over HTTPS and keeps them until the website has accepted them,
- shows Clients, readings and diagnostics on a local dashboard that works without internet,
- offers a CSV download when there is no website.

## Images

| Environment | Radio | Use |
| --- | --- | --- |
| `heltec_v3_adaptive` | Adaptive-LoRa wire v7, FRESHNESS scheduler | **Production.** The browser flasher installs this image |
| `heltec_v3_adaptive_rotation` | Adaptive-LoRa wire v7, ROTATION scheduler | Comparison of the schedulers |
| `heltec_v3` | Energy Station wire v1 | Clients that still use wire v1. No website connection |

Gateway and Client must use the same radio protocol.

## Hardware and versions

| Item | Value |
| --- | --- |
| Board | Heltec WiFi LoRa 32 V3.4: ESP32-S3, 8 MB flash, no external RAM |
| Radio | SX1262 on the board, 863 to 928 MHz |
| PlatformIO | Core 6.1.19, pioarduino 55.03.311 (Arduino 3.3.11, ESP-IDF 5.5) |
| Libraries | RadioLib 7.8.1, ArduinoJson 7.3.1 |
| Adaptive-LoRa | 0.3.0-alpha.1, commit `c95ee94` |
| Dashboard build | Node.js 22, React 18.3.1 |

## Quick start

1. Connect an antenna to both boards. **Never transmit without an antenna.**
2. Open the [USB flasher](https://gedxxe.github.io/esp32-modbus-energy-gateway/) in Chrome or Edge on a computer. Install the Gateway image and then the Client image. Erase the flash only for a first installation.
3. Join the Wi-Fi `Midea-Gateway-…` with the password on the display and open `http://192.168.4.1`. Set your own password and a different access code under **Provisioning, Gateway access** and restart, before you create the network. The [manual](docs/MANUAL.md#open-the-dashboard-and-protect-it) shows each step.
4. Choose **Create network** with the regional profile of your site, and **Add Client**. Download the Client file, install it on the Client and delete it. Restart both boards.
5. Wait for the first contact. A network with the Indonesian profile needs about 61 minutes before its first transmission.
6. For the website, install `gateway_credentials.json` and the factory Wi-Fi under **Website**.

The [manual](docs/MANUAL.md#4-first-start-and-pairing) describes every step.

To build the image, open the folder **`firmware/`** in VS Code with PlatformIO, or run this in the computer terminal:

```sh
python -m platformio run --project-dir firmware -e heltec_v3_adaptive
```

## Documents

- [Manual](docs/MANUAL.md): installation, website connection, operation, recovery, troubleshooting
- [Technical reference](docs/REFERENCE.md): protocols, record delivery, memory, radio rules, evidence
- [Website contract](docs/engineering/WEBSITE_CONTRACT_V0_2_0.md): messages between Gateway, Client and website
- [Changelog](CHANGELOG.md)

## Limits that matter

- **Not proven on hardware:** a reading of a real meter that travels over LoRa through the Gateway to the website, several Clients on real radios, range at a site, and 24 hours of operation. The [evidence table](docs/REFERENCE.md#evidence) shows what was tested.
- The default of 915 MHz is a software setting and **not a permission to transmit**. The operator is responsible for frequency, power, filter and equipment approval.
- The outbox stores up to 2,040 records. When it is full, further records stay on the Clients.
- The Client sees the first offer of a durable record as missing. The Gateway confirms it on a later turn.
- The dashboard uses HTTP without encryption, and the Gateway stores keys and passwords in unencrypted flash. Set an access password and protect the board.
- An update keeps the data. Erasing the flash or uploading a file system image deletes stored records.

## Licence

GPL-3.0-only, see [LICENSE](LICENSE). Parts of other projects are listed in [NOTICE](NOTICE) and [licenses](licenses).

## Bahasa Indonesia

Firmware ini menjadikan **Heltec WiFi LoRa 32 V3.4** sebagai penerima LoRa untuk power meter dan flow meter gas. Setiap meter terhubung ke [Client Energy Station](https://github.com/gedxxe/esp32-modbus-energy) dengan jenis board yang sama. [Gambar 1](#fig-system-overview) menunjukkan jalur data. Gateway menyimpan data di flash, menampilkannya di dasbor lokal, lalu mengirimkannya ke situs web melalui HTTPS.

**Mulai cepat**

1. Pasang antena di kedua board. **Jangan memancar tanpa antena.**
2. Buka [flasher USB](https://gedxxe.github.io/esp32-modbus-energy-gateway/) dengan Chrome atau Edge di komputer. Pasang firmware Gateway, lalu firmware Client. Hapus seluruh flash hanya pada pemasangan pertama.
3. Sambungkan ke Wi-Fi `Midea-Gateway-…` dengan password yang tampil di layar Gateway, buka `http://192.168.4.1`, lalu atur password di **Provisioning, Akses gateway**.
4. Pilih **Buat jaringan** sesuai profil regional lokasi, lalu **Tambah Client**. Unduh file Client, pasang di Client, hapus file unduhannya, dan nyalakan ulang kedua board.
5. Tunggu kontak pertama. Jaringan dengan profil Indonesia memerlukan sekitar 61 menit sebelum transmisi pertama.
6. Untuk situs web, pasang `gateway_credentials.json` dan Wi-Fi pabrik di halaman **Situs web**.

**Batasan penting**

- Pengiriman data meter asli lewat LoRa sampai ke situs web, beberapa Client sekaligus, jangkauan di lokasi, dan operasi 24 jam **belum terbukti** pada perangkat keras.
- Frekuensi bawaan 915 MHz adalah setelan perangkat lunak, **bukan izin memancar**. Operator bertanggung jawab atas frekuensi, daya, filter, dan sertifikasi perangkat.
- Jika antrean penyimpanan (2.040 data) penuh, data berikutnya tetap tersimpan di Client.
- Pembaruan firmware mempertahankan data. Menghapus flash atau mengunggah image sistem berkas akan menghapus data tersimpan.

Petunjuk lengkap tersedia dalam bahasa Inggris di [manual](docs/MANUAL.md).
