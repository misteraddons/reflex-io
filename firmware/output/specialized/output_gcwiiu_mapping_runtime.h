#pragma once

#include "../../core/controller_axis_roles.h"

inline void map_gcwiiu_output(uint8_t gcindex, uint8_t port) {
  if (!gcwiiu_initialized) {
    _gcwiiu.port[gcindex] = _default_gcwiiu;
    return;
  }

  const controller_state_t& frame = controllerFrameConst(port);
  analog_stick_precision input_precision = frame.sticks_precision_bits;
  analog_stick_precision output_precision = ANALOG_STICK_PRECISION_8;
  const uint16_t analog_mid = 0x80;

  _gcwiiu.port[gcindex].powered = 1;
  _gcwiiu.port[gcindex].connection_type = frame.connected;

  _gcwiiu.port[gcindex].hat_u = frame.PAD_U;
  _gcwiiu.port[gcindex].hat_d = frame.PAD_D;
#ifdef ENABLE_INPUT_JAGUAR
  if (jaguarRotaryActiveOnPort(port)) {
    _gcwiiu.port[gcindex].hat_l = 0;
    _gcwiiu.port[gcindex].hat_r = 0;
  } else
#endif
  {
    _gcwiiu.port[gcindex].hat_l = frame.PAD_L;
    _gcwiiu.port[gcindex].hat_r = frame.PAD_R;
  }

  const uint32_t faceButtons = output_apply_n64_c_buttons_to_face_buttons(
    applyNintendoPositionButtonMap(frame.digital_buttons, isPositionButtonMapActive()),
    frame);
  _gcwiiu.port[gcindex].a = (faceButtons & INPUT_A) != 0;
  _gcwiiu.port[gcindex].b = (faceButtons & INPUT_B) != 0;
  _gcwiiu.port[gcindex].x = (faceButtons & INPUT_X) != 0;
  _gcwiiu.port[gcindex].y = (faceButtons & INPUT_Y) != 0;

  // A GameCube pad on its own port, or on a USB adapter.
  bool native_gc_input = std::strcmp(frame.controller_type_name, "GameCube") == 0;
#ifdef ENABLE_INPUT_GAMECUBE
  native_gc_input = native_gc_input || deviceMode == RZORD_GAMECUBE;
#endif
  // A GameCube pad's Z arrives on R1; a remap onto Z arrives on Select.
  const uint8_t gc_z = frame.R1 || (native_gc_input && frame.SELECT);
  const uint8_t gc_l = isN64ZCombined() ? (frame.L1 || frame.L2) : frame.L2;
  const uint8_t gc_r = output_n64_c_backing_r2(frame);

  _gcwiiu.port[gcindex].z = gc_z;
  _gcwiiu.port[gcindex].l = gc_l;
  _gcwiiu.port[gcindex].r = gc_r;
  _gcwiiu.port[gcindex].start = frame.START;

  int8_t lx = convertAnalogPrecision(frame.LX, input_precision, output_precision);
  int8_t ly = convertAnalogPrecision(frame.LY, input_precision, output_precision);
  int8_t rx = convertAnalogPrecision(frame.RX, input_precision, output_precision);
  int8_t ry = convertAnalogPrecision(frame.RY, input_precision, output_precision);

  const uint8_t effective_dpad_mode = effective_dpad_mode_for_sticks(
    controllerDpadMode(frame, dpad_mode),
    frame.HAS_ANALOG_STICK_MAIN,
    frame.HAS_ANALOG_STICK_AUX);
  if (effective_dpad_mode == DPAD_MODE_LEFT_STICK || effective_dpad_mode == DPAD_MODE_RIGHT_STICK) {
    // Opposed directions cancel, as they do on the hat.
    const int8_t dpad_x = 127 * (frame.PAD_R - frame.PAD_L);
    const int8_t dpad_y = 127 * (frame.PAD_D - frame.PAD_U);
    if (effective_dpad_mode == DPAD_MODE_LEFT_STICK) {
      lx = dpad_x;
      ly = dpad_y;
    } else {
      rx = dpad_x;
      ry = dpad_y;
    }
    _gcwiiu.port[gcindex].hat_u = 0;
    _gcwiiu.port[gcindex].hat_d = 0;
    _gcwiiu.port[gcindex].hat_l = 0;
    _gcwiiu.port[gcindex].hat_r = 0;
  }

  if (stick_invert & 0x01) ly = -ly;
  if (stick_invert & 0x02) ry = -ry;

  _gcwiiu.port[gcindex].lx = lx + analog_mid;
  _gcwiiu.port[gcindex].ly = ~(ly + analog_mid);
  _gcwiiu.port[gcindex].rx = rx + analog_mid;
  _gcwiiu.port[gcindex].ry = ~(ry + analog_mid);

  if (frame.HAS_ANALOG_TRIGGERS) {
    _gcwiiu.port[gcindex].lt = frame.ANALOG_L2;
    _gcwiiu.port[gcindex].rt = frame.ANALOG_R2;
    // A GameCube pad's L and R click only at the end of their travel.
    _gcwiiu.port[gcindex].l = gc_l | (!native_gc_input && frame.ANALOG_L2 > 100);
    _gcwiiu.port[gcindex].r = gc_r | (!native_gc_input && frame.ANALOG_R2 > 100);
  } else {
    _gcwiiu.port[gcindex].lt = gc_l ? 0xff : 0x00;
    _gcwiiu.port[gcindex].rt = gc_r ? 0xff : 0x00;
    _gcwiiu.port[gcindex].l = gc_l;
    _gcwiiu.port[gcindex].r = gc_r;
  }
}
