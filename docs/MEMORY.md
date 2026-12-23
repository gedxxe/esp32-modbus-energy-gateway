# Memory allocation of the Gateway firmware

**English** · [Bahasa Indonesia](id/MEMORY.md)

The Heltec V3.4 has no external RAM. Everything the Gateway does at the same time has to fit into the 512 KiB of RAM inside the ESP32-S3: program code, caches, the LoRa radio, stored records, web pages, Wi-Fi and encrypted uploads. This page shows which part uses how much, on which core, and what keeps them from running out of memory together. [Firmware design](ARCHITECTURE.md) · [Commissioning](COMMISSIONING.md)

Sizes in the figures use scientific notation, 1.23 × 10<sup>4</sup> B = 12 300 bytes. The tables give exact bytes. The last column says where a number comes from:

| Source of the number | Meaning |
| --- | --- |
| linked firmware | Size of the object in the linked firmware |
| source code | Constant in the source or in the pinned SDK |
| field, bench board | Measured on a board |
| computer | Measured on a computer with the SDK sources and its heap allocator |
| calculated, estimate | Not measured. A board check is still needed |

## Address map

<p align="center"><img src="assets/memory-map.svg" alt="Address map of the internal RAM with program code, static data, four heap areas and caches, drawn to scale." width="920"></p>

<!-- memory:areas -->

| Area | Bytes | Notes |
| --- | ---: | --- |
| Program code in RAM | 73 984 | code that must run while flash is busy |
| Static data | 106 042 | `.data` and `.bss` |
| Heap area 1, main RAM | 235 472 | largest area |
| Heap area 2, reused boot ROM area | 26 864 |  |
| Heap area 3, separate SRAM | 32 768 |  |
| Heap area 4, RTC fast RAM | 756 | no DMA |
| RTC slow RAM, in use | 7 272 | tables of cards and nodes, kept out of the main RAM |
| Caches | 49 152 | 16 KiB instructions, 32 KiB data |

<!-- /memory -->

The heap has four separate areas. One allocation has to fit into one of them, so the sum of free bytes does not say whether a large block is available. That is why the firmware checks both the free heap and the largest free block.

## What each block is used for

<p align="center"><img src="assets/memory-blocks.svg" alt="Blocks of the internal RAM with areas proportional to their size, grouped by core 0, core 1, both cores, SDK, code, unattributed heap and free heap." width="920"></p>

The white hatched block is heap that is in use but not assigned to an owner. The Wi-Fi driver is a closed library and does not report its allocations. The firmware does not hide this rest. The free heap in this figure was [measured on a bench board](#measured-on-a-bench-board) with 802.1X in use.

### Static data

These objects exist from start to restart. Static data that is not listed belongs to objects below 1 KB, the C library and the SDK.

<!-- memory:static -->

| Block | Bytes | Core | Used for | Source of the number |
| --- | ---: | --- | --- | --- |
| Record index | 33 856 | 0 and 1 | Finds every stored record without reading flash. Core 0 changes it, the radio looks up | linked firmware |
| Log of the last events | 3 584 | 0 and 1 | Text shown on the dashboard | linked firmware |
| Upload state per node | 2 064 | 0 | Next record, holds and refusals of each node | linked firmware |
| Binding check copy | 1 556 | 0 | Read back from flash before a new binding is used | linked firmware |
| Gateway status, writer and shared copy | 1 136 | 0 and 1 | Written by the radio, copied by the other tasks under a lock | linked firmware |
| Gateway status, reader copies | 1 136 | 0 | Dashboard and screen | linked firmware |
| Record page | 1 108 | 0 | 16 records for the dashboard, written by the storage task | linked firmware |
| Console input and status | 1 088 | 1 | Serial console | linked firmware |
| Page buffer | 1 024 | 0 | Every page and the log leave through it | linked firmware |

<!-- /memory -->

## Core 0 and core 1

<p align="center"><img src="assets/memory-cores.svg" alt="Tasks of core 0 and core 1 with priority and stack size, and the queues and shared blocks between them." width="920"></p>

Core 1 runs the LoRa radio and the serial console. Core 0 owns the network, the website exchange, storage, the dashboard and the screen. A slow upload or flash write therefore cannot delay a radio slot. The radio looks up stored records in the index without waiting. If the index is busy, it asks the Client to send again.

### Task stacks

<!-- memory:tasks -->

| Block | Bytes | Core | Used for | Source of the number |
| --- | ---: | --- | --- | --- |
| alora-radio | 12 288 | 1 | LoRa schedule, encryption, radio | source code |
| gw-website | 9 216 | 0 | Sync and uploads over HTTPS, Wi-Fi login | source code |
| httpd | 9 216 | 0 | Dashboard | source code |
| esp_timer | 8 704 | 0 | Timer callbacks | source code |
| loopTask | 8 192 | 1 | Serial console | source code |
| alora-storage | 8 192 | 0 | Writes and reads records in flash | source code |
| wifi | 6 656 | 0 | Wi-Fi driver | source code |
| sys_evt | 4 608 | 0 | Wi-Fi and IP events | source code |
| tcpip | 4 608 | 0 | TCP/IP stack | source code |
| oled | 4 096 | 0 | Screen | source code |
| arduino_events | 4 096 | 1 | Event handlers of the framework | source code |
| Tmr Svc | 3 120 | 0 and 1 | Software timers of FreeRTOS | source code |
| ipc0 | 2 048 | 0 | Calls from core 1 to core 0 | source code |
| ipc1 | 2 048 | 1 | Calls from core 0 to core 1 | source code |
| idle0 | 1 024 | 0 | Idle task and watchdog | source code |
| idle1 | 1 024 | 1 | Idle task | source code |

<!-- /memory -->

The stack audit (`tools/check_stack.py`) runs on every firmware build and fails when a task has too little reserve.

### Queues and fixed heap blocks

<!-- memory:queues -->

| Block | Bytes | Core | Used for | Source of the number |
| --- | ---: | --- | --- | --- |
| Storage jobs | 624 | 0 and 1 | Six jobs, core 1 to core 0 | linked firmware |
| Finished jobs | 128 | 0 and 1 | Eight results, core 0 to core 1 | linked firmware |

<!-- /memory -->

<!-- memory:heap -->

| Block | Bytes | Core | Used for | Source of the number |
| --- | ---: | --- | --- | --- |
| LoRa runtime | 32 408 | 1 | Radio driver, session keys and schedule | linked firmware |
| Wi-Fi buffers, fixed | 25 600 | SDK | 8 receive and 8 transmit buffers of the driver | source code |
| Client table and its copy | 3 840 | 0 and 1 | 240 bytes per Client, twice. The size here is for eight Clients | linked firmware |
| Screen buffer | 1 024 | 0 | 128 x 64 pixels | source code |

<!-- /memory -->

### Only when a function is used

<!-- memory:optional -->

| Block | Bytes | Core | Used for | Source of the number |
| --- | ---: | --- | --- | --- |
| Cards offered by the website | 14 528 | 0 | Until they are bound. Dropped when memory is short | source code |
| Enterprise Wi-Fi login state | 10 000 | 0 | While an 802.1X profile is in use, includes the task wpa2T | bench board |
| Website certificate | 4 096 | 0 | Only with a private root CA | source code |
| Login certificate | 4 096 | 0 | Only with a CA for the RADIUS server | source code |

<!-- /memory -->

## Temporary users and the limits

<p align="center"><img src="assets/memory-overlap.svg" alt="Bars of uploads, pages, receive buffers and a Wi-Fi login on top of the idle heap, compared with the free heap." width="920"></p>

A website exchange, an enterprise Wi-Fi login, pairing and a provisioning file each need a large part of the heap for a short time. They share one turn (`heap_admission.h`), so two of them never run together. An exchange also checks the limits in `website_heap.h`:

1. The free heap has to cover the peak of an exchange and a reserve of 12 KB for Wi-Fi and the other tasks.
2. The largest block has to hold the largest single request. A sync needs a larger block than an upload, because its answer can fill a 16 KB record.
3. A refusal sends nothing and does not count as a network failure. The next attempt follows after ten seconds. Records stay in flash.

The status page and the log are sent through a buffer of 1 KB, so their size does not matter.

A login that the RADIUS server starts by itself cannot ask first. Fig. 4 shows the worst case: together with an exchange, a page, an open file and all receive buffers it can need about 7 KB more than there is. By design the exchange or the login then fails and is repeated. This case has not been tested on a board.

### One HTTPS session

<p align="center"><img src="assets/memory-tls.svg" alt="Heap use of one HTTPS session over its phases for an RSA-2048 and an RSA-4096 certificate chain." width="920"></p>

The certificate chain of the server decides the peak. The largest single request is 4 770 bytes with a short answer and 16 458 bytes when the answer fills a 16 KB record.

| Certificate chain | Peak, short answer | Open session | Peak, 16 000-byte answer |
| --- | ---: | ---: | ---: |
| Private, EC P-256 | 13 524 | 6 252 | 23 612 |
| Private, RSA-2048 | 15 236 | 7 956 | 25 328 |
| Private, RSA-4096 root and RSA-2048 server | 19 920 | 9 336 | 26 696 |
| Private, RSA-4096 | 20 688 | 10 132 | 27 504 |
| Public, RSA | 22 728 | 9 420 | 26 776 |
| Public, ECDSA | 21 052 | 7 976 | 25 336 |

These values are from the computer and cover the TLS library only. The HTTP client adds about 2 300 bytes.

## Reading the heap on a Gateway

Type `heap` on the serial console. It prints the free heap, the largest block, the lowest value since start and who holds the turn, followed by one line for each kind of request with the values before and after it. The Gateway also prints such a line by itself when a value becomes clearly worse.

The SDK adds the lowest values of the separate heap areas, even when they occurred at different times. A lowest value is therefore a lower bound of the free heap.

### Measured on a bench board

Measured on 2026-12-23 on one Heltec V3.4 with the image built from `75e559e` (v0.3.1, 802.1X in use), over 26 minutes. All values are bytes from the serial output. Fig. 2 and the left line of Fig. 4 use the free heap.

| Value | v0.3.1 | v0.3.0, same board, before the update |
| --- | ---: | ---: |
| Free heap between exchanges | 80 096 | 62 340 |
| Lowest free heap since start | 42 552 | 27 716 |
| Largest free block | 31 732 | 31 732, at 49 s uptime |
| Lowest value in an enterprise Wi-Fi login | 62 788 | not recorded |
| Lowest value in a sync (12 syncs) | 42 552 | not recorded |

The free heap, its lowest value and the largest block were the same at minute 5 and minute 25. Before this run the idle heap with 802.1X was calculated as 77 000 bytes. The value without 802.1X, 87 000 bytes, is still calculated.

| Task | Stack never used, v0.3.1 |
| --- | ---: |
| Radio | 5 980 |
| Storage | 2 004 |
| Website | 3 780 |
| Web server | 8 036 |
| Main loop | 5 036 |

The Gateway reported `sync_error` in this run, so it sent no records. An upload of records, the worst case of Fig. 4 and a run of 24 hours are therefore still not measured.

## Keeping this page correct

`docs/memory/budget.json` holds the blocks, `docs/memory/measured.json` the sizes of the last measured build and `docs/memory/tls-session.json` the session curve. `tools/memory_docs.py` draws the figures and fills the tables. It stops when a stack, queue or limit in the source no longer matches the file. After a change of static data, run:

```sh
python tools/memory_docs.py measure firmware/.pio/build/heltec_v3_adaptive/firmware.elf firmware/.pio/build/heltec_v3_adaptive/firmware.map
python tools/memory_docs.py
```
