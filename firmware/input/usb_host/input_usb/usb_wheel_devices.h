#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

struct KnownUsbWheelEntry {
  uint16_t vid;
  uint16_t pid;
  const char* display_name;
};

constexpr KnownUsbWheelEntry kKnownUsbWheels[] = {
    // Logitech Driving Force / MOMO / G-series racing wheels
    {0x046D, 0xC294, "Logi Wheel"},
    {0x046D, 0xC295, "MOMO Wheel"},
    {0x046D, 0xC298, "Logi DFP"},
    {0x046D, 0xC299, "Logi G25"},
    {0x046D, 0xC29A, "Logi DFGT"},
    {0x046D, 0xC29B, "Logi G27"},
    {0x046D, 0xC24F, "Logi G29"},
    {0x046D, 0xC260, "Logi G29"},
    {0x046D, 0xC261, "Logi G920"},
    {0x046D, 0xC262, "Logi G920"},
    {0x046D, 0xC266, "Logi G923"},
    {0x046D, 0xC267, "Logi G923"},
    {0x046D, 0xC26D, "Logi G923"},
    {0x046D, 0xC26E, "Logi G923"},
    {0x046D, 0xCA03, "MOMO Wheel"},
    // Thrustmaster FFB / T-series racing wheels
    {0x044F, 0xB65D, "TM Wheel"},
    {0x044F, 0xB669, "TM TX"},
    {0x044F, 0xB66E, "TM T300"},
    {0x044F, 0xB66F, "TM T300"},
    {0x044F, 0xB677, "TM T150"},
    {0x044F, 0xB67F, "TM TMX"},
    {0x044F, 0xB696, "TM T248"},
    // HORI racing wheels
    {0x0F0D, 0x00C5, "Hori Apex"},
    {0x0F0D, 0x00F6, "Hori Wheel"},
    {0x0F0D, 0x011C, "Hori DLX"},
    {0x0F0D, 0x013E, "Hori DLX"},
    // Microsoft Xbox 360 Wireless Racing Wheel
    {0x045E, 0x02A9, "X360 Wheel"},
    // Fanatec wheel bases
    {0x0EB7, 0x0001, "Fanatec"},
    {0x0EB7, 0x0004, "Fanatec"},
    {0x0EB7, 0x0005, "Fanatec"},
    {0x0EB7, 0x0006, "Fanatec"},
    {0x0EB7, 0x0007, "Fanatec"},
    {0x0EB7, 0x0011, "Fanatec"},
    {0x0EB7, 0x0020, "Fanatec"},
    {0x0EB7, 0x0E03, "Fanatec"},
    {0x0EB7, 0x6204, "Fanatec"},
    // Moza wheel bases
    {0x346E, 0x0002, "Moza Wheel"},
    {0x346E, 0x0004, "Moza Wheel"},
    {0x346E, 0x0005, "Moza Wheel"},
    {0x346E, 0x0006, "Moza Wheel"},
};

inline const char* usbWheelKnownDisplayName(uint16_t vid, uint16_t pid) {
  for (size_t i = 0; i < sizeof(kKnownUsbWheels) / sizeof(kKnownUsbWheels[0]); ++i) {
    if (kKnownUsbWheels[i].vid == vid && kKnownUsbWheels[i].pid == pid) {
      return kKnownUsbWheels[i].display_name;
    }
  }
  return nullptr;
}

inline bool usbIsKnownWheelVidPid(uint16_t vid, uint16_t pid) {
  return usbWheelKnownDisplayName(vid, pid) != nullptr;
}

// Logitech and Thrustmaster Generic Desktop wheel descriptors report released
// gas/brake pedals at logical_max and full pedal travel at logical_min.
inline bool usbWheelPedalsDefaultInverted(uint16_t vid, uint16_t pid) {
  return usbIsKnownWheelVidPid(vid, pid) &&
         (vid == 0x046D || vid == 0x044F);
}

inline bool controllerTypeNameIsUsbWheel(const char* name) {
  if (name == nullptr || name[0] == '\0') return false;
  if (strcmp(name, "USB Wheel") == 0 || strcmp(name, "XInput Whl") == 0) {
    return true;
  }
  for (size_t i = 0; i < sizeof(kKnownUsbWheels) / sizeof(kKnownUsbWheels[0]); ++i) {
    if (strcmp(name, kKnownUsbWheels[i].display_name) == 0) {
      return true;
    }
  }
  return false;
}
