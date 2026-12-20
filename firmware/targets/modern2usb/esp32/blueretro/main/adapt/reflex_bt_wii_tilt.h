#pragma once

#include <stdint.h>

namespace wii_tilt_test {

// The raw capture carries Z in the low byte of LX without borrowing a trigger.
inline int16_t rawAxis(uint8_t sample, uint8_t low = 0) {
  return static_cast<int16_t>((static_cast<int32_t>(sample) - 128) * 256 + low);
}

struct Axis {
  uint8_t minimum;
  uint8_t neutralLow;
  uint8_t neutralHigh;
  uint8_t maximum;

  constexpr bool valid() const {
    return minimum < neutralLow && neutralLow <= neutralHigh &&
           neutralHigh < maximum;
  }

  int16_t map(uint8_t sample) const {
    if (sample <= minimum) return INT16_MIN;
    if (sample >= maximum) return INT16_MAX;
    if (sample < neutralLow) {
      return (neutralLow - sample) * int32_t{INT16_MIN} / (neutralLow - minimum);
    }
    if (sample > neutralHigh) {
      return (sample - neutralHigh) * int32_t{INT16_MAX} / (maximum - neutralHigh);
    }
    return 0;
  }
};

// Single-Remote bench profile from the 2026-12-13 poses. Keep the first
// build's roll endpoints. Pitch has a different zero and asymmetric travel.
constexpr Axis roll{96, 126, 132, 160};
constexpr Axis pitch{54, 64, 68, 80};
static_assert(roll.valid() && pitch.valid(), "Invalid Wii bench calibration");

}  // namespace wii_tilt_test
