#pragma once

#include <stdint.h>

// Hori Track (TRK-7), a Famicom trackball with an NES pad built in. It uses
// the same expansion-port pins as the Famicom Network Controller (latch HDMI 2,
// clock HDMI 1, data HDMI 3), so famicom_network_reader.h reads its levels:
// bits 0-7 a standard pad, 8-11 and 12-15 two signed 4-bit ball counts (most
// significant bit first, high = 1), 16 the L/R switch (high = R), 17 the speed
// switch, 18-19 the ID (high, low), 20-23 unknown.
// Sources: NESdev "Hori Track" and nocash's Everynes, "Hori Track".
// https://www.nesdev.org/wiki/Hori_Track
//
// The speed switch already changes the counts, so it is not used here. A Four
// Score answers with the same ID in bits 16-23, but its bits 8-15 are a second
// pad, high when released; a resting ball reads all low there.
namespace hori_track {

constexpr uint32_t kIdMask = 0x000C0000UL;
constexpr uint32_t kIdLevels = 0x00040000UL;
constexpr uint32_t kBallMask = 0x0000FF00UL;
constexpr uint32_t kRightHandBit = 1UL << 16;

inline constexpr bool signature(uint32_t levels) {
  return (levels & kIdMask) == kIdLevels;
}

inline constexpr bool atRest(uint32_t levels) {
  return signature(levels) && (levels & kBallMask) == 0;
}

struct Report {
  uint8_t pad;  // A, B, Select, Start, Up, Down, Left, Right from bit 0
  int8_t dx;    // right is positive
  int8_t dy;    // down is positive
};

inline constexpr int8_t ballCount(uint32_t levels, uint8_t firstBit) {
  const uint8_t value = static_cast<uint8_t>(
      (((levels >> firstBit) & 1U) << 3) | (((levels >> (firstBit + 1)) & 1U) << 2) |
      (((levels >> (firstBit + 2)) & 1U) << 1) | ((levels >> (firstBit + 3)) & 1U));
  return static_cast<int8_t>(value >= 8 ? value - 16 : value);
}

// With the switch on L the first count is down and the second right. On R the
// trackball is held a quarter turn clockwise: the first count is left, the
// second down, and the D-pad's Up points right.
inline constexpr Report decode(uint32_t levels) {
  const uint8_t pad = static_cast<uint8_t>(~levels & 0xFFU);
  const int8_t first = ballCount(levels, 8);
  const int8_t second = ballCount(levels, 12);
  if ((levels & kRightHandBit) == 0) return {pad, second, first};
  return {static_cast<uint8_t>((pad & 0x0FU) |
                               ((pad & 0x10U) ? 0x80U : 0U) |   // Up -> Right
                               ((pad & 0x80U) ? 0x20U : 0U) |   // Right -> Down
                               ((pad & 0x20U) ? 0x40U : 0U) |   // Down -> Left
                               ((pad & 0x40U) ? 0x10U : 0U)),   // Left -> Up
          static_cast<int8_t>(-first), second};
}

}  // namespace hori_track
