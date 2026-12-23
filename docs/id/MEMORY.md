# Alokasi memori firmware Gateway

[English](../MEMORY.md) · **Bahasa Indonesia**

Heltec V3.4 tidak punya RAM eksternal. Semua yang dikerjakan Gateway pada saat bersamaan harus muat di RAM 512 KiB di dalam ESP32-S3: kode program, cache, radio LoRa, catatan tersimpan, halaman web, Wi-Fi, dan upload terenkripsi. Halaman ini menunjukkan bagian mana memakai berapa, di core mana, dan apa yang mencegah semuanya kehabisan memori bersama-sama. [Desain firmware](../ARCHITECTURE.md) · [Commissioning](../COMMISSIONING.md)

Ukuran di gambar memakai notasi ilmiah, 1.23 × 10<sup>4</sup> B = 12 300 byte. Tabel memuat byte persisnya. Kolom terakhir menyebut asal angka:

| Asal angka | Arti |
| --- | --- |
| firmware hasil link | Ukuran objek di firmware hasil link |
| kode sumber | Konstanta di kode sumber atau SDK yang dipin |
| lapangan, board uji | Diukur di board |
| komputer | Diukur di komputer dengan sumber SDK dan pengelola heap-nya |
| hitungan, perkiraan | Belum diukur. Masih perlu pemeriksaan di board |

## Peta alamat

<p align="center"><img src="../assets/memory-map.svg" alt="Peta alamat RAM internal dengan kode program, data statis, empat area heap, dan cache sesuai skala." width="920"></p>

<!-- memory:areas -->

| Area | Byte | Catatan |
| --- | ---: | --- |
| Kode program di RAM | 73 984 | kode yang harus tetap jalan saat flash sibuk |
| Data statis | 106 042 | `.data` dan `.bss` |
| Area heap 1, RAM utama | 235 472 | area terbesar |
| Area heap 2, bekas area boot ROM | 26 864 |  |
| Area heap 3, SRAM terpisah | 32 768 |  |
| Area heap 4, RAM cepat RTC | 756 | tanpa DMA |
| RAM lambat RTC, terpakai | 7 272 | tabel kartu dan node, supaya tidak memakai RAM utama |
| Cache | 49 152 | 16 KiB instruksi, 32 KiB data |

<!-- /memory -->

Heap terdiri dari empat area terpisah. Satu alokasi harus muat di salah satu area, jadi jumlah byte bebas tidak menunjukkan apakah blok besar tersedia. Karena itu firmware memeriksa heap bebas dan blok bebas terbesar.

## Kegunaan setiap blok

<p align="center"><img src="../assets/memory-blocks.svg" alt="Blok RAM internal dengan luas sebanding ukurannya, dikelompokkan menurut core 0, core 1, kedua core, SDK, kode, heap tanpa pemilik terukur, dan heap bebas." width="920"></p>

Blok putih berarsir adalah heap yang terpakai tetapi pemiliknya belum terukur. Driver Wi-Fi berupa library tertutup dan tidak melaporkan alokasinya. Sisa ini sengaja ditampilkan. Heap bebas di gambar ini [diukur di board uji](#hasil-ukur-di-board-uji) dengan 802.1X dipakai.

### Data statis

Objek ini ada sejak boot sampai restart. Data statis yang tidak tercantum adalah objek di bawah 1 KB, library C, dan SDK.

<!-- memory:static -->

| Blok | Byte | Core | Dipakai untuk | Asal angka |
| --- | ---: | --- | --- | --- |
| Record index | 33 856 | 0 dan 1 | Mencari setiap catatan tersimpan tanpa membaca flash. Core 0 mengubah, radio mencari | firmware hasil link |
| Log of the last events | 3 584 | 0 dan 1 | Teks yang tampil di dashboard | firmware hasil link |
| Upload state per node | 2 064 | 0 | Catatan berikutnya, jeda, dan penolakan tiap node | firmware hasil link |
| Binding check copy | 1 556 | 0 | Dibaca ulang dari flash sebelum binding baru dipakai | firmware hasil link |
| Gateway status, writer and shared copy | 1 136 | 0 dan 1 | Ditulis radio, disalin task lain dengan lock | firmware hasil link |
| Gateway status, reader copies | 1 136 | 0 | Dashboard dan layar | firmware hasil link |
| Record page | 1 108 | 0 | 16 catatan untuk dashboard, ditulis task penyimpanan | firmware hasil link |
| Console input and status | 1 088 | 1 | Konsol serial | firmware hasil link |
| Page buffer | 1 024 | 0 | Semua halaman dan log keluar lewat buffer ini | firmware hasil link |

<!-- /memory -->

## Core 0 dan core 1

<p align="center"><img src="../assets/memory-cores.svg" alt="Task core 0 dan core 1 dengan prioritas dan ukuran stack, serta antrean dan blok bersama di antaranya." width="920"></p>

Core 1 menjalankan radio LoRa dan konsol serial. Core 0 memegang jaringan, pertukaran data dengan website, penyimpanan, dashboard, dan layar. Upload atau penulisan flash yang lambat jadi tidak bisa menunda slot radio. Radio mencari catatan di indeks tanpa menunggu. Jika indeks sedang dipakai, radio meminta Client mengirim ulang.

### Stack task

<!-- memory:tasks -->

| Blok | Byte | Core | Dipakai untuk | Asal angka |
| --- | ---: | --- | --- | --- |
| alora-radio | 12 288 | 1 | Jadwal LoRa, enkripsi, radio | kode sumber |
| gw-website | 9 216 | 0 | Sync dan upload lewat HTTPS, login Wi-Fi | kode sumber |
| httpd | 9 216 | 0 | Dashboard | kode sumber |
| esp_timer | 8 704 | 0 | Callback timer | kode sumber |
| loopTask | 8 192 | 1 | Konsol serial | kode sumber |
| alora-storage | 8 192 | 0 | Menulis dan membaca catatan di flash | kode sumber |
| wifi | 6 656 | 0 | Driver Wi-Fi | kode sumber |
| sys_evt | 4 608 | 0 | Event Wi-Fi dan IP | kode sumber |
| tcpip | 4 608 | 0 | Stack TCP/IP | kode sumber |
| oled | 4 096 | 0 | Layar | kode sumber |
| arduino_events | 4 096 | 1 | Penangan event framework | kode sumber |
| Tmr Svc | 3 120 | 0 dan 1 | Timer perangkat lunak FreeRTOS | kode sumber |
| ipc0 | 2 048 | 0 | Panggilan core 1 ke core 0 | kode sumber |
| ipc1 | 2 048 | 1 | Panggilan core 0 ke core 1 | kode sumber |
| idle0 | 1 024 | 0 | Task idle dan watchdog | kode sumber |
| idle1 | 1 024 | 1 | Task idle | kode sumber |

<!-- /memory -->

Audit stack (`tools/check_stack.py`) berjalan pada setiap build firmware dan gagal jika cadangan sebuah task terlalu kecil.

### Antrean dan blok heap tetap

<!-- memory:queues -->

| Blok | Byte | Core | Dipakai untuk | Asal angka |
| --- | ---: | --- | --- | --- |
| Storage jobs | 624 | 0 dan 1 | Enam tugas, core 1 ke core 0 | firmware hasil link |
| Finished jobs | 128 | 0 dan 1 | Delapan hasil, core 0 ke core 1 | firmware hasil link |

<!-- /memory -->

<!-- memory:heap -->

| Blok | Byte | Core | Dipakai untuk | Asal angka |
| --- | ---: | --- | --- | --- |
| LoRa runtime | 32 408 | 1 | Driver radio, kunci sesi, dan jadwal | firmware hasil link |
| Wi-Fi buffers, fixed | 25 600 | SDK | 8 buffer terima dan 8 buffer kirim milik driver | kode sumber |
| Client table and its copy | 3 840 | 0 dan 1 | 240 byte per Client, dua kali. Ukuran di sini untuk delapan Client | firmware hasil link |
| Screen buffer | 1 024 | 0 | 128 x 64 piksel | kode sumber |

<!-- /memory -->

### Hanya saat fungsinya dipakai

<!-- memory:optional -->

| Blok | Byte | Core | Dipakai untuk | Asal angka |
| --- | ---: | --- | --- | --- |
| Cards offered by the website | 14 528 | 0 | Sampai dipasangkan. Dibuang saat memori sempit | kode sumber |
| Enterprise Wi-Fi login state | 10 000 | 0 | Selama profil 802.1X dipakai, termasuk task wpa2T | board uji |
| Website certificate | 4 096 | 0 | Hanya dengan root CA privat | kode sumber |
| Login certificate | 4 096 | 0 | Hanya dengan CA untuk server RADIUS | kode sumber |

<!-- /memory -->

## Pemakai sementara dan batasnya

<p align="center"><img src="../assets/memory-overlap.svg" alt="Batang upload, halaman, buffer terima, dan login Wi-Fi di atas heap saat diam, dibandingkan dengan heap bebas." width="920"></p>

Pertukaran data dengan website, login Wi-Fi enterprise, pairing, dan berkas provisioning masing-masing butuh sebagian besar heap untuk waktu singkat. Semuanya memakai satu giliran (`heap_admission.h`), jadi tidak pernah ada dua yang berjalan bersamaan. Pertukaran data juga memeriksa batas di `website_heap.h`:

1. Heap bebas harus cukup untuk puncak satu pertukaran ditambah cadangan 12 KB untuk Wi-Fi dan task lain.
2. Blok terbesar harus muat untuk permintaan tunggal terbesar. Sync butuh blok lebih besar daripada upload karena jawabannya bisa mengisi satu record 16 KB.
3. Penolakan tidak mengirim apa pun dan tidak dihitung sebagai gangguan jaringan. Percobaan berikutnya setelah sepuluh detik. Catatan tetap di flash.

Halaman status dan log dikirim lewat buffer 1 KB, jadi panjangnya tidak berpengaruh.

Login yang dimulai sendiri oleh server RADIUS tidak bisa meminta izin dulu. Fig. 4 menunjukkan kasus terburuknya: bersama satu pertukaran data, satu halaman, satu berkas terbuka, dan semua buffer terima, kebutuhannya bisa sekitar 7 KB lebih besar daripada yang tersedia. Menurut rancangan, pertukaran atau login itu gagal lalu diulang. Kasus ini belum diuji di board.

### Satu sesi HTTPS

<p align="center"><img src="../assets/memory-tls.svg" alt="Pemakaian heap satu sesi HTTPS menurut tahapnya untuk rantai sertifikat RSA-2048 dan RSA-4096." width="920"></p>

Rantai sertifikat server menentukan puncaknya. Permintaan tunggal terbesar adalah 4 770 byte dengan jawaban pendek dan 16 458 byte jika jawaban mengisi satu record 16 KB.

| Rantai sertifikat | Puncak, jawaban pendek | Sesi terbuka | Puncak, jawaban 16 000 byte |
| --- | ---: | ---: | ---: |
| Privat, EC P-256 | 13 524 | 6 252 | 23 612 |
| Privat, RSA-2048 | 15 236 | 7 956 | 25 328 |
| Privat, root RSA-4096 dan server RSA-2048 | 19 920 | 9 336 | 26 696 |
| Privat, RSA-4096 | 20 688 | 10 132 | 27 504 |
| Publik, RSA | 22 728 | 9 420 | 26 776 |
| Publik, ECDSA | 21 052 | 7 976 | 25 336 |

Angka ini dari komputer dan hanya mencakup library TLS. HTTP client menambah sekitar 2 300 byte.

## Membaca heap di Gateway

Ketik `heap` di konsol serial. Gateway mencetak heap bebas, blok terbesar, nilai terendah sejak boot, dan siapa yang memegang giliran, lalu satu baris untuk setiap jenis permintaan dengan nilai sebelum dan sesudahnya. Baris itu juga tercetak sendiri ketika sebuah nilai jelas memburuk.

SDK menjumlahkan nilai terendah tiap area heap meskipun terjadi pada waktu berbeda. Jadi nilai terendah itu adalah batas bawah heap bebas yang sebenarnya.

### Hasil ukur di board uji

Diukur pada 2026-12-23 di satu Heltec V3.4 dengan image dari `75e559e` (v0.3.1, 802.1X dipakai), selama 26 menit. Semua nilai dalam byte dan berasal dari keluaran serial. Fig. 2 dan garis kiri di Fig. 4 memakai nilai heap bebasnya.

| Nilai | v0.3.1 | v0.3.0, board yang sama, sebelum update |
| --- | ---: | ---: |
| Heap bebas di antara pertukaran data | 80 096 | 62 340 |
| Heap bebas terendah sejak boot | 42 552 | 27 716 |
| Blok bebas terbesar | 31 732 | 31 732, pada uptime 49 detik |
| Nilai terendah saat login Wi-Fi enterprise | 62 788 | tidak dicatat |
| Nilai terendah saat sinkronisasi (12 kali) | 42 552 | tidak dicatat |

Heap bebas, nilai terendahnya, dan blok terbesar sama pada menit ke-5 dan menit ke-25. Sebelum pengujian ini, heap idle dengan 802.1X dihitung sebesar 77 000 byte. Nilai tanpa 802.1X, 87 000 byte, masih hasil hitungan.

| Task | Stack yang tidak pernah terpakai, v0.3.1 |
| --- | ---: |
| Radio | 5 980 |
| Penyimpanan | 2 004 |
| Website | 3 780 |
| Server web | 8 036 |
| Loop utama | 5 036 |

Dalam pengujian ini Gateway melaporkan `sync_error`, jadi tidak ada catatan yang terkirim. Karena itu upload catatan, kasus terburuk di Fig. 4, dan pengujian 24 jam belum diukur.

## Menjaga halaman ini tetap benar

`docs/memory/budget.json` memuat blok, `docs/memory/measured.json` memuat ukuran build terakhir yang diukur, dan `docs/memory/tls-session.json` memuat kurva sesi. `tools/memory_docs.py` menggambar dan mengisi tabel. Skrip berhenti jika stack, antrean, atau batas di kode sumber tidak lagi cocok dengan berkas itu. Setelah data statis berubah, jalankan:

```sh
python tools/memory_docs.py measure firmware/.pio/build/heltec_v3_adaptive/firmware.elf firmware/.pio/build/heltec_v3_adaptive/firmware.map
python tools/memory_docs.py
```
