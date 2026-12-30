#pragma once

#include <stdint.h>

#include "../../core/controller_state.h"
#include "../shared/input_button_bits.h"

// A Switch 1 Joy-Con arrives as a small pad held sideways, SL and SR up. As
// half of a pair it is held upright, so every control turns by 90 degrees and
// the right half's stick is the right stick. A Switch 2 half is already upright.
struct JoyconUprightButton {
  uint32_t sideways;
  uint32_t left;
  uint32_t right;
};

constexpr JoyconUprightButton kJoyconUprightButtons[] = {
    {INPUT_A, INPUT_PAD_L, INPUT_B},
    {INPUT_B, INPUT_PAD_D, INPUT_Y},
    {INPUT_X, INPUT_PAD_U, INPUT_A},
    {INPUT_Y, INPUT_PAD_R, INPUT_X},
    {INPUT_L1, INPUT_L2, INPUT_R2},         // ZL, ZR
    {INPUT_R1, INPUT_L1, INPUT_R1},         // L, R
    {INPUT_L2, INPUT_EXTRA2, INPUT_EXTRA2}, // SL
    {INPUT_R2, INPUT_EXTRA3, INPUT_EXTRA3}, // SR
    {INPUT_L3, INPUT_L3, INPUT_R3},
    {INPUT_START, INPUT_CAPTURE, INPUT_START},  // Capture, +
    {INPUT_SELECT, INPUT_SELECT, INPUT_HOME},   // -, Home
};

inline int16_t joyconInvertedAxis(int16_t value) {
  return value == INT16_MIN ? INT16_MAX : static_cast<int16_t>(-value);
}

inline void turnJoyconUpright(controller_state_t& frame, bool left) {
  uint32_t buttons = 0;
  for (const JoyconUprightButton& button : kJoyconUprightButtons) {
    if (frame.digital_buttons & button.sideways) {
      buttons |= left ? button.left : button.right;
    }
  }
  frame.digital_buttons = buttons;
  const int16_t x = frame.LX;
  const int16_t y = frame.LY;
  frame.LX = left ? joyconInvertedAxis(y) : 0;
  frame.LY = left ? x : 0;
  frame.RX = left ? 0 : y;
  frame.RY = left ? 0 : joyconInvertedAxis(x);
}

// Make one pad of both upright halves in `first`. Each half has its own SL and
// SR; the second's go out as buttons 20 and 21, as in the ordinary merge.
inline void joinJoyconPair(controller_state_t& first,
                           const controller_state_t& second,
                           bool firstIsLeft) {
  constexpr uint32_t kSideButtons = INPUT_EXTRA2 | INPUT_EXTRA3;
  constexpr uint8_t kSecondSideButtonShift = 3;
  static_assert((INPUT_EXTRA2 << kSecondSideButtonShift) == INPUT_EXTRA5 &&
                (INPUT_EXTRA3 << kSecondSideButtonShift) == INPUT_EXTRA6,
                "second half's side buttons use EXTRA5 and EXTRA6");
  first.digital_buttons |= (second.digital_buttons & ~kSideButtons) |
      ((second.digital_buttons & kSideButtons) << kSecondSideButtonShift);
  const controller_state_t& leftHalf = firstIsLeft ? first : second;
  const controller_state_t& rightHalf = firstIsLeft ? second : first;
  const int16_t lx = leftHalf.LX;
  const int16_t ly = leftHalf.LY;
  const int16_t rx = rightHalf.RX;
  const int16_t ry = rightHalf.RY;
  first.LX = lx;
  first.LY = ly;
  first.RX = rx;
  first.RY = ry;
  first.HAS_ANALOG_STICK_MAIN = true;
  first.HAS_ANALOG_STICK_AUX = true;
}
