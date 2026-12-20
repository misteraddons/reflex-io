#pragma once

#include <stdint.h>
#include <cstring>

#include "../core/device_mode.h"
#include "../input/shared/input_button_bits.h"

// Mixed ports report one DualShock 2 identity (bcdDevice 0x0147; owner,
// 2026-12-09). Each family's buttons move to the DualShock position whose
// MiSTer GameControllerDB row gives them the function the family's own row
// gives them, so the table applies after the port's remaps and Name/Position
// choice. Bits a family does not list stay where they are. Neutral bits are
// already in DualShock order: Cross 0, Circle 1, Square 2, Triangle 3, L1 4,
// R1 5, L2 6, R2 7, L3 8, R3 9, Start 10, Select 11, PS 12, Touchpad 13.
// Table and per-core comparison: docs/internal/classic2usb/mixed-dualshock-placement.md.

// out_usb.h reaches this header inside an extern "C" block.
extern "C++" {
namespace mixed_dualshock {

struct Move {
  uint8_t from;
  uint8_t to;
};

struct Placement {
  const Move* moves;
  uint8_t count;
  // GameCube and Dreamcast analog L/R press L1/R1 at half travel, as their PSX
  // and SNES rows read them: most cores use only L and R.
  bool halfPressShoulders;
};

constexpr uint8_t kSlots = 14;
constexpr Move kNes[] = {{1, 2}};                                         // B -> Square
constexpr Move kVirtualBoy[] = {{6, 0}, {7, 1}, {0, 6}, {1, 7}};          // right pad on the face
constexpr Move kN64CButtons[] = {{8, 0}, {9, 1}, {3, 2}, {2, 3},          // C diamond on the face
                                 {1, 6}, {0, 7}, {6, 11}};                // B L2, A R2, Z Select
constexpr Move kN64CStick[] = {{6, 11}};                                  // Z Select
constexpr Move kGameCube[] = {{0, 1}, {1, 0}, {2, 3}, {3, 2}, {5, 11}};  // by position, Z Select
constexpr Move kMegaDrive[] = {{1, 0}, {5, 1}, {3, 2}, {4, 3},           // B C Y Z on the face
                               {0, 4}, {2, 5}, {7, 11}};                  // A L1, X R1, Mode Select
constexpr Move kSaturn[] = {{0, 1}, {1, 0}, {2, 3}, {3, 2}};              // B Cross, A Circle
constexpr Move kThreeDo[] = {{0, 1}, {1, 0}, {2, 3}};                     // B Cross, A Circle, C Triangle
constexpr Move kJaguar[] = {{1, 2}, {2, 1}};                              // C Circle, A Square
constexpr Move kDreamcast[] = {{4, 8}, {5, 9}};                           // Z L3, C R3
constexpr Move kSms[] = {{0, 2}, {1, 0}};                                 // 1 Square, 2 Cross
constexpr Move kDriving[] = {{0, 1}};                                     // Fire Circle

template <uint8_t N>
constexpr Placement placement(const Move (&moves)[N], bool halfPress = false) {
  return Placement{moves, N, halfPress};
}

// n64CButtons is false when the port sends its C buttons as the right stick.
inline Placement placementFor(DeviceEnum family, bool n64CButtons) {
  switch (family) {
#ifdef ENABLE_INPUT_NES
    case RZORD_NES: return placement(kNes);
#endif
#ifdef ENABLE_INPUT_VBOY
    case RZORD_VBOY: return placement(kVirtualBoy);
#endif
#ifdef ENABLE_INPUT_N64
    case RZORD_N64: return n64CButtons ? placement(kN64CButtons) : placement(kN64CStick);
#endif
#ifdef ENABLE_INPUT_GAMECUBE
    case RZORD_GAMECUBE: return placement(kGameCube, true);
#endif
#ifdef ENABLE_INPUT_MEGADRIVE
    case RZORD_MEGADRIVE: return placement(kMegaDrive);
#endif
#ifdef ENABLE_INPUT_SATURN
    case RZORD_SATURN: return placement(kSaturn);
#endif
#ifdef ENABLE_INPUT_3DO
    case RZORD_3DO: return placement(kThreeDo);
#endif
#ifdef ENABLE_INPUT_JAGUAR
    case RZORD_JAGUAR: return placement(kJaguar);
#endif
#ifdef ENABLE_INPUT_DREAMCAST
    case RZORD_DREAMCAST: return placement(kDreamcast, true);
#endif
#ifdef ENABLE_INPUT_SMS
    case RZORD_SMS: return placement(kSms);
#endif
#ifdef ENABLE_INPUT_DRIVING
    case RZORD_DRIVING: return placement(kDriving);
#endif
    default: return Placement{nullptr, 0, false};
  }
}

// A console mouse or keyboard keeps its buttons: they are not pad positions.
inline bool appliesToController(const char* typeName) {
  const size_t length = std::strlen(typeName);
  const auto endsWith = [&](const char* suffix) {
    const size_t n = std::strlen(suffix);
    return length >= n && std::strcmp(typeName + length - n, suffix) == 0;
  };
  return !endsWith("Mouse") && !endsWith("Keyboard");
}

// The DualShock slot a family's neutral slot reaches, for labels.
inline uint8_t placedSlot(DeviceEnum family, bool n64CButtons, uint8_t slot) {
  const Placement p = placementFor(family, n64CButtons);
  for (uint8_t i = 0; i < p.count; ++i) {
    if (p.moves[i].from == slot) return p.moves[i].to;
  }
  return slot;
}

inline uint32_t placeButtons(DeviceEnum family, bool n64CButtons, uint32_t buttons,
                             uint8_t analogL2, uint8_t analogR2, uint8_t halfPressThreshold) {
  const Placement p = placementFor(family, n64CButtons);
  uint32_t moved = 0;
  uint32_t placed = 0;
  for (uint8_t i = 0; i < p.count; ++i) {
    const uint32_t from = 1UL << p.moves[i].from;
    moved |= from;
    if (buttons & from) placed |= 1UL << p.moves[i].to;
  }
  placed |= buttons & ~moved;
  if (p.halfPressShoulders) {
    // L2/R2 carry the threshold press in Digital and Analog+Digital; Analog
    // filters them, and Digital zeroes the levels, so read both.
    if ((buttons & INPUT_L2) || analogL2 > halfPressThreshold) placed |= INPUT_L1;
    if ((buttons & INPUT_R2) || analogR2 > halfPressThreshold) placed |= INPUT_R1;
  }
  return placed;
}

}  // namespace mixed_dualshock
}  // extern "C++"
