#pragma once

#include "jvs_analog_layout.h"

namespace jvs_driving {

struct Values {
  int16_t steering = 0;
  uint8_t brake = 0;
  uint8_t gas = 0;
  bool learned = false;
};

// The saved routes select this view, including manually edited channel orders.
inline bool read(const JvsAnalogConfig& config, const char* boardId,
                 uint8_t channels, uint8_t bits, const uint16_t* samples,
                 Values& values) {
  if (jvsAnalogLayout(config) != JvsAnalogLayout::WheelPedals ||
      !jvsAnalogConfigMatchesBoard(config, boardId, channels, bits)) {
    return false;
  }
  uint8_t found = 0;
  values = {};
  values.learned = true;
  for (uint8_t channel = 0;
       channel < channels && channel < JVS_ANALOG_CONFIG_CHANNELS; ++channel) {
    const auto target = static_cast<JvsAnalogTarget>(config.target[channel]);
    if (target == JVS_ANALOG_TARGET_OFF) continue;
    if (target != JVS_ANALOG_TARGET_LX && target != JVS_ANALOG_TARGET_LT &&
        target != JVS_ANALOG_TARGET_RT) return false;
    const uint8_t targetBit = static_cast<uint8_t>(1u << target);
    if (found & targetBit) return false;
    found |= targetBit;
    const bool inverted = (config.invert_mask & (1u << channel)) != 0;
    const bool calibrated = jvsAnalogChannelCalibrationUsable(
        config, channel, jvsAnalogMinimumTravel(bits));
    values.learned = values.learned && calibrated;
    const uint16_t minimum = calibrated ? config.minimum[channel] : 0;
    const uint16_t center = calibrated ? config.center[channel] : 0;
    const uint16_t maximum = calibrated ? config.maximum[channel] : 0;
    if (target == JVS_ANALOG_TARGET_LX) {
      values.steering = jvsAnalogMapBipolar(
          samples[channel], minimum, center, maximum, inverted);
    } else {
      const uint8_t pedal = jvsAnalogMapTrigger(
          samples[channel], minimum, center, maximum, inverted);
      if (target == JVS_ANALOG_TARGET_LT) values.brake = pedal;
      else values.gas = pedal;
    }
  }
  return found == ((1u << JVS_ANALOG_TARGET_LX) |
                   (1u << JVS_ANALOG_TARGET_LT) |
                   (1u << JVS_ANALOG_TARGET_RT));
}

}  // namespace jvs_driving
