#pragma once

#include <cstring>
#include "controller_state.h"

// Fishing RX is a unipolar reel-speed axis (rest -128, full 127), not a
// centered second stick. Keep stick centering/deadzones off that axis.
// Gamepad report builders also keep D-pad mode at normal (ID 0) for Fishing,
// preserving both analog controls despite a saved PSX D-pad-to-stick setting.
inline bool controllerHasReelSpeedAxis(const controller_state_t& frame) {
  return frame.connected && std::strcmp(frame.controller_type_name, "Fishing") == 0;
}

// RX/RY are rod acceleration. The other two readings occupy the extension
// bank, independently of the PSX reel and the controller's trigger policy.
inline bool controllerIsDreamcastFishing(const controller_state_t& frame) {
  return frame.connected && std::strcmp(frame.controller_type_name, "DC Fishing") == 0;
}

// Neither rod has a D-pad that can replace a stick. Keep the PSX reel and
// Dreamcast motion on their own axes while preserving each rod's identity.
inline uint8_t controllerDpadMode(const controller_state_t& frame, uint8_t mode) {
#ifdef ENABLE_INPUT_DREAMCAST
  if (controllerIsDreamcastFishing(frame)) return 0;
#endif
  return std::strcmp(frame.controller_type_name, "Fishing") == 0 ? uint8_t(0) : mode;
}

// A captured rod read at most 21 on the reel while being cast without winding,
// and about 60 when wound slowly.
constexpr uint8_t kDreamcastReelPressed = 32;

// For outputs without a reel axis. The rod reports its reel where a Dreamcast
// pad reports the right trigger, so those outputs send it as that trigger.
// A button remapped to a trigger is a full pull.
inline void presentDreamcastReelAsTrigger(controller_state_t& frame, bool digitalOnly) {
  const uint8_t reel = frame.reel_speed;
  if (!digitalOnly) {
    frame.HAS_ANALOG_TRIGGERS = true;
    frame.ANALOG_L2 = frame.L2 ? 255 : 0;
    frame.ANALOG_R2 = frame.R2 ? 255 : reel;
  }
  frame.R2 |= reel >= kDreamcastReelPressed;
}

// The XE-1AP has a center trimmer for each axis, and its stick springs back to
// within about 12 counts, not to one place. Where it rests is not its center.
inline bool controllerHasCenterTrimmers(const controller_state_t& frame) {
#ifdef ENABLE_INPUT_MEGADRIVE
  return frame.connected && std::strcmp(frame.controller_type_name, "XE-1AP") == 0;
#else
  (void)frame;
  return false;
#endif
}

// Controls that stay where they are left: a paddle, and the Wii turntable's
// effects dial and crossfader. Its tables' speed is exactly zero at rest.
inline bool controllerStaysWhereLeft(const controller_state_t& frame) {
  if (!frame.connected) return false;
#ifdef ENABLE_INPUT_SMS
  if (std::strcmp(frame.controller_type_name, "SMS Paddle") == 0) return true;
#endif
#ifdef ENABLE_INPUT_WII
  if (std::strcmp(frame.controller_type_name, "Turntable") == 0) return true;
#endif
  return false;
}

// The Wii guitar's right stick X is its whammy bar, which rests at one end.
inline bool controllerHasWhammyBar(const controller_state_t& frame) {
#ifdef ENABLE_INPUT_WII
  return frame.connected && std::strcmp(frame.controller_type_name, "Guitar") == 0;
#else
  (void)frame;
  return false;
#endif
}

// A brake held at notch 1 can look like a small right-stick offset.
inline bool controllerHasNotchedHandles(const controller_state_t& frame) {
#ifdef ENABLE_INPUT_PSX
  return frame.connected && std::strcmp(frame.controller_type_name, "Densha de Go") == 0;
#else
  (void)frame;
  return false;
#endif
}
