#pragma once

#include "../../core/hid_mapping_profiles.h"

// Prompt order is U/D/L/R; stored HID directions are U/D/R/L.
inline uint8_t hidDirectionForPrompt(uint8_t prompt) {
  return prompt < 2 ? prompt : prompt < 4 ? (prompt ^ 1u)
                                              : HID_MAPPING_SOURCE_NONE;
}

struct HidDirectionSample {
  uint32_t buttons = 0;
  uint16_t axis_negative = 0;
  uint16_t axis_positive = 0;
  uint16_t axis_valid = 0;
  uint8_t dpad = 0;
  uint8_t hat = 0xff;
  bool hat_present = false;
};

// Learn one movement control. A stuck hat cannot arm, and a held control must
// return to neutral for 50 ms before the next direction can be accepted.
class HidDirectionCapture {
 public:
  enum class Kind : uint8_t { None, Hat, Discrete, Buttons, Axes };
  static constexpr uint8_t kAxes = 12;

  void reset() { *this = HidDirectionCapture{}; }
  bool complete() const { return captured_ == 0x0f; }
  Kind kind() const { return kind_; }
  uint8_t buttonSource(uint8_t direction) const {
    return kind_ == Kind::Buttons && direction < 4 &&
                   (captured_ & (1u << direction))
        ? sources_[direction] : HID_MAPPING_SOURCE_NONE;
  }
  bool usesAxis(uint8_t source) const {
    if (kind_ != Kind::Axes) return false;
    for (uint8_t d = 0; d < 4; ++d)
      if ((captured_ & (1u << d)) && sources_[d] == source) return true;
    return false;
  }

  bool capture(uint8_t prompt, const HidDirectionSample& sample, uint32_t now) {
    const uint8_t direction = hidDirectionForPrompt(prompt);
    if (direction >= 4 || (captured_ & (1u << direction))) return false;
    const uint16_t activeAxes = sample.axis_negative | sample.axis_positive;
    // Prevent changing axes while the previously captured axis is still held.
    const bool axisReleased = kind_ != Kind::Axes || lastAxis_ == 0xff ||
        ((sample.axis_valid & (1u << lastAxis_)) &&
         !(activeAxes & (1u << lastAxis_)));
    const bool hatReady = gates_[0].update(
        sample.hat_present && sample.hat > 7, now);
    const bool discreteReady = gates_[1].update(sample.dpad == 0, now);
    const bool buttonsReady = gates_[2].update(sample.buttons == 0, now);
    uint16_t readyAxes = 0;
    for (uint8_t axis = 0; axis < kAxes; ++axis) {
      if (gates_[3 + axis].update(axisReleased &&
              (sample.axis_valid & (1u << axis)) &&
              !(activeAxes & (1u << axis)), now)) {
        readyAxes |= 1u << axis;
      }
      if (activeAxes & (1u << axis)) gates_[3 + axis] = ReleaseGate{};
    }
    // A wrong direction, duplicate binding or chord also consumes the press.
    // Sliding from it to another held input cannot supply a fresh capture.
    if (sample.hat_present && sample.hat <= 7) gates_[0] = ReleaseGate{};
    if (sample.dpad) gates_[1] = ReleaseGate{};
    if (sample.buttons) gates_[2] = ReleaseGate{};
    static constexpr uint8_t hats[4] = {0, 4, 2, 6};
    if (accepts(Kind::Hat) && hatReady && sample.hat_present &&
        sample.hat == hats[direction]) {
      return accept(Kind::Hat, direction, 0, false);
    }
    if (accepts(Kind::Discrete) && discreteReady &&
        sample.dpad == (1u << direction)) {
      return accept(Kind::Discrete, direction, direction, false);
    }
    if (accepts(Kind::Buttons) && buttonsReady && single(sample.buttons)) {
      return accept(Kind::Buttons, direction, bitIndex(sample.buttons), false);
    }
    const uint16_t candidates = activeAxes & readyAxes;
    if (accepts(Kind::Axes) && single(candidates)) {
      const uint8_t axis = bitIndex(candidates);
      return accept(Kind::Axes, direction, axis,
                    (sample.axis_positive & (1u << axis)) != 0);
    }
    return false;
  }

  bool apply(HidMappingProfile& profile) const {
    if (!complete()) return false;
    profile.flags &= ~(HID_MAPPING_PROFILE_BUTTON_DPAD |
                       HID_MAPPING_PROFILE_AXIS_DPAD);
    profile.flags |= HID_MAPPING_PROFILE_DIRECTIONS_TAUGHT;
    profile.hat_source = kind_ == Kind::Hat ? 0 : HID_MAPPING_SOURCE_NONE;
    for (uint8_t d = 0; d < 4; ++d) {
      profile.axis_flags[d] &= 0x03;
      if (kind_ == Kind::Buttons)
        hidMappingProfileSetButtonDpadSource(profile, d, sources_[d]);
      else if (kind_ == Kind::Axes)
        hidMappingProfileSetAxisDpadSource(profile, d, sources_[d],
                                         (positive_ & (1u << d)) != 0);
    }
    return true;
  }

 private:
  struct ReleaseGate {
    uint32_t since = 0;
    bool timing = false;
    bool armed = false;
    bool update(bool neutral, uint32_t now) {
      if (neutral) {
        if (!timing) { timing = true; since = now; }
        if (uint32_t(now - since) >= 50) armed = true;
      } else {
        timing = false;
      }
      return armed;
    }
  };
  static bool single(uint32_t value) { return value && !(value & (value - 1)); }
  static uint8_t bitIndex(uint32_t value) {
    uint8_t index = 0;
    while ((value & 1) == 0) { value >>= 1; ++index; }
    return index;
  }
  bool accepts(Kind value) const { return kind_ == Kind::None || kind_ == value; }
  bool accept(Kind kind, uint8_t direction, uint8_t source, bool positive) {
    for (uint8_t d = 0; d < 4; ++d) {
      if (!(captured_ & (1u << d))) continue;
      if ((kind == Kind::Buttons || kind == Kind::Axes) &&
          sources_[d] == source &&
          (kind == Kind::Buttons || bool(positive_ & (1u << d)) == positive))
        return false;
    }
    kind_ = kind;
    sources_[direction] = source;
    if (positive) positive_ |= 1u << direction;
    captured_ |= 1u << direction;
    lastAxis_ = kind == Kind::Axes ? source : 0xff;
    for (auto& gate : gates_) gate = ReleaseGate{};
    return true;
  }
  ReleaseGate gates_[3 + kAxes]{};
  Kind kind_ = Kind::None;
  uint8_t captured_ = 0;
  uint8_t sources_[4]{};
  uint8_t positive_ = 0;
  uint8_t lastAxis_ = 0xff;
};
