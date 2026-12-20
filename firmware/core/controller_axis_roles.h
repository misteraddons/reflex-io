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

// A brake held at notch 1 can look like a small right-stick offset.
inline bool controllerHasNotchedHandles(const controller_state_t& frame) {
#ifdef ENABLE_INPUT_PSX
  return frame.connected && std::strcmp(frame.controller_type_name, "Densha de Go") == 0;
#else
  (void)frame;
  return false;
#endif
}
