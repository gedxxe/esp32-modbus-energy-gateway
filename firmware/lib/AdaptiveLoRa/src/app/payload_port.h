// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <cstring>
#include "common/protocol/multiclient_protocol.h"
#include "common/protocol/payload_types.h"

namespace adaptive_lora {
// The link's single-sample transmit buffer and the Gateway's receive
// callback. Delivery semantics: docs/en/SCHEDULED_LINK.md#delivery-semantics.
class PayloadPort {
public:
    // Call on the runtime's cooperative loop. An application sampling task
    // must hand off immutable bytes through its own synchronized buffer.
    // PayloadQueue belongs to the firmware loop and does not synchronize callers.
    //
    // Receiver: called synchronously once per accepted wire identity. The
    // bytes are valid only during the call; copy them before returning if
    // the application needs them later. Return false to refuse. true means
    // the application accepted the payload. It does not report durability.
    using Receiver = bool (*)(void*, const PayloadDelivery&);
    // Sink: the same call with an explicit stage. Return PERSISTED only after
    // the payload is in durable storage. The call runs inside the DATA slot
    // timing. A deferred durable store must refuse until it commits the
    // record. A volatile buffer can report ACCEPTED if that meets the contract.
    using Sink = SinkResult (*)(void*, const PayloadDelivery&);
    explicit PayloadPort(Receiver receiver = nullptr, void* context = nullptr)
        : receiver_(receiver), context_(context) {}
    PayloadPort(Sink sink, void* context) : sink_(sink), context_(context) {}

    // Copies the bytes. The caller may reuse its buffer when this returns.
    SubmitResult submit(const uint8_t* bytes, size_t length) {
        if (length > sizeof(bytes_)) return SubmitResult::TOO_LARGE;
        if (!bytes && length) return SubmitResult::INVALID_BYTES;
        if (pending_) return SubmitResult::BUSY;
        size_ = static_cast<uint8_t>(length);
        if (size_) std::memcpy(bytes_, bytes, size_);
        pending_ = true;
        result_ = PayloadResult::NONE;
        ++finishedSerial_;  // A new sample cannot inherit an old outcome.
        return SubmitResult::QUEUED;
    }

    bool pending() const { return pending_; }
    // Replaces a pending sample that the link has not yet committed to a
    // Request, so a newer value goes out instead (ERR-109). The submission
    // and its serial stay the same. False from the Request that announced the
    // sample's size until that turn ends.
    bool replace(const uint8_t* bytes, size_t length) {
        if (!pending_ || committed_ || length > sizeof(bytes_) || (!bytes && length)) return false;
        size_ = static_cast<uint8_t>(length);
        if (size_) std::memcpy(bytes_, bytes, size_);
        return true;
    }
    bool committed() const { return committed_; }
    PayloadResult result() const { return result_; }
    // Changes each time a sample is submitted and each time it finishes, so a
    // queue can see an outcome even if it did not poll between two samples.
    uint32_t finishedSerial() const { return finishedSerial_; }

private:
    friend class MulticlientLink;
    friend struct PayloadPortTestAccess;  // Host tests only; never defined in firmware.
    void finish(PayloadResult result) {
        result_ = result;
        pending_ = false;
        committed_ = false;
        ++finishedSerial_;
    }
    SinkResult deliver(const PayloadDelivery& packet) {
        if (sink_) return sink_(context_, packet);
        return receiver_ && receiver_(context_, packet) ? SinkResult::ACCEPTED : SinkResult::REFUSED;
    }

    Receiver receiver_ = nullptr;
    Sink sink_ = nullptr;
    void* context_;
    uint8_t bytes_[multiclient::kMaxData]{};
    uint8_t size_ = 0;
    bool pending_ = false;
    bool committed_ = false;  // A Request announced this sample's size; no replacement until the turn ends.
    PayloadResult result_ = PayloadResult::NONE;
    uint32_t finishedSerial_ = 0;
};
}
