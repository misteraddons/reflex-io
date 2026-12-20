#pragma once

#include "jvs_analog_layout.h"

// Names a cabinet's analog controls from how they move, for the OLED alone. USB
// axes come from the saved routes, whatever this finds.
//
// The bus reports a channel count and nothing else, and a rest position proves
// nothing: the Crazy Taxi gas pedal rests at 0x6D00, close to mid-scale. So a
// control is centered once it has travelled both ways from rest, and a pedal
// while it has only travelled one way. One centered control with two pedals is a
// wheel cabinet. Two centered controls alone are a stick. A stick pushed one way
// reads as a pedal until it passes rest, which is why the wheel needs both pedals.
struct JvsPanelDetector {
  static constexpr uint8_t kRestSamples = 3;
  static constexpr uint16_t kMinimumTravel = 0x1000;
  // A pedal settling just past rest must not read as travel the other way.
  static constexpr uint8_t kSideRatio = 4;

  uint16_t rest[JVS_ANALOG_CONFIG_CHANNELS]{};
  uint16_t low[JVS_ANALOG_CONFIG_CHANNELS]{};
  uint16_t high[JVS_ANALOG_CONFIG_CHANNELS]{};
  uint16_t recent[JVS_ANALOG_CONFIG_CHANNELS][kRestSamples]{};
  uint16_t boardCrc = 0;
  uint8_t analogChannels = 0, analogBits = 0;
  uint8_t restCount = 0, recentCount = 0, recentIndex = 0;

  static uint16_t median(uint16_t a, uint16_t b, uint16_t c) {
    if (a > b) { const auto value = a; a = b; b = value; }
    if (b > c) { b = c; }
    return a > b ? a : b;
  }

  uint8_t channelCount() const {
    return analogChannels < JVS_ANALOG_CONFIG_CHANNELS
        ? analogChannels : JVS_ANALOG_CONFIG_CHANNELS;
  }

  // A board that drops off the bus and returns keeps what it has shown so far.
  void observe(const char* boardId, uint8_t channels, uint8_t bits,
               const uint16_t* values) {
    if (!boardId || !boardId[0] || channels == 0) return;
    const uint16_t crc = jvsAnalogBoardIdCrc(boardId);
    if (crc != boardCrc || channels != analogChannels || bits != analogBits) {
      *this = {};
      boardCrc = crc;
      analogChannels = channels;
      analogBits = bits;
    }
    const uint8_t count = channelCount();
    for (uint8_t i = 0; i < count; ++i) recent[i][recentIndex] = values[i];
    recentIndex = (recentIndex + 1u) % kRestSamples;
    if (recentCount < kRestSamples) ++recentCount;
    if (recentCount < kRestSamples) return;
    for (uint8_t i = 0; i < count; ++i) {
      const uint16_t value = median(recent[i][0], recent[i][1], recent[i][2]);
      if (restCount < kRestSamples) {
        rest[i] = low[i] = high[i] = value;
      } else {
        if (value < low[i]) low[i] = value;
        if (value > high[i]) high[i] = value;
      }
    }
    if (restCount < kRestSamples) ++restCount;
  }

  uint16_t threshold() const {
    const uint16_t travel = jvsAnalogMinimumTravel(analogBits);
    return travel > kMinimumTravel ? travel : kMinimumTravel;
  }

  uint16_t below(uint8_t channel) const { return rest[channel] - low[channel]; }
  uint16_t above(uint8_t channel) const { return high[channel] - rest[channel]; }

  bool centered(uint8_t channel) const {
    const uint16_t a = below(channel), b = above(channel);
    const uint16_t smaller = a < b ? a : b, larger = a < b ? b : a;
    return smaller >= threshold() &&
           uint32_t(smaller) * kSideRatio >= uint32_t(larger);
  }

  bool pedal(uint8_t channel) const {
    const uint16_t a = below(channel), b = above(channel);
    return !centered(channel) && (a > b ? a : b) >= threshold();
  }

  JvsAnalogLayout layout() const {
    uint8_t centeredCount = 0, pedalCount = 0;
    for (uint8_t i = 0; i < channelCount(); ++i) {
      if (centered(i)) ++centeredCount;
      else if (pedal(i)) ++pedalCount;
    }
    if (centeredCount == 1 && pedalCount >= 2) return JvsAnalogLayout::WheelPedals;
    if (centeredCount == 2 && pedalCount == 0) return JvsAnalogLayout::Joystick;
    return JvsAnalogLayout::Off;
  }

  // Routes for the picture only. Sega lists gas before brake and, for a stick, Y
  // before X with both reversed (MAME crzytaxi and monkeyba). No stick has been
  // measured, so the dot's direction is unconfirmed.
  bool displayConfig(JvsAnalogConfig& config) const {
    const JvsAnalogLayout found = layout();
    if (found == JvsAnalogLayout::Off) return false;
    const bool wheel = found == JvsAnalogLayout::WheelPedals;
    config = jvsAnalogDefaultConfig();
    config.profile = wheel ? JVS_ANALOG_PROFILE_DRIVING : JVS_ANALOG_PROFILE_TWO_AXIS;
    config.board_id_crc = boardCrc;
    config.expected_channels = analogChannels;
    config.expected_bits = analogBits;
    uint8_t axes = 0, pedals = 0;
    for (uint8_t i = 0; i < channelCount(); ++i) {
      bool inverted = false;
      if (centered(i)) {
        config.target[i] = wheel ? JVS_ANALOG_TARGET_LX
            : axes++ == 0 ? JVS_ANALOG_TARGET_LY : JVS_ANALOG_TARGET_LX;
        inverted = !wheel;
      } else if (pedal(i) && pedals < 2) {
        config.target[i] = pedals++ == 0 ? JVS_ANALOG_TARGET_RT : JVS_ANALOG_TARGET_LT;
        inverted = below(i) > above(i);
      } else {
        continue;
      }
      config.minimum[i] = low[i];
      config.center[i] = rest[i];
      config.maximum[i] = high[i];
      config.calibrated_mask |= static_cast<uint8_t>(1u << i);
      if (inverted) config.invert_mask |= static_cast<uint8_t>(1u << i);
    }
    return true;
  }
};
