// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <cstddef>
#include <cstdint>

namespace adaptive_lora {
constexpr char kFirmwareVersion[] = "0.3.0-alpha.1";
constexpr char kBuildId[] = "adaptive-lora";
// Role record schema. Schema 1 and 2 records are still read, without a
// regional RF profile, so they keep the radio off (docs/en/CONFIGURATION.md).
constexpr uint16_t kConfigSchema = 3;
constexpr uint32_t kSerialBaud = 115200;
// The Client queues one synthetic sample per interval (config key hello-interval-ms).
constexpr uint32_t kDefaultHelloIntervalMs = 3000;
constexpr uint32_t kMinHelloIntervalMs = 1000;
constexpr uint32_t kMaxHelloIntervalMs = 3600000;
constexpr uint16_t kMaxNetworkId = 65535;
constexpr uint16_t kMaxNodeId = 65534;  // 65535 is the group address.
constexpr uint32_t kTxTimeoutUs = 2000000;
constexpr uint32_t kRadioRecoveryUs = 1000000;
constexpr uint32_t kSessionRecoveryUs = 1000000;
constexpr uint32_t kRebootSettleUs = 100000;  // Serial drain after radio standby, before restart.
constexpr unsigned kConsoleBytesPerLoop = 64;  // Serial input bytes parsed per loop pass.
constexpr size_t kMaxFrameSize = 96;           // Inner frame before the security envelope.
// Largest radio packet: the wire-v7 envelope. secure_wire.h checks the value.
constexpr size_t kRadioPacketLimit = 237;
constexpr size_t kHeaderSize = 28;
constexpr size_t kMaxPayloadSize = kMaxFrameSize - kHeaderSize;

// Application traffic. A synthetic bench sample has a fixed size. The
// payload ceiling, the DATA bytes reserved for each registry position, is
// provisioned; this default applies to a schema 1 record. The protocol
// header checks both against the DATA frame limit.
constexpr uint8_t kSyntheticSampleBytes = 32;
constexpr uint8_t kDefaultPayloadCeiling = 32;

// Reliability resource limits (docs/en/OPERATIONS.md#operational-limits).
// PayloadQueue holds at most this many Client samples in RAM. The Gateway's
// RecordFilter judges duplicates within a window of 32 sequence numbers,
// so a queue must stay shallower than that window.
constexpr uint8_t kPayloadQueueDepth = 8;
constexpr uint8_t kPayloadAttemptLimit = 32;  // Most frames one queued sample may use.
constexpr uint8_t kRecordWindow = 32;
static_assert(kPayloadQueueDepth < kRecordWindow, "Retransmitted records must stay inside the duplicate window");

// NVS partition for the role record and credentials. The Arduino core
// formats only the default "nvs" partition at startup (ERR-023).
constexpr char kNvsPartition[] = "alora_nvs";

// Build options. docs/en/BUILD_OPTIONS.md describes each one. The
// application-only option selects the default Client workload.
#if defined(ADAPTIVE_LORA_SECURE_APP_ONLY)
constexpr bool kSecureAutoSample = false;
#else
constexpr bool kSecureAutoSample = true;
#endif
#if !defined(ADAPTIVE_LORA_LOOP_WATCHDOG)
#define ADAPTIVE_LORA_LOOP_WATCHDOG 1
#endif
static_assert(ADAPTIVE_LORA_LOOP_WATCHDOG == 0 || ADAPTIVE_LORA_LOOP_WATCHDOG == 1,
              "ADAPTIVE_LORA_LOOP_WATCHDOG must be 0 or 1");
constexpr bool kLoopWatchdog = ADAPTIVE_LORA_LOOP_WATCHDOG == 1;

// All deadlines used here are less than half the uint32_t microsecond range.
inline bool deadlineReached(uint32_t now, uint32_t deadline) {
    return static_cast<int32_t>(now - deadline) >= 0;
}
}  // namespace adaptive_lora
