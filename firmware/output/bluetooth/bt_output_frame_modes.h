#pragma once

#include "../../product_config.h"
#include "../../core/controller_state.h"
#include "../../input/shared/input_button_bits.h"
#include "../xinput/xinput_dpad_and_stick_modes.h"

// What the Bluetooth report carries besides the triggers. Its D-pad is a hat,
// so the Buttons mode of a dance pad shows there as well.
struct BtOutputControls {
  uint32_t buttons;
  int16_t lx;
  int16_t ly;
  int16_t rx;
  int16_t ry;
};

// D-pad mode and Stick Inv, as on the Xbox outputs. USB and Bluetooth pads
// deliver 16-bit sticks with up negative.
inline BtOutputControls btOutputControls(uint8_t port, const controller_state_t& frame) {
  struct {
    uint8_t dpad_up, dpad_down, dpad_left, dpad_right;
  } dpad = {};
  BtOutputControls out = {frame.digital_buttons, frame.LX, frame.LY, frame.RX, frame.RY};
  apply_xinput_dpad_and_stick_modes(port, frame, dpad, out.lx, out.ly, out.rx, out.ry);
  out.buttons &= ~(INPUT_PAD_U | INPUT_PAD_D | INPUT_PAD_L | INPUT_PAD_R);
  if (dpad.dpad_up) out.buttons |= INPUT_PAD_U;
  if (dpad.dpad_down) out.buttons |= INPUT_PAD_D;
  if (dpad.dpad_left) out.buttons |= INPUT_PAD_L;
  if (dpad.dpad_right) out.buttons |= INPUT_PAD_R;
  return out;
}
