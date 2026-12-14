// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <cstdint>

namespace adaptive_lora {
// Results and the delivery record of the application payload API. They live
// in the protocol layer, so diagnostics can report them without depending on
// the application layer that owns PayloadPort.
//
// QUEUE_FULL and STORE_FAILED come only from PayloadQueue: the bounded queue
// refused the sample, or the persistence store did not confirm it. New values
// are appended so existing numeric values stay stable.
enum class SubmitResult { QUEUED, BUSY, TOO_LARGE, INVALID_BYTES, INACTIVE, QUEUE_FULL, STORE_FAILED };

// Client outcome of one submitted sample (docs/en/SCHEDULED_LINK.md#integration).
// ACCEPTED means the Gateway's signed ACK bitmap marked the DATA: the
// Gateway application accepted it. It never means durable storage unless
// the Gateway application refuses everything it has not persisted.
enum class PayloadResult { NONE, ACCEPTED, MISSING, UNKNOWN, NOT_ADMITTED };

// What the Gateway application did with one delivered payload. The link
// sets the ACK bit for ACCEPTED, PERSISTED and DUPLICATE and clears it for
// REFUSED. PERSISTED is the only stage that reports durable storage, and
// only the application can return it. DUPLICATE means an earlier copy of
// the same application record was accepted; the bytes are not handed on.
enum class SinkResult : uint8_t { REFUSED, ACCEPTED, PERSISTED, DUPLICATE };

// The delivery stages that the firmware reports separately. Each stage
// implies the ones before it. RADIO is a received packet of the expected
// shape, AUTHENTICATED a packet that passed the v7 envelope checks,
// APPLICATION a payload the Gateway application accepted (the ACK), and
// DURABLE a payload the application reported as persisted.
enum class DeliveryStage : uint8_t { RADIO, AUTHENTICATED, APPLICATION, DURABLE };

constexpr bool sinkAcknowledges(SinkResult result) {
    return result == SinkResult::ACCEPTED || result == SinkResult::PERSISTED || result == SinkResult::DUPLICATE;
}
inline const char* sinkResultName(SinkResult result) {
    switch (result) {
        case SinkResult::REFUSED: return "application_refused";
        case SinkResult::ACCEPTED: return "accepted";
        case SinkResult::PERSISTED: return "persisted";
        case SinkResult::DUPLICATE: return "record_duplicate";
    }
    return "unknown";
}

struct PayloadDelivery {
    uint16_t source = 0;
    uint32_t clientBoot = 0;
    uint32_t gatewayBoot = 0;
    uint32_t frame = 0;
    uint16_t sequence = 0;
    const uint8_t* bytes = nullptr;  // Valid only during the receive call.
    uint8_t size = 0;
    // Set by RecordSink when the payload carried a record header: the
    // Client's record stream and wrapping sequence. Use an application
    // measurement ID for durable deduplication across restarts and wraps.
    bool record = false;
    uint32_t recordStream = 0;
    uint16_t recordSequence = 0;
};
}  // namespace adaptive_lora
