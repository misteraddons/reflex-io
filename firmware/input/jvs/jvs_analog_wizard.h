#pragma once

#include "jvs_analog_layout.h"

enum class JvsAnalogWizardPhase : uint8_t { Neutral, Control, Review };
enum class JvsAnalogWizardResult : uint8_t {
  Accepted, NoMovement, AlreadyUsed, WrongDirection, Ambiguous
};

// Transient only. The final result uses the existing 36-byte analog record.
struct JvsAnalogWizard {
  static constexpr uint8_t kNeutralSamples = 3;
  JvsAnalogConfig config{};
  JvsAnalogLayout layout = JvsAnalogLayout::WheelPedals;
  JvsAnalogWizardPhase phase = JvsAnalogWizardPhase::Neutral;
  uint16_t neutral[4][kNeutralSamples]{};
  uint16_t recent[4][3]{};
  uint16_t minimum[4]{}, maximum[4]{};
  uint8_t samples = 0, step = 0, candidates = 0;
  uint8_t recentCount = 0, recentIndex = 0, movedMask = 0, firstBelowMask = 0;

  static bool supportsPrecision(uint8_t bits) {
    // JVS function 03 uses 0 for unknown precision; samples are still 16-bit.
    // Known precision must allow four ADC counts on each side of a center.
    return bits == 0 || (bits >= 4 && bits <= 16);
  }

  bool begin(JvsAnalogLayout type, const char* boardId,
             uint8_t channels, uint8_t bits) {
    if ((type != JvsAnalogLayout::WheelPedals && type != JvsAnalogLayout::Joystick) ||
        !supportsPrecision(bits) || channels < (type == JvsAnalogLayout::WheelPedals ? 3 : 2) ||
        !boardId || !boardId[0]) return false;
    *this = {};
    layout = type;
    config = jvsAnalogDefaultConfig();
    config.profile = type == JvsAnalogLayout::WheelPedals
        ? JVS_ANALOG_PROFILE_DRIVING : JVS_ANALOG_PROFILE_TWO_AXIS;
    config.board_id_crc = jvsAnalogBoardIdCrc(boardId);
    config.expected_channels = channels;
    config.expected_bits = bits;
    for (auto& target : config.target) target = JVS_ANALOG_TARGET_OFF;
    return true;
  }

  uint16_t movementThreshold() const {
    const uint16_t travel = jvsAnalogMinimumTravel(config.expected_bits);
    return travel > 2048 ? travel : 2048;
  }

  uint16_t delta(uint16_t value, uint8_t channel) const {
    return value > config.center[channel] ? value - config.center[channel]
                                          : config.center[channel] - value;
  }

  uint8_t channelCount() const {
    return config.expected_channels < 4 ? config.expected_channels : 4;
  }

  JvsAnalogTarget target() const {
    if (step == 0) return JVS_ANALOG_TARGET_LX;
    return layout == JvsAnalogLayout::WheelPedals
        ? (step == 1 ? JVS_ANALOG_TARGET_RT : JVS_ANALOG_TARGET_LT)
        : JVS_ANALOG_TARGET_LY;
  }

  const char* prompt() const {
    if (step == 0) return layout == JvsAnalogLayout::WheelPedals
        ? "Wheel LEFT then RIGHT" : "Stick LEFT then RIGHT";
    if (layout == JvsAnalogLayout::WheelPedals)
      return step == 1 ? "Press GAS fully" : "Press BRAKE fully";
    return "Stick UP then DOWN";
  }

  void resetExtrema() {
    for (uint8_t i = 0; i < 4; ++i)
      minimum[i] = maximum[i] = config.center[i];
    recentCount = recentIndex = movedMask = firstBelowMask = 0;
  }

  static uint16_t median(uint16_t a, uint16_t b, uint16_t c) {
    if (a > b) { const auto value = a; a = b; b = value; }
    if (b > c) { b = c; }
    return a > b ? a : b;
  }

  uint16_t travel(uint8_t channel) const {
    const auto below = config.center[channel] - minimum[channel];
    const auto above = maximum[channel] - config.center[channel];
    return below > above ? below : above;
  }

  void sample(const uint16_t* values) {
    if (phase == JvsAnalogWizardPhase::Neutral) {
      for (uint8_t i = 0; i < channelCount(); ++i) neutral[i][samples] = values[i];
      if (++samples < kNeutralSamples) return;
      for (uint8_t i = 0; i < channelCount(); ++i) {
        config.center[i] = median(neutral[i][0], neutral[i][1], neutral[i][2]);
      }
      resetExtrema();
      phase = JvsAnalogWizardPhase::Control;
    } else if (phase == JvsAnalogWizardPhase::Control) {
      for (uint8_t i = 0; i < channelCount(); ++i) recent[i][recentIndex] = values[i];
      recentIndex = (recentIndex + 1u) % 3u;
      if (recentCount < 3) ++recentCount;
      if (recentCount < 3) return;
      for (uint8_t i = 0; i < channelCount(); ++i) {
        const auto value = median(recent[i][0], recent[i][1], recent[i][2]);
        if (value < minimum[i]) minimum[i] = value;
        if (value > maximum[i]) maximum[i] = value;
        if (!(movedMask & (1u << i)) && delta(value, i) >= movementThreshold()) {
          movedMask |= 1u << i;
          if (value < config.center[i]) firstBelowMask |= 1u << i;
        }
      }
    }
  }

  JvsAnalogWizardResult accept(const uint16_t*, uint8_t chosen = 0xff) {
    if (phase != JvsAnalogWizardPhase::Control)
      return JvsAnalogWizardResult::NoMovement;
    const auto role = target();
    uint8_t channel = 0xff;
    candidates = 0;
    uint16_t largest = 0, second = 0;
    bool assignedMoved = false;
    for (uint8_t i = 0; i < channelCount(); ++i) {
      const auto distance = travel(i);
      if (distance < movementThreshold()) continue;
      if (config.target[i] != JVS_ANALOG_TARGET_OFF) { assignedMoved = true; continue; }
      candidates |= 1u << i;
      if (distance > largest) { second = largest; largest = distance; channel = i; }
      else if (distance > second) second = distance;
    }
    if (channel == 0xff) return assignedMoved ? JvsAnalogWizardResult::AlreadyUsed
                                            : JvsAnalogWizardResult::NoMovement;
    if (chosen != 0xff) {
      if (chosen >= channelCount() || !(candidates & (1u << chosen)))
        return JvsAnalogWizardResult::NoMovement;
      channel = chosen;
    } else if (uint32_t(second) * 5 >= uint32_t(largest) * 4) {
      return JvsAnalogWizardResult::Ambiguous;
    }
    const bool centered = role == JVS_ANALOG_TARGET_LX || role == JVS_ANALOG_TARGET_LY;
    bool reverse;
    if (centered) {
      if (config.center[channel] - minimum[channel] < movementThreshold() ||
          maximum[channel] - config.center[channel] < movementThreshold())
        return JvsAnalogWizardResult::WrongDirection;
      // The first deliberate direction in the sweep is LEFT or UP.
      reverse = !(firstBelowMask & (1u << channel));
    } else {
      reverse = config.center[channel] - minimum[channel] >
                maximum[channel] - config.center[channel];
    }
    if (!jvsAnalogCapturedRangeUsable(role, reverse, minimum[channel],
          config.center[channel], maximum[channel], jvsAnalogMinimumTravel(config.expected_bits)))
      return JvsAnalogWizardResult::NoMovement;
    config.target[channel] = role;
    if (reverse) config.invert_mask |= 1u << channel;
    config.minimum[channel] = minimum[channel];
    config.maximum[channel] = maximum[channel];
    config.calibrated_mask |= 1u << channel;
    ++step;
    resetExtrema();
    if (step == (layout == JvsAnalogLayout::WheelPedals ? 3 : 2))
      phase = JvsAnalogWizardPhase::Review;
    return JvsAnalogWizardResult::Accepted;
  }
};
