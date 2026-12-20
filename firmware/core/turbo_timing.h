#pragma once

#include <stdint.h>

// Full on/off pulse transitions per second (max 30 Hz = 60 toggles/s).
// Legacy rate 5 (Ultra) folds to 30 Hz since 60 Hz aliases to a continuous hold
// on 60 Hz frame-sampled consoles and FPGA cores.
inline constexpr uint16_t turboToggleRateHz(uint8_t baseRate) {
  switch (baseRate) {
    case 1: return 25;  // 12.5 Hz full pulse
    case 2: return 30;  // 15 Hz full pulse
    case 3: return 40;  // 20 Hz full pulse
    case 4: return 60;  // 30 Hz full pulse
    case 5: return 60;  // Legacy Ultra capped to 30 Hz full pulse
    default: return 0;
  }
}

inline uint32_t turboToggleCountForElapsedUs(uint32_t elapsedUs,
                                               uint16_t togglesPerSecond) {
  return static_cast<uint32_t>(
      (static_cast<uint64_t>(elapsedUs) * togglesPerSecond) / 1000000ULL);
}

// Two seconds (2,000,000 us) holds an integer count of full ON+OFF cycles for
// every supported rate (25, 30, 40, 60). Advancing startUs in 2 s steps before
// converting keeps long/latched holds exact across 32-bit micros() rollovers.
inline void turboAdvanceEpochUs(uint32_t& startUs, uint32_t nowUs) {
  constexpr uint32_t kTurboEpochUs = 2000000u;
  while (static_cast<uint32_t>(nowUs - startUs) >= kTurboEpochUs) {
    startUs += kTurboEpochUs;
  }
}
