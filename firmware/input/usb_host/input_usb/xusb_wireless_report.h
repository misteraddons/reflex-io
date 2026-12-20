#pragma once

#include <stdint.h>

enum class XusbWirelessReport : uint8_t { Ignore, Input, Disconnect };

inline XusbWirelessReport classifyXusbWirelessReport(const uint8_t* report, uint16_t len) {
  if (!report || len < 2) return XusbWirelessReport::Ignore;

  // 08 01 is ambiguous. Give a complete gamepad state precedence and never
  // turn a truncated one into a disconnect. Match the wired decoder after
  // the four-byte envelope. Only the first 14 state bytes are consumed,
  // independent of the advertised size or an omitted reserved tail.
  if (report[1] == 0x01) {
    if (len < 18 || report[4] != 0x00 || report[5] < 14) {
      return XusbWirelessReport::Ignore;
    }
    return XusbWirelessReport::Input;
  }

  // A status change with only the headset (0x40) present also releases
  // the pad. Presence alone never consumes a slot.
  if ((report[0] & 0x08u) && (report[1] == 0x00 || report[1] == 0x40)) {
    return XusbWirelessReport::Disconnect;
  }
  return XusbWirelessReport::Ignore;
}
