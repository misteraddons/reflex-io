#pragma once

#include <stdint.h>

// Practice settings never leave this object. Holds use the same 1.5-second
// threshold as the menus, and every successful hold consumes its release.
namespace setup_button_tour {
enum Lesson : uint8_t { Scroll, Toggle, Cancel, Save, Defaults, HomeShortcuts, Finished };
enum class Result : uint8_t { None, Setup, Skip };
struct State {
  Lesson lesson = Scroll;
  uint8_t cursor = 0;
  uint8_t edited = 0;
  uint8_t saved = 0;
  bool active = false;
  bool intro = true;
  bool waitRelease = false;
  bool timing = false;
  uint8_t choiceButtons = 0;
  uint32_t holdStart = 0;
};
constexpr uint32_t kHoldMs = 1500;

inline void begin(State& state) { state = State{}; state.active = true; }

// Require a short, single-button press that started on this page. BOOTSEL
// can report a Left tap after both debounced levels have returned to idle.
inline Result updateChoice(State& s, bool left, bool right, bool leftTap,
                           bool rightTap, uint32_t now) {
  constexpr uint8_t kLeft = 1, kRight = 2;
  const uint8_t pressed = (left ? kLeft : 0) | (right ? kRight : 0);
  if (pressed) {
    if (!s.timing) {
      s.timing = true;
      s.holdStart = now;
      s.choiceButtons = 0;
    }
    s.choiceButtons |= pressed;
    return Result::None;
  }
  if (s.timing) {
    s.timing = false;
    if (uint32_t(now - s.holdStart) >= kHoldMs) s.choiceButtons = 0;
  }

  if (rightTap && s.choiceButtons == kRight) {
    s.choiceButtons = 0;
    if (s.lesson == HomeShortcuts) {
      s.lesson = Finished;
      return Result::None;
    }
    s.active = false;
    return Result::Setup;
  }
  if (s.lesson == Finished && leftTap && s.choiceButtons == kLeft) {
    s.active = false;
    return Result::Skip;
  }
  return Result::None;
}

inline Result update(State& s, bool left, bool right, bool leftTap,
                     bool rightTap, uint32_t now) {
  if (!s.active) return Result::None;
  if (s.waitRelease) {
    if (!left && !right) s.waitRelease = false;
    return Result::None;
  }
  if (s.intro) {
    if (rightTap) s.intro = false;
    return Result::None;
  }
  if (s.lesson == HomeShortcuts || s.lesson == Finished) {
    return updateChoice(s, left, right, leftTap, rightTap, now);
  }
  const bool expectedHold =
      (s.lesson == Cancel && left && !right) ||
      (s.lesson == Save && right && !left) ||
      (s.lesson == Defaults && left && right);
  if (expectedHold) {
    if (!s.timing) { s.timing = true; s.holdStart = now; }
    if (uint32_t(now - s.holdStart) >= kHoldMs) {
      if (s.lesson == Cancel) {
        s.edited = s.saved;
        s.lesson = Save;
      } else if (s.lesson == Save) {
        s.saved = s.edited;
        s.lesson = Defaults;
      } else {
        s.saved = s.edited = 0;
        s.lesson = HomeShortcuts;
      }
      s.timing = false;
      s.waitRelease = true;
    }
    return Result::None;
  }
  s.timing = false;
  if (leftTap) {
    s.cursor = (s.cursor + 1) % 3;
    if (s.lesson == Scroll) s.lesson = Toggle;
  } else if (rightTap) {
    s.edited ^= uint8_t(1u << s.cursor);
    if (s.lesson == Toggle) s.lesson = Cancel;
  }
  return Result::None;
}
}  // namespace setup_button_tour
