#pragma once

#include <stdint.h>

#include "../../core/controller_state.h"
#include "wii_guitar_axes.h"

// Guitar Hero drums and the DJ Hero turntable on a Wii extension port. Face
// buttons follow the pad colors the Xbox 360 versions use, as Modern2USB does.
// noinline keeps both out of the RAM-resident poll loop that calls them.

template <class Drums>
__attribute__((noinline)) void mapWiiDrums(const Drums& drums, controller_state_t& frame) {
  frame.HAS_ANALOG_STICK_MAIN = true;
  frame.HAS_BTN_SELECT = 1;
  frame.HAS_BTN_START = 1;
  frame.A = drums.drumGreen();
  frame.B = drums.drumRed();
  frame.X = drums.drumBlue();
  frame.Y = drums.cymbalYellow();
  frame.R1 = drums.cymbalOrange();
  frame.L1 = drums.bassPedal();
  frame.START = drums.buttonPlus();
  frame.SELECT = drums.buttonMinus();
  frame.LX = wiiGuitarStickAxis(drums.joyX());
  frame.LY = ~wiiGuitarStickAxis(drums.joyY());
  frame.RX = 0;
  frame.RY = 0;
}

// Table speed is zero at rest and about 30 either way at the fastest spin.
inline int16_t wiiTurntableSpeedAxis(int8_t speed) {
  const int16_t axis = static_cast<int16_t>(speed) * 127 / 30;
  return axis > 127 ? 127 : axis < -127 ? -127 : axis;
}

// One table can sit on either side of the base, so both tables' color buttons
// share the face buttons. The base's stick is the D-pad, because the tables,
// the effects dial and the crossfader need all four stick axes.
template <class Turntable>
__attribute__((noinline)) void mapWiiTurntable(const Turntable& deck, controller_state_t& frame) {
  constexpr int16_t kDpadThreshold = 64;
  frame.HAS_ANALOG_STICK_MAIN = true;
  frame.HAS_ANALOG_STICK_AUX = true;
  frame.HAS_BTN_SELECT = 1;
  frame.HAS_BTN_START = 1;
  frame.A = deck.buttonGreen();
  frame.B = deck.buttonRed();
  frame.X = deck.buttonBlue();
  frame.Y = deck.buttonEuphoria();
  frame.START = deck.buttonPlus();
  frame.SELECT = deck.buttonMinus();
  const int16_t stickX = wiiGuitarStickAxis(deck.joyX());
  const int16_t stickY = wiiGuitarStickAxis(deck.joyY());
  frame.PAD_L = stickX <= -kDpadThreshold;
  frame.PAD_R = stickX >= kDpadThreshold;
  frame.PAD_U = stickY >= kDpadThreshold;
  frame.PAD_D = stickY <= -kDpadThreshold;
  frame.LX = wiiTurntableSpeedAxis(deck.left.turntable());
  frame.LY = wiiTurntableSpeedAxis(deck.right.turntable());
  frame.RX = static_cast<int16_t>(deck.effectDial()) * 255 / 31 - 128;
  frame.RY = static_cast<int16_t>(deck.crossfadeSlider()) * 17 - 128;
}
