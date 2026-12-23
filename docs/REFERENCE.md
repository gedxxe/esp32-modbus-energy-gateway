# LoRa Gateway technical reference

## Architecture

<a id="fig-gateway-architecture"></a>

![Fig. 4. Tasks, queues and hardware of the Gateway](assets/gateway-architecture.svg)

## Adaptive-LoRa

## Record delivery

## Wire v1

<a id="fig-poll-sequence"></a>

![Fig. 5. One POLL and its answer](assets/poll-sequence.svg)

<a id="fig-channel-access"></a>

![Fig. 6. Access to the shared channel](assets/channel-access.svg)

## Memory

<a id="memory"></a>

<a id="fig-memory-map"></a>

![Fig. 7. Address map of the internal RAM, to scale](assets/memory-map.svg)

<!-- memory:areas -->

| Area | Bytes | Notes |
| --- | ---: | --- |
| Program code in RAM | 73 984 | code that must run while flash is busy |
| Static data | 106 274 | `.data` and `.bss` |
| Heap area 1, main RAM | 235 240 | largest area |
| Heap area 2, reused boot ROM area | 26 864 |  |
| Heap area 3, separate SRAM | 32 768 |  |
| Heap area 4, RTC fast RAM | 756 | no DMA |
| RTC slow RAM, in use | 7 272 | tables of cards and nodes, kept out of the main RAM |
| Caches | 49 152 | 16 KiB instructions, 32 KiB data |

<!-- /memory -->

<a id="fig-memory-blocks"></a>

![Fig. 8. Use of the internal RAM, grouped by core](assets/memory-blocks.svg)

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

<a id="fig-memory-cores"></a>

![Fig. 9. Tasks of the two cores, their stacks and the memory they share](assets/memory-cores.svg)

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

<!-- memory:optional -->

| Block | Bytes | Core | Used for | Source of the number |
| --- | ---: | --- | --- | --- |
| Cards offered by the website | 14 528 | 0 | Until they are bound. Dropped when memory is short | source code |
| Enterprise Wi-Fi login state | 10 000 | 0 | While an 802.1X profile is in use, includes the task wpa2T | bench board |
| Website certificate | 4 096 | 0 | Only with a private root CA | source code |
| Login certificate | 4 096 | 0 | Only with a CA for the RADIUS server | source code |

<!-- /memory -->

<a id="fig-memory-overlap"></a>

![Fig. 10. Temporary heap users compared with the free heap](assets/memory-overlap.svg)

<a id="fig-memory-tls"></a>

![Fig. 11. Heap use of one HTTPS session](assets/memory-tls.svg)

## Radio rules in Indonesia

## Dependencies

## Evidence

## Sources
