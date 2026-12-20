#pragma once
#include "../input/shared/input_button_bits.h"

namespace modern_hotkey {
enum class Family : uint8_t { Unknown, Xbox360, XboxOne, XboxClassic, Ps3, Ps4, Ps5,
                              Switch, Nso, Wii, WiiU };
struct Capabilities { uint32_t known; uint32_t present; };
constexpr uint32_t dpad = INPUT_PAD_U | INPUT_PAD_D | INPUT_PAD_L | INPUT_PAD_R;
constexpr uint32_t basic = dpad | INPUT_START;
constexpr uint32_t clicks = INPUT_L3 | INPUT_R3;
constexpr uint32_t extras = clicks | INPUT_HOME | INPUT_CAPTURE;

// A protocol's actual controls, never the last sample's pressed bits. Unknown
// extras stay unknown: automatic shortcuts must not guess a missing button.
inline Capabilities nativeCapabilities(Family family) {
  Capabilities c{basic, basic};
  switch (family) {
    case Family::Ps4: case Family::Ps5: case Family::Switch:
      c.known |= extras; c.present |= extras; break;
    case Family::Xbox360: case Family::Ps3: case Family::WiiU:
      c.known |= extras; c.present |= clicks | INPUT_HOME; break;
    case Family::XboxClassic:
      c.known |= extras; c.present |= clicks; break;
    case Family::XboxOne:
      // Xbox One and Series share the native protocol. Capture/Share is not
      // guaranteed by that family identity, so require an explicit preference.
      c.known |= clicks | INPUT_HOME; c.present |= clicks | INPUT_HOME; break;
    case Family::Nso:
      c.known |= extras; c.present |= INPUT_HOME | INPUT_CAPTURE; break;
    case Family::Wii:
      // Wii extensions can add sticks/clicks: don't infer their absence.
      c.known |= INPUT_HOME | INPUT_CAPTURE; c.present |= INPUT_HOME; break;
    case Family::Unknown: break;
  }
  return c;
}
} // namespace modern_hotkey
