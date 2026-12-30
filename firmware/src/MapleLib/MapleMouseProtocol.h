#pragma once
#include <stdint.h>

inline bool decodeMapleMouseCondition(const uint32_t* words, uint8_t len,
                                      uint8_t sender, DreamcastMouseCondition& out) {
  if (len != 7 || (words[0] >> 24) != MAPLE_CMD_DATA_TRANSFER ||
      (words[0] & 0xff) != 6 || ((words[0] >> 16) & 0xff) != 0 ||
      ((words[0] >> 8) & 0xff) != sender) return false;
  // Function identifiers have project and KOS semantic representations.
  // Their normalization does not change the physical payload byte order.
  if (words[1] != MAPLE_FUNC_MOUSE &&
      __builtin_bswap32(words[1]) != MAPLE_FUNC_MOUSE) return false;
  const uint32_t b = words[2];
  const uint32_t xy = words[3];
  const uint32_t z = words[4];
  const uint16_t x = uint16_t(xy);
  const uint16_t y = uint16_t(xy >> 16);
  const uint16_t wheel = uint16_t(z);
  if (x > 1023 || y > 1023 || wheel > 1023) return false;
  out.buttons = uint16_t(b);
  out.x = int16_t(x) - 512;
  out.y = int16_t(y) - 512;
  out.wheel = int16_t(wheel) - 512;
  return true;
}
