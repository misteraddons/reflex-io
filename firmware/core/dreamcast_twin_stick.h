#pragma once

#include <stdint.h>
#include <string.h>

#include "controller_state.h"
#include "dpad_mode.h"
#include "../output/output_mode.h"

// Dreamcast has no physical Capture button. Use its source slot for D-pad 2
// routing so existing per-output remap records keep their layout.
constexpr uint8_t DREAMCAST_TWIN_STICK_MODE_SLOT = 13;
constexpr uint8_t DREAMCAST_TWIN_STICK_MODE_BASE = 24;
// The Dreamcast poller stores D-pad 2 and Pause at the start of frame.EXTRA.
constexpr uint8_t DREAMCAST_TWIN_STICK_EXTRA_SHIFT = 14;
constexpr uint32_t DREAMCAST_TWIN_STICK_ADDITIONAL_CONTROLS =
    0x1Fu << DREAMCAST_TWIN_STICK_EXTRA_SHIFT;

inline bool controllerFrameIsDreamcastTwinStick(const controller_state_t& frame) {
  return frame.connected && strcmp(frame.controller_type_name, "Twin-Stick") == 0;
}

constexpr bool dreamcastTwinStickXInputOutput(outputMode_t output) {
  return output == OUTPUT_XINPUT || output == OUTPUT_XINPUTW || output == OUTPUT_XINPUT2P;
}

constexpr bool dreamcastTwinStickOutputSupportsRouting(outputMode_t output) {
  return output == OUTPUT_HID || output == OUTPUT_MISTER || dreamcastTwinStickXInputOutput(output);
}

constexpr bool dreamcastTwinStickModeIsEncoded(uint8_t value) {
  return value >= DREAMCAST_TWIN_STICK_MODE_BASE &&
         value <= DREAMCAST_TWIN_STICK_MODE_BASE + DPAD_MODE_BUTTONS;
}

constexpr uint8_t dreamcastTwinStickModeFromRemaps(const uint8_t* remaps) {
  const uint8_t value = remaps[DREAMCAST_TWIN_STICK_MODE_SLOT];
  return dreamcastTwinStickModeIsEncoded(value)
      ? value - DREAMCAST_TWIN_STICK_MODE_BASE : uint8_t(DPAD_MODE_BUTTONS);
}

constexpr uint8_t dreamcastTwinStickModeEncoding(uint8_t mode) {
  return DREAMCAST_TWIN_STICK_MODE_BASE +
         (mode <= DPAD_MODE_BUTTONS ? mode : uint8_t(DPAD_MODE_BUTTONS));
}

struct DreamcastTwinStickDirections {
  bool up;
  bool down;
  bool left;
  bool right;
};

inline DreamcastTwinStickDirections dreamcastTwinStickDpad2(uint32_t physicalButtons) {
  const uint32_t extras = physicalButtons >> DREAMCAST_TWIN_STICK_EXTRA_SHIFT;
  return {(extras & 1u) != 0, (extras & 2u) != 0, (extras & 4u) != 0, (extras & 8u) != 0};
}

namespace controller_runtime_internal {
uint32_t dreamcastTwinStickPhysicalOutputButtons(uint8_t port);
}

inline uint8_t dreamcastTwinStickHat(DreamcastTwinStickDirections directions,
                                    const controller_state_t& frame, bool includeDpad1) {
  if (includeDpad1) {
    directions.up |= frame.PAD_U;
    directions.down |= frame.PAD_D;
    directions.left |= frame.PAD_L;
    directions.right |= frame.PAD_R;
  }
  if (directions.up && directions.down) directions.up = directions.down = false;
  if (directions.left && directions.right) directions.left = directions.right = false;
  if (directions.up) return directions.right ? 1 : directions.left ? 7 : 0;
  if (directions.down) return directions.right ? 3 : directions.left ? 5 : 4;
  if (directions.right) return 2;
  if (directions.left) return 6;
  return 8;
}

template <typename Axis>
inline void dreamcastTwinStickOverlayAxes(DreamcastTwinStickDirections directions,
                                          Axis fullScale, Axis& x, Axis& y) {
  if (directions.left || directions.right) {
    x = (int(directions.right) - int(directions.left)) * fullScale;
  }
  if (directions.up || directions.down) {
    y = (int(directions.down) - int(directions.up)) * fullScale;
  }
}
