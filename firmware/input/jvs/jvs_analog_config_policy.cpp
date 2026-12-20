#include "jvs_analog_config.h"

#include <stddef.h>

namespace {

constexpr uint16_t kDefaultMinimum = 0;
constexpr uint16_t kDefaultCenter = 0x8000u;
constexpr uint16_t kDefaultMaximum = 0xffffu;
constexpr uint16_t kFallbackMinimumTravel = 256u;

bool targetIsCentered(JvsAnalogTarget target) {
  return target == JVS_ANALOG_TARGET_LX ||
         target == JVS_ANALOG_TARGET_LY ||
         target == JVS_ANALOG_TARGET_RX ||
         target == JVS_ANALOG_TARGET_RY;
}

bool targetIsTrigger(JvsAnalogTarget target) {
  return target == JVS_ANALOG_TARGET_LT ||
         target == JVS_ANALOG_TARGET_RT;
}

int16_t rawSignedAxis(uint16_t sample, bool inverted) {
  int32_t value = static_cast<int16_t>(sample ^ 0x8000u);
  if (inverted) {
    value = -value;
    if (value > 32767) value = 32767;
  }
  return static_cast<int16_t>(value);
}

}  // namespace

JvsAnalogConfig jvsAnalogDefaultConfig() {
  JvsAnalogConfig config{};
  for (uint8_t channel = 0; channel < JVS_ANALOG_CONFIG_CHANNELS; ++channel) {
    config.minimum[channel] = kDefaultMinimum;
    config.center[channel] = kDefaultCenter;
    config.maximum[channel] = kDefaultMaximum;
  }
  config.profile = JVS_ANALOG_PROFILE_DIGITAL;
  config.format_version = JVS_ANALOG_CONFIG_FORMAT_VERSION;
  return config;
}

void jvsAnalogApplyPreset(JvsAnalogConfig& config, JvsAnalogProfile profile) {
  if (profile >= JVS_ANALOG_PROFILE_COUNT) {
    profile = JVS_ANALOG_PROFILE_DIGITAL;
  }

  config.profile = profile;
  if (profile == JVS_ANALOG_PROFILE_CUSTOM) {
    return;
  }

  // Presets can change a channel from a centered axis to a one-sided pedal
  // (or vice versa). Never reuse learned endpoints across that semantic
  // change; the user must run the guided sweep for the selected layout.
  config.calibrated_mask = 0;
  config.invert_mask = 0;
  if (profile == JVS_ANALOG_PROFILE_DIGITAL) {
    for (auto& target : config.target) target = JVS_ANALOG_TARGET_OFF;
  } else if (profile == JVS_ANALOG_PROFILE_DRIVING) {
    config.target[0] = JVS_ANALOG_TARGET_LX;
    config.target[1] = JVS_ANALOG_TARGET_LT;
    config.target[2] = JVS_ANALOG_TARGET_RT;
    config.target[3] = JVS_ANALOG_TARGET_OFF;
  } else if (profile == JVS_ANALOG_PROFILE_TWO_AXIS) {
    config.target[0] = JVS_ANALOG_TARGET_LX;
    config.target[1] = JVS_ANALOG_TARGET_LY;
    config.target[2] = JVS_ANALOG_TARGET_OFF;
    config.target[3] = JVS_ANALOG_TARGET_OFF;
  } else {
    config.target[0] = JVS_ANALOG_TARGET_LX;
    config.target[1] = JVS_ANALOG_TARGET_LY;
    config.target[2] = JVS_ANALOG_TARGET_RX;
    config.target[3] = JVS_ANALOG_TARGET_RY;
  }
}

void jvsAnalogSanitize(JvsAnalogConfig& config) {
  if (config.format_version != JVS_ANALOG_CONFIG_FORMAT_VERSION) {
    config = jvsAnalogDefaultConfig();
    return;
  }
  if (config.profile >= JVS_ANALOG_PROFILE_COUNT) {
    config.profile = JVS_ANALOG_PROFILE_DIGITAL;
  }
  if (config.expected_bits > 16) {
    config.expected_bits = 0;
  }

  uint8_t usedTargets = 0;
  for (uint8_t channel = 0; channel < JVS_ANALOG_CONFIG_CHANNELS; ++channel) {
    JvsAnalogTarget target =
        static_cast<JvsAnalogTarget>(config.target[channel]);
    if (target >= JVS_ANALOG_TARGET_COUNT || config.profile == JVS_ANALOG_PROFILE_DIGITAL) {
      target = JVS_ANALOG_TARGET_OFF;
    }

    if (target != JVS_ANALOG_TARGET_OFF) {
      const uint8_t targetBit = static_cast<uint8_t>(1u << target);
      if ((usedTargets & targetBit) != 0) {
        target = JVS_ANALOG_TARGET_OFF;
      } else {
        usedTargets |= targetBit;
      }
    }
    config.target[channel] = static_cast<uint8_t>(target);

    if (target == JVS_ANALOG_TARGET_OFF) {
      config.calibrated_mask &= static_cast<uint8_t>(~(1u << channel));
      config.invert_mask &= static_cast<uint8_t>(~(1u << channel));
    }
  }

  const uint16_t minimumTravel = jvsAnalogMinimumTravel(config.expected_bits);
  for (uint8_t channel = 0; channel < JVS_ANALOG_CONFIG_CHANNELS; ++channel) {
    if (!jvsAnalogChannelCalibrationUsable(config, channel, minimumTravel)) {
      config.calibrated_mask &= static_cast<uint8_t>(~(1u << channel));
    }
  }
  config.calibrated_mask &= 0x0fu;
  config.invert_mask &= 0x0fu;
}

const char* jvsAnalogProfileName(JvsAnalogProfile profile) {
  switch (profile) {
    case JVS_ANALOG_PROFILE_DIGITAL: return "Digital";
    case JVS_ANALOG_PROFILE_TWO_AXIS: return "2-Axis";
    case JVS_ANALOG_PROFILE_DRIVING: return "Driving";
    case JVS_ANALOG_PROFILE_CUSTOM: return "Custom";
    case JVS_ANALOG_PROFILE_LEGACY:
    default:
      return "Legacy";
  }
}

const char* jvsAnalogTargetName(JvsAnalogTarget target) {
  switch (target) {
    case JVS_ANALOG_TARGET_LX: return "LX";
    case JVS_ANALOG_TARGET_LY: return "LY";
    case JVS_ANALOG_TARGET_RX: return "RX";
    case JVS_ANALOG_TARGET_RY: return "RY";
    case JVS_ANALOG_TARGET_LT: return "LT";
    case JVS_ANALOG_TARGET_RT: return "RT";
    case JVS_ANALOG_TARGET_OFF:
    default:
      return "Off";
  }
}

uint16_t jvsAnalogBoardIdCrc(const char* boardId) {
  if (boardId == nullptr || boardId[0] == '\0') {
    return 0;
  }
  uint16_t crc = 0xffffu;
  while (*boardId != '\0') {
    crc ^= static_cast<uint16_t>(
        static_cast<uint8_t>(*boardId++)) << 8;
    for (uint8_t bit = 0; bit < 8; ++bit) {
      crc = (crc & 0x8000u)
                ? static_cast<uint16_t>((crc << 1) ^ 0x1021u)
                : static_cast<uint16_t>(crc << 1);
    }
  }
  return crc;
}

uint16_t jvsAnalogMinimumTravel(uint8_t significantBits) {
  if (significantBits == 0 || significantBits > 16) {
    return kFallbackMinimumTravel;
  }
  const uint8_t shift = static_cast<uint8_t>(16u - significantBits);
  const uint32_t fourCounts = 4u << shift;
  return static_cast<uint16_t>(
      fourCounts > kFallbackMinimumTravel
          ? (fourCounts > 0xffffu ? 0xffffu : fourCounts)
          : kFallbackMinimumTravel);
}

bool jvsAnalogCapturedRangeUsable(JvsAnalogTarget target, bool inverted,
                                  uint16_t minimum, uint16_t center,
                                  uint16_t maximum,
                                  uint16_t minimumTravel) {
  if (minimum > center || center > maximum) {
    return false;
  }
  if (targetIsCentered(target)) {
    return static_cast<uint32_t>(center) - minimum >= minimumTravel &&
           static_cast<uint32_t>(maximum) - center >= minimumTravel;
  }
  if (targetIsTrigger(target)) {
    return inverted
        ? static_cast<uint32_t>(center) - minimum >= minimumTravel
        : static_cast<uint32_t>(maximum) - center >= minimumTravel;
  }
  return false;
}

bool jvsAnalogChannelCalibrationUsable(const JvsAnalogConfig& config,
                                       uint8_t channel,
                                       uint16_t minimumTravel) {
  if (channel >= JVS_ANALOG_CONFIG_CHANNELS ||
      (config.calibrated_mask & (1u << channel)) == 0) {
    return false;
  }
  const JvsAnalogTarget target =
      static_cast<JvsAnalogTarget>(config.target[channel]);
  return jvsAnalogCapturedRangeUsable(
      target,
      (config.invert_mask & (1u << channel)) != 0,
      config.minimum[channel],
      config.center[channel],
      config.maximum[channel],
      minimumTravel);
}

bool jvsAnalogConfigMatchesBoard(const JvsAnalogConfig& config,
                                 const char* boardId,
                                 uint8_t analogChannels,
                                 uint8_t analogBits) {
  if (config.profile == JVS_ANALOG_PROFILE_LEGACY ||
      config.format_version != JVS_ANALOG_CONFIG_FORMAT_VERSION) {
    return false;
  }
  // A profile records its own board's channel count and fits while the bus
  // has at least that many, so a chained board coming or going keeps it.
  // Records saved before 2026-11-10 hold the bus total instead.
  if (config.expected_channels != 0 &&
      config.expected_channels > analogChannels) {
    return false;
  }
  if (config.expected_bits != 0 && config.expected_bits != analogBits) {
    return false;
  }
  const uint16_t currentBoardCrc = jvsAnalogBoardIdCrc(boardId);
  return config.board_id_crc == 0 ||
         (currentBoardCrc != 0 &&
          config.board_id_crc == currentBoardCrc);
}

int16_t jvsAnalogMapBipolar(uint16_t sample, uint16_t minimum,
                            uint16_t center, uint16_t maximum,
                            bool inverted) {
  if (minimum >= center || center >= maximum) {
    return rawSignedAxis(sample, inverted);
  }

  int32_t mapped = 0;
  if (sample <= center) {
    if (sample < minimum) sample = minimum;
    mapped = -static_cast<int32_t>(
        (static_cast<uint64_t>(center - sample) * 32768u) /
        (center - minimum));
  } else {
    if (sample > maximum) sample = maximum;
    mapped = static_cast<int32_t>(
        (static_cast<uint64_t>(sample - center) * 32767u) /
        (maximum - center));
  }

  if (inverted) {
    mapped = -mapped;
    if (mapped > 32767) mapped = 32767;
  }
  if (mapped < -32768) mapped = -32768;
  if (mapped > 32767) mapped = 32767;
  return static_cast<int16_t>(mapped);
}

// A pedal's pot drifts a little past the rest it was calibrated at, which
// would read as a small constant press. The first 1/32 of the travel (about
// 3%) reads as released; the rest still spans 0-255.
uint16_t jvsAnalogTriggerRestMargin(uint16_t travel) {
  return static_cast<uint16_t>(travel / 32u);
}

uint8_t jvsAnalogMapTrigger(uint16_t sample, uint16_t minimum,
                            uint16_t center, uint16_t maximum,
                            bool inverted) {
  if (inverted) {
    if (minimum >= center) {
      return static_cast<uint8_t>(255u - (sample >> 8));
    }
    const uint16_t rest = static_cast<uint16_t>(
        center - jvsAnalogTriggerRestMargin(center - minimum));
    if (sample >= rest) return 0;
    if (sample <= minimum) return 255;
    return static_cast<uint8_t>(
        (static_cast<uint32_t>(rest - sample) * 255u) / (rest - minimum));
  }

  if (maximum <= center) {
    return static_cast<uint8_t>(sample >> 8);
  }
  const uint16_t rest = static_cast<uint16_t>(
      center + jvsAnalogTriggerRestMargin(maximum - center));
  if (sample <= rest) return 0;
  if (sample >= maximum) return 255;
  return static_cast<uint8_t>(
      (static_cast<uint32_t>(sample - rest) * 255u) / (maximum - rest));
}
