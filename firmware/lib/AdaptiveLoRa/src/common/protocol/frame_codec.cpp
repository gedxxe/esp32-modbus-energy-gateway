// SPDX-License-Identifier: GPL-3.0-only
#include "frame_codec.h"

namespace adaptive_lora {
const char* codecResultName(CodecResult r) {
    switch (r) {
        case CodecResult::OK: return "ok";
        case CodecResult::BUFFER: return "buffer";
        case CodecResult::MAGIC: return "magic";
        case CodecResult::VERSION: return "version";
        case CodecResult::HEADER: return "header";
        case CodecResult::RESERVED: return "reserved";
        case CodecResult::TYPE: return "type";
        case CodecResult::LENGTH: return "length";
        case CodecResult::NETWORK: return "network";
        case CodecResult::DESTINATION: return "destination";
        case CodecResult::SOURCE: return "source";
        case CodecResult::SESSION: return "session";
        case CodecResult::PAYLOAD: return "payload";
    }
    return "unknown";
}
}  // namespace adaptive_lora
