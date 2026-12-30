#include <string.h>

#include "../../core/controller_frame_state.h"
#include "out_xinput.h"
#include "output_xinput_profile.h"

uint8_t xinput_subtype_for_controller_type(const char* type) {
  if (type && type[0] != '\0') {
    // Wheels/steering controllers
    if (strstr(type, "JogCon") || strstr(type, "neGcon") || strstr(type, "Wheel")) {
      return XINPUT_SUBTYPE_WHEEL;
    }
    // Dance pads
    if (strstr(type, "Dance")) {
      return XINPUT_SUBTYPE_DANCEPAD;
    }
    // Guitar controllers
    if (strstr(type, "Guitar")) {
      return XINPUT_SUBTYPE_GUITAR;
    }
    // Drum kits
    if (strstr(type, "Drums")) {
      return XINPUT_SUBTYPE_DRUMKIT;
    }
    // Arcade pads (Pop'n Music, etc.)
    if (strstr(type, "Pop")) {
      return XINPUT_SUBTYPE_ARCADEPAD;
    }
    // Flight sticks
    if (strstr(type, "Flight")) {
      return XINPUT_SUBTYPE_FLIGHTSTICK;
    }
  }
  return XINPUT_SUBTYPE_GAMEPAD;
}

// The descriptor advertises port 0's controller; the mappers use each
// frame's own (xinput_subtype_for_controller_type).
uint8_t determine_xinput_subtype() {
  return xinput_subtype_for_controller_type(controllerFrameConst(0).controller_type_name);
}
