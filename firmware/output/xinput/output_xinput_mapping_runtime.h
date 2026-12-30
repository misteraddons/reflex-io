#pragma once
#if defined(ADAPT_CAP_DIRECTIONAL_HOTKEYS)
#include "../output_directional_hotkeys.h"
#endif

#include "xinput_dpad_and_stick_modes.h"

inline void map_xinput_output_to_report(uint8_t port, xinput_report_t& report) {
  const controller_state_t& frame = controllerFrameConst(port);
  analog_stick_precision input_precision = frame.sticks_precision_bits;
  analog_stick_precision output_precision = ANALOG_STICK_PRECISION_16;
  uint32_t faceButtons = applyNintendoPositionButtonMap(
    frame.digital_buttons, isPositionButtonMapActiveForXInputOutput());
  const bool n64XinputLayout = !frame.n64_output_assigned && controllerFrameTypeNameIsN64(frame);
  faceButtons = output_apply_n64_c_buttons_to_xinput_face_buttons(faceButtons, frame);
  faceButtons = output_apply_vboy_right_dpad_to_xinput_face_buttons(faceButtons, frame);
  report.a = (faceButtons & INPUT_A) != 0;
  report.b = (faceButtons & INPUT_B) != 0;
  report.x = (faceButtons & INPUT_X) != 0;
  report.y = (faceButtons & INPUT_Y) != 0;

  report.lb = n64XinputLayout ? frame.L1
                              : (isN64ZCombined() ? (frame.L1 || frame.L2) : frame.L1);
  report.rb = frame.R1;
  report.ls = n64XinputLayout ? 0 : frame.L3;
  report.rs = n64XinputLayout ? 0 : frame.R3;
  report.back = n64XinputLayout ? frame.L2 : frame.SELECT;
  report.start = frame.START;
  report.home = frame.HOME;

  // The USB descriptor advertises port 0's subtype; wheel axes and forced
  // digital triggers follow this frame's own controller, so a pad on the
  // other port keeps its sticks and analog triggers.
  const uint8_t subtype = xinput_subtype_for_controller_type(frame.controller_type_name);
  int16_t lx;
  int16_t ly;
  int16_t rx;
  int16_t ry;

  if (subtype == XINPUT_SUBTYPE_WHEEL) {
    lx = (int16_t) frame.LX * 256;
    ly = 0;
    rx = convertAnalogPrecision(frame.RX, input_precision, output_precision);
    ry = convertAnalogPrecision(frame.RY, input_precision, output_precision);
  } else {
    lx = convertAnalogPrecision(frame.LX, input_precision, output_precision);
    ly = convertAnalogPrecision(frame.LY, input_precision, output_precision);
    rx = convertAnalogPrecision(frame.RX, input_precision, output_precision);
    ry = convertAnalogPrecision(frame.RY, input_precision, output_precision);
  }

  apply_xinput_dpad_and_stick_modes(port, frame, report, lx, ly, rx, ry);

  report.lx = lx;
  report.ly = ~ly;
  report.rx = rx;
  report.ry = ~ry;

  bool force_digital_triggers = (subtype == XINPUT_SUBTYPE_ARCADESTICK || subtype == XINPUT_SUBTYPE_ARCADEPAD);
  bool has_analog_triggers = frame.HAS_ANALOG_TRIGGERS;
#ifdef ENABLE_INPUT_DREAMCAST
  if (deviceMode == RZORD_DREAMCAST) {
    has_analog_triggers =
      (trigger_mode == TRIGGER_MODE_ANALOG ||
       trigger_mode == TRIGGER_MODE_RSTICK ||
       trigger_mode == TRIGGER_MODE_BOTH);
  }
#endif
  if (triggerModeForFrame(frame) == TRIGGER_MODE_DIGITAL) {
    has_analog_triggers = false;
  }

  if (n64XinputLayout) {
    const bool cButtons = output_uses_n64_xinput_button_layout(frame);
    report.lt = cButtons && frame.B ? 0xff : 0x00;
    report.rt = cButtons && frame.A ? 0xff : 0x00;
  } else if (output_uses_vboy_xinput_button_layout(frame)) {
    report.lt = frame.B ? 0xff : 0x00;
    report.rt = frame.A ? 0xff : 0x00;
  } else if (has_analog_triggers && !force_digital_triggers) {
    report.lt = frame.ANALOG_L2;
    report.rt = frame.ANALOG_R2;
  } else {
    uint8_t lt_btn = isN64ZCombined() ? 0 : frame.L2;
    report.lt = lt_btn ? 0xff : 0x00;
    report.rt = frame.R2 ? 0xff : 0x00;
  }
#if defined(ADAPT_CAP_DIRECTIONAL_HOTKEYS)
  applyDirectionalXinputHotkeys(report, directionalHotkeyOutputButtons(port));
#endif
}

inline void map_xinput_output(uint8_t port) {
  map_xinput_output_to_report(port, _xinput_report);
}
