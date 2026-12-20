#pragma once

#include "jvs_analog_config.h"

enum class JvsAnalogLayout : uint8_t { Off, WheelPedals, Joystick, Custom };

// These are shapes of the saved USB axis routes, not cabinet identities.
// Explicit Legacy records use the old raw mapper, which ignores target[].
inline JvsAnalogLayout jvsAnalogLayout(const JvsAnalogConfig& config) {
  if (config.format_version != JVS_ANALOG_CONFIG_FORMAT_VERSION ||
      config.profile == JVS_ANALOG_PROFILE_DIGITAL) return JvsAnalogLayout::Off;
  if (config.profile == JVS_ANALOG_PROFILE_LEGACY) return JvsAnalogLayout::Custom;
  uint8_t targets = 0;
  for (auto target : config.target) {
    if (target == JVS_ANALOG_TARGET_OFF) continue;
    if (target >= JVS_ANALOG_TARGET_COUNT || (targets & (1u << target)))
      return JvsAnalogLayout::Custom;
    targets |= 1u << target;
  }
  if (targets == 0) return JvsAnalogLayout::Off;
  if (targets == ((1u << JVS_ANALOG_TARGET_LX) |
                  (1u << JVS_ANALOG_TARGET_LT) | (1u << JVS_ANALOG_TARGET_RT)))
    return JvsAnalogLayout::WheelPedals;
  if (targets == ((1u << JVS_ANALOG_TARGET_LX) | (1u << JVS_ANALOG_TARGET_LY)))
    return JvsAnalogLayout::Joystick;
  return JvsAnalogLayout::Custom;
}

inline const char* jvsAnalogLayoutName(JvsAnalogLayout layout) {
  switch (layout) {
    // No saved routes: Home names the panel from how it moves.
    case JvsAnalogLayout::Off: return "Auto";
    case JvsAnalogLayout::WheelPedals: return "Wheel + Pedals";
    case JvsAnalogLayout::Joystick: return "Joystick X/Y";
    default: return "Custom routes";
  }
}

inline bool jvsAnalogHasPedals(const JvsAnalogConfig& config) {
  if (jvsAnalogLayout(config) == JvsAnalogLayout::Off ||
      config.profile == JVS_ANALOG_PROFILE_LEGACY) return false;
  for (auto target : config.target)
    if (target == JVS_ANALOG_TARGET_LT || target == JVS_ANALOG_TARGET_RT) return true;
  return false;
}

inline bool jvsAnalogHasCenteredAxes(const JvsAnalogConfig& config) {
  if (jvsAnalogLayout(config) == JvsAnalogLayout::Off) return false;
  if (config.profile == JVS_ANALOG_PROFILE_LEGACY) return true;
  for (auto target : config.target)
    if (target >= JVS_ANALOG_TARGET_LX && target <= JVS_ANALOG_TARGET_RY) return true;
  return false;
}
