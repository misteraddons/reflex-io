#pragma once
#include "jvs_analog_config.h"

// Transient learner: three consecutive, nearby observations outside the saved
// endpoint are required. A single outlier cannot widen a range.
struct JvsAnalogRangeLearner {
  JvsAnalogConfig effective{};
  uint16_t candidate[4]{};
  uint8_t count[4]{};
  int8_t direction[4]{};
  void reset(const JvsAnalogConfig& saved) {
    effective = saved;
    for (uint8_t i=0; i<4; ++i) { candidate[i]=0; count[i]=0; direction[i]=0; }
  }
  void observe(uint8_t channel, uint16_t sample, uint16_t minimumTravel) {
    if (channel >= 4 || !jvsAnalogChannelCalibrationUsable(effective, channel, minimumTravel)) return;
    const auto target = static_cast<JvsAnalogTarget>(effective.target[channel]);
    const bool centered = target >= JVS_ANALOG_TARGET_LX && target <= JVS_ANALOG_TARGET_RY;
    const bool pedal = target == JVS_ANALOG_TARGET_LT || target == JVS_ANALOG_TARGET_RT;
    const bool inverted = (effective.invert_mask & (1u << channel)) != 0;
    const int8_t side = sample < effective.minimum[channel] && (centered || (pedal && inverted)) ? -1 :
        sample > effective.maximum[channel] && (centered || (pedal && !inverted)) ? 1 : 0;
    if (!side) { count[channel]=0; direction[channel]=0; return; }
    const uint16_t tolerance = minimumTravel / 4 > 512 ? minimumTravel / 4 : 512;
    const uint16_t delta = sample > candidate[channel] ? sample-candidate[channel] : candidate[channel]-sample;
    if (direction[channel] != side || count[channel] == 0 || delta > tolerance) {
      direction[channel]=side; candidate[channel]=sample; count[channel]=1; return;
    }
    // Commit the least extreme observation, not an isolated peak.
    if ((side > 0 && sample < candidate[channel]) || (side < 0 && sample > candidate[channel]))
      candidate[channel] = sample;
    if (++count[channel] < 3) return;
    if (side > 0) effective.maximum[channel] = candidate[channel];
    else effective.minimum[channel] = candidate[channel];
    count[channel]=0; direction[channel]=0;
  }
};
