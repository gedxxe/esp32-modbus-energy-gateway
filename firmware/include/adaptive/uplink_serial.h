// SPDX-License-Identifier: GPL-3.0-only
#pragma once

namespace gw::adaptive::website {
bool uplinkSerialCommand(const char *line, char terminator);
bool uplinkSerialByte(char byte);
void expireUplinkSerial();
}  // namespace gw::adaptive::website
