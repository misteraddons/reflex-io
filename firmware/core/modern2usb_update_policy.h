#pragma once

#include <stdint.h>

// Whether both Modern2USB updaters require a signed package (#50). Off by
// design for open-source firmware (owner, 2026-12-18): firmware updates are
// gated by physical access to the adapter (USB cable, BOOTSEL, or physically
// opening Web Config and entering the OLED session code). Unauthenticated
// LAN auto-recovery is disabled while signatures are off (adapt_portal_policy.h).
// Every integrity and safety check still applies (size, transfer checksum,
// product, layout, stage 3, version floor, health-confirmed rollback). Set to
// 1 with -DADAPT_MODERN2USB_UPDATE_SIGNATURES=1 only for signed-build tests.
#ifndef ADAPT_MODERN2USB_UPDATE_SIGNATURES
#define ADAPT_MODERN2USB_UPDATE_SIGNATURES 0
#endif

// What both Modern2USB updaters refuse whatever the signature (owner,
// 2026-11-11, #84). The floor is the oldest version the Wi-Fi portal and the
// USB-serial updater install; an older image needs BOOTSEL (RP2040) or the
// ESP32's UART. Raise it with a release that must never be undone over the
// air. Shared by the RP2040 and the ESP32 image, so both refuse the same
// versions.
namespace reflex_update_policy {

constexpr bool kRequireSignature = ADAPT_MODERN2USB_UPDATE_SIGNATURES != 0;

constexpr uint8_t kVersionFloorMajor = 1;
constexpr uint8_t kVersionFloorMinor = 0;
constexpr uint8_t kVersionFloorPatch = 0;

constexpr bool atLeastFloor(uint8_t major, uint8_t minor, uint8_t patch) {
  return major != kVersionFloorMajor   ? major > kVersionFloorMajor
         : minor != kVersionFloorMinor ? minor > kVersionFloorMinor
                                       : patch >= kVersionFloorPatch;
}

// Reads the leading major.minor.patch of "1.2.3", "v1.2.3", "1.2.3+g0123abcd"
// or "v1.0.0-89-g83ffe955" within capacity bytes. False when the text does not
// start that way or a part is above 255.
inline bool parseVersion(const char* text, uint32_t capacity, uint8_t* major,
                         uint8_t* minor, uint8_t* patch) {
  if (text == nullptr || major == nullptr || minor == nullptr ||
      patch == nullptr) {
    return false;
  }
  uint32_t index = 0;
  if (index < capacity && text[index] == 'v') ++index;
  uint8_t* parts[3] = {major, minor, patch};
  for (uint32_t part = 0; part < 3; ++part) {
    uint32_t value = 0;
    uint32_t digits = 0;
    while (index < capacity && text[index] >= '0' && text[index] <= '9') {
      value = value * 10u + static_cast<uint32_t>(text[index] - '0');
      if (value > 255u) return false;
      ++index;
      ++digits;
    }
    if (digits == 0) return false;
    *parts[part] = static_cast<uint8_t>(value);
    if (part < 2) {
      if (index >= capacity || text[index] != '.') return false;
      ++index;
    }
  }
  // The patch ends the version: end of text, or build or tag metadata.
  return index >= capacity || text[index] == '\0' || text[index] == '+' ||
         text[index] == '-';
}

}  // namespace reflex_update_policy
