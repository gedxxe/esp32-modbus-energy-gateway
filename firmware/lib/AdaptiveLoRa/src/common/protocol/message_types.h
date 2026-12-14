// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <cstdint>
namespace adaptive_lora {
// Byte 3 of the header. NONE never appears on the wire.
enum class MessageType : uint8_t {
    NONE = 0x00, BEACON = 0x10, DATA = 0x11, ACK_BITMAP = 0x12, PAYLOAD_REQUEST = 0x13, SLOT_GRANT = 0x14
};
}
