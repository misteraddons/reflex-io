#pragma once

#include "../../core/controller_axis_roles.h"

#include <cstring>

#include "../../core/controller_settings_state.h"
#include "../../core/controller_state.h"
#include "../../core/dpad_mode.h"
#ifdef ENABLE_INPUT_DREAMCAST
#include "../../core/button_remap.h"
#include "../../core/device_runtime_state.h"
#include "../../core/dreamcast_twin_stick.h"
#endif
#ifdef ENABLE_INPUT_JAGUAR
#include "../../input/jaguar/input_jaguar_runtime_state.h"
#endif

// D-pad mode and Stick Inv for every Xbox output and for Bluetooth output. The
// axes are final 16-bit values with up negative; the caller writes them to its
// report.
extern "C++" template <typename Report>
inline void apply_xinput_dpad_and_stick_modes(uint8_t port, const controller_state_t& frame,
                                              Report& report, int16_t& lx, int16_t& ly,
                                              int16_t& rx, int16_t& ry) {
  (void)port;  // only read with Jaguar input compiled in
  uint8_t effective_dpad_mode = effective_dpad_mode_for_sticks(
    controllerDpadMode(frame, dpad_mode),
    frame.HAS_ANALOG_STICK_MAIN,
    frame.HAS_ANALOG_STICK_AUX);
#if defined(ADAPT_CAP_OPPOSED_DPAD_INPUT)
  const bool dancePadDetected = false;
#else
  bool isPopnOrGuitarFreaks = frame.PAD_L && frame.PAD_R;
  bool dancePadDetected = frame.PAD_U && frame.PAD_D && !isPopnOrGuitarFreaks;
#endif
  if (dancePadDetected) {
    effective_dpad_mode = DPAD_MODE_BUTTONS;
  }

  if (effective_dpad_mode == DPAD_MODE_LEFT_STICK || effective_dpad_mode == DPAD_MODE_RIGHT_STICK) {
    // Opposed directions cancel, as they do on the hat.
    const int16_t dpad_x = 32767 * (frame.PAD_R - frame.PAD_L);
    const int16_t dpad_y = 32767 * (frame.PAD_D - frame.PAD_U);

    if (effective_dpad_mode == DPAD_MODE_LEFT_STICK) {
      lx = dpad_x;
      ly = dpad_y;
    } else {
      rx = dpad_x;
      ry = dpad_y;
    }
    report.dpad_up = 0;
    report.dpad_down = 0;
    report.dpad_left = 0;
    report.dpad_right = 0;
  } else if (effective_dpad_mode == DPAD_MODE_BUTTONS) {
    report.dpad_up = frame.PAD_U;
    report.dpad_down = frame.PAD_D;
    report.dpad_left = frame.PAD_L;
    report.dpad_right = frame.PAD_R;
  } else {
    report.dpad_up = frame.PAD_U;
    report.dpad_down = frame.PAD_D;
#ifdef ENABLE_INPUT_JAGUAR
    if (jaguarRotaryActiveOnPort(port)) {
      report.dpad_left = 0;
      report.dpad_right = 0;
    } else
#endif
    {
      report.dpad_left = frame.PAD_L;
      report.dpad_right = frame.PAD_R;
    }
  }

#ifdef ENABLE_INPUT_DREAMCAST
  if (deviceMode == RZORD_DREAMCAST && controllerFrameIsDreamcastTwinStick(frame)) {
    const uint8_t dpad2Mode = dreamcastTwinStickModeFromRemaps(active_remaps);
    if (dpad2Mode != DPAD_MODE_BUTTONS) {
      const auto dpad2 = dreamcastTwinStickDpad2(
          controller_runtime_internal::dreamcastTwinStickPhysicalOutputButtons(port));
      if (dpad2Mode == DPAD_MODE_DPAD) {
        const uint8_t hat = dreamcastTwinStickHat(
            dpad2, frame, effective_dpad_mode == DPAD_MODE_DPAD);
        report.dpad_up = hat == 0 || hat == 1 || hat == 7;
        report.dpad_down = hat == 3 || hat == 4 || hat == 5;
        report.dpad_left = hat == 5 || hat == 6 || hat == 7;
        report.dpad_right = hat == 1 || hat == 2 || hat == 3;
      } else if (dpad2Mode == DPAD_MODE_LEFT_STICK) {
        dreamcastTwinStickOverlayAxes(dpad2, int16_t(32767), lx, ly);
      } else {
        dreamcastTwinStickOverlayAxes(dpad2, int16_t(32767), rx, ry);
      }
    }
  }
#endif
  // The negative side is one step longer, so a plain minus would leave a full
  // push where it was.
  if (stick_invert & 0x01) ly = ly == INT16_MIN ? INT16_MAX : -ly;
  if (stick_invert & 0x02) ry = ry == INT16_MIN ? INT16_MAX : -ry;
}
