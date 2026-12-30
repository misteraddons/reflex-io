#include "daptor_d9.h"

#include <stddef.h>

namespace {

constexpr uint16_t kVid = 0x04D8;
constexpr uint16_t kPid = 0xF6EB;
// The maker's alternate "2600=daptor" firmware, for non-2600 controllers.
constexpr uint16_t kAlternatePid = 0xEDD9;
constexpr uint8_t kIdByte = 4;
constexpr uint8_t kIdUnset = 0xFF;

constexpr uint16_t kUsageX = 0x30;
constexpr uint16_t kUsageY = 0x31;
constexpr uint16_t kUsageZ = 0x32;
constexpr uint16_t kUsageRx = 0x33;
constexpr uint16_t kUsageRy = 0x34;
constexpr uint16_t kUsageRz = 0x35;

enum Movement : uint8_t {
  kDpad,        // X/Y is a digital stick
  kDpadKnob,    // the same, with a paddle knob on Rz
  kStick,       // X/Y is analog
  kKeypad,      // X/Y on the left stick, keypad 2/4/6/8 on the D-pad
  kTwinSticks,  // X/Y and Rx/Ry
};

constexpr uint8_t kButtonCount = 12;

struct Controller {
  uint16_t identity;
  uint8_t movement;
  // D9 button, counted from 1, for A, B, X, Y, L1, R1, L2, R2, L3, R3, Start,
  // Select. 0 leaves it unassigned.
  uint8_t buttons[kButtonCount];
  // The "USB " prefix also selects the generic pad drawing on the OLED.
  const char* name;
};

constexpr uint16_t id(uint8_t value) {
  return HID_DAPTOR_D9_CONTROLLER | value;
}

// Face buttons follow the firmware's existing decoders for the same pads:
// NES and SNES by position, Genesis C and Z on R1 and L1, and the
// ColecoVision and Intellivision keypad layout from Classic2USB. The D9's own
// "hold A+B to swap" setting (17, 19) only renumbers its buttons, so both
// numberings give the same result here.
constexpr Controller kControllers[] = {
    {id(0x00), kDpad, {1, 2}, "USB Atari 2600"},
    {HID_DAPTOR_D9_PADDLES, kStick, {1, 2}, "USB 2600 Paddle"},
    {id(0x02), kKeypad, {1, 2, 3, 0, 9, 11, 15, 17, 13, 19, 20, 18},
     "USB INTV"},
    {id(0x03), kKeypad, {1, 2, 3, 4, 9, 11, 15, 17, 13, 19, 20, 18},
     "USB Coleco"},
    {id(0x04), kKeypad, {1, 2, 3, 0, 9, 11, 15, 17, 13, 19, 20, 18},
     "USB INTV FB"},
    {id(0x05), kKeypad, {1, 2, 0, 0, 9, 11, 15, 17, 13, 19, 20, 18},
     "USB Coleco FB"},
    {id(0x06), kDpad, {1, 2, 5, 6, 7, 3, 0, 0, 0, 0, 4, 8}, "USB Genesis"},
    // A 2600 joystick sensed with its fire button also reports this ID.
    {id(0x07), kDpad, {1, 2}, "USB SMS/2600"},
    {id(0x08), kDpad, {1, 2, 0, 0, 3, 4}, "USB Channel F"},
    {id(0x0A), kDpad, {1, 2}, "USB Atari 7800"},
    {id(0x0B), kDpad, {1}, "USB TI-99"},
    {id(0x0C), kDpad, {1}, "USB Odyssey 2"},
    {id(0x0E), kDpadKnob, {1}, "USB Astrocade"},
    {id(0x0F), kDpad, {1, 2, 0, 0, 0, 0, 0, 0, 0, 0, 4, 3}, "USB Flashback 1"},
    {id(0x10), kDpad, {1, 3, 4}, "USB BoosterGrip"},
    {id(0x11), kDpad, {1, 2}, "USB MSX"},
    {id(0x12), kDpadKnob, {1}, "USB Atari 2800"},
    {id(0x13), kDpad, {1, 2, 3, 0, 5, 6, 0, 0, 0, 0, 8, 7}, "USB 3DO"},
    {id(0x14), kDpad, {1, 2, 3, 4, 5, 6, 0, 0, 0, 0, 8}, "USB CD32"},
    {id(0x15), kDpad, {1, 2, 0, 0, 3, 4, 0, 0, 0, 0, 8, 7}, "USB FM Towns"},
    {id(0x16), kDpad, {2, 1, 0, 0, 0, 0, 0, 0, 0, 0, 8, 7}, "USB NES"},
    {id(0x17), kDpad, {1, 2, 0, 0, 0, 0, 0, 0, 0, 0, 8, 7}, "USB NES"},
    {id(0x18), kDpad, {2, 1, 4, 3, 5, 6, 0, 0, 0, 0, 8, 7}, "USB SNES"},
    {id(0x19), kDpad, {1, 2, 3, 4, 5, 6, 0, 0, 0, 0, 8, 7}, "USB SNES"},
    {id(0x1A), kDpad, {1, 2, 3, 0, 5, 6, 0, 0, 0, 0, 8, 7}, "USB 3DO"},
    {id(0x1B), kStick, {1, 2}, "USB C64 Paddle"},
    {id(0x1C), kKeypad, {4, 2, 3, 6, 9, 11, 15, 17, 13, 19, 7, 1},
     "USB CX85"},
    {id(0x1D), kDpad, {1, 0, 0, 0, 8, 7, 0, 0, 0, 0, 6, 5}, "USB Flashback 9"},
    {id(0x1E), kDpad, {1}, "USB ZX Spectrum"},
    {id(0x1F), kDpad, {1}, "USB QuadTari"},
    {id(0x20), kKeypad, {0, 0, 0, 0, 1, 3, 7, 9, 5, 11, 12, 10},
     "USB 2600 Keypad"},
    {id(0x21), kDpad, {1, 2}, "USB Annihilator"},
    {id(0x22), kTwinSticks, {1, 2}, "USB XPD-1LR"},
    // Modes picked by the adapter's switches. The mice and trackballs send
    // their motion on the mouse interface, which is not a controller here.
    {id(0x65), kDpad, {1, 2}, "USB Amiga Mouse"},
    {id(0x66), kDpad, {1, 2}, "USB ST Mouse"},
    {id(0x67), kDpad, {1, 2}, "USB Trak-Ball"},
    {id(0x68), kStick, {1}, "USB SMS Paddle"},
    {id(0x69), kDpad, {1, 2}, "USB Sports Pad"},
    {id(0x6A), kDpad, {1, 2}, "USB Sports Pad"},
};

const Controller* findController(const HidMappingProfileKey& key) {
  if (key.vid != kVid || (key.pid != kPid && key.pid != kAlternatePid) ||
      key.identity_crc16 == 0) {
    return nullptr;
  }
  for (const Controller& controller : kControllers) {
    if (controller.identity == key.identity_crc16) return &controller;
  }
  return nullptr;
}

uint8_t findField(const HidDecodedField* fields, uint8_t count, uint16_t page,
                  uint16_t usage) {
  for (uint8_t index = 0; index < count; ++index) {
    if (fields[index].usage_page == page && fields[index].usage == usage) {
      return index;
    }
  }
  return HID_MAPPING_SOURCE_NONE;
}

uint8_t buttonSource(const HidDescriptorLayout& layout, uint8_t button) {
  return button == 0 ? HID_MAPPING_SOURCE_NONE
                     : findField(layout.buttons, layout.button_count, 0x09,
                                 button);
}

void setAxis(const HidDescriptorLayout& layout, uint8_t destination,
             uint16_t usage, HidMappingProfile& profile) {
  // The 2019 firmware has no Rx or Ry; that stick then stays unassigned.
  const uint8_t source =
      findField(layout.axes, layout.axis_count, 0x01, usage);
  if (source == HID_MAPPING_SOURCE_NONE) return;
  const HidDecodedField& field = layout.axes[source];
  profile.axis_source[destination] = source;
  // Every D9 axis rests at 512 of 0..1023.
  profile.axis_center[destination] = static_cast<uint16_t>(
      (field.logical_min + field.logical_max + 1) / 2);
}

// The 2600 joystick only ever reports these: 1 and 1023 are the ends, 512 is
// the center and 767 is two opposite directions at once.
bool isSwitchPosition(uint16_t value) {
  return value == 1 || value == 512 || value == 767 || value == 1023;
}

}  // namespace

bool hidIsDaptorD9(uint16_t vid, uint16_t pid,
                   const HidDescriptorLayout& layout) {
  if (vid != kVid || (pid != kPid && pid != kAlternatePid) || !layout.valid ||
      layout.has_report_ids) {
    return false;
  }
  const uint8_t source =
      findField(layout.axes, layout.axis_count, 0x01, kUsageZ);
  return source != HID_MAPPING_SOURCE_NONE &&
         layout.axes[source].bit_offset == kIdByte * 8 &&
         layout.axes[source].bit_size == 8;
}

uint16_t hidDaptorD9Identity(const uint8_t* report, uint16_t length,
                             uint16_t current) {
  if (report == nullptr || length <= kIdByte) return current;
  if (current == 0) {
    if (report[kIdByte] == kIdUnset) return 0;
    // The adapter picks its controller before USB starts and keeps it.
    current = id(report[kIdByte]);
  }
  if (current != id(0x00) && current != HID_DAPTOR_D9_PADDLES) return current;
  const uint16_t x = static_cast<uint16_t>(report[0] | (report[1] << 8));
  const uint16_t y = static_cast<uint16_t>(report[2] | (report[3] << 8));
  if (x == 512 && y == 512) return id(0x00);
  if (!isSwitchPosition(x) || !isSwitchPosition(y)) {
    return HID_DAPTOR_D9_PADDLES;
  }
  return current;
}

bool hidBuildDaptorD9Profile(const HidDescriptorLayout& layout,
                             const HidMappingProfileKey& key,
                             HidMappingProfile& profile) {
  const Controller* controller = findController(key);
  if (controller == nullptr) return false;

  hidMappingProfileInitialize(profile, key);
  for (uint8_t destination = 0; destination < kButtonCount; ++destination) {
    profile.button_source[destination] =
        buttonSource(layout, controller->buttons[destination]);
  }
  profile.layout = HID_MAPPING_LAYOUT_FOUR_FACE;
  if (controller->buttons[4] != 0) {
    profile.layout |= HID_MAPPING_LAYOUT_HAS_SHOULDERS;
  }
  if (controller->buttons[6] != 0) {
    profile.layout |= HID_MAPPING_LAYOUT_TRIGGER_DIGITAL;
  }
  profile.flags = HID_MAPPING_PROFILE_VALID |
                  HID_MAPPING_PROFILE_LAYOUT_CLASSIFIED;

  if (controller->movement == kDpad || controller->movement == kDpadKnob) {
    const uint8_t x = findField(layout.axes, layout.axis_count, 0x01, kUsageX);
    const uint8_t y = findField(layout.axes, layout.axis_count, 0x01, kUsageY);
    hidMappingProfileSetAxisDpadSource(profile, 0, y, false);  // Up
    hidMappingProfileSetAxisDpadSource(profile, 1, y, true);   // Down
    hidMappingProfileSetAxisDpadSource(profile, 2, x, true);   // Right
    hidMappingProfileSetAxisDpadSource(profile, 3, x, false);  // Left
  } else {
    setAxis(layout, 0, kUsageX, profile);
    setAxis(layout, 1, kUsageY, profile);
  }
  if (controller->movement == kDpadKnob) {
    setAxis(layout, 2, kUsageRz, profile);
  } else if (controller->movement == kTwinSticks) {
    setAxis(layout, 2, kUsageRx, profile);
    setAxis(layout, 3, kUsageRy, profile);
    profile.layout = HID_MAPPING_LAYOUT_DUAL_JOYSTICK;
  } else if (controller->movement == kKeypad) {
    // L1 holds the 1 key, and the digits follow it in order.
    const uint8_t one = controller->buttons[4];
    hidMappingProfileSetButtonDpadSource(
        profile, 0, buttonSource(layout, one + 1));  // 2
    hidMappingProfileSetButtonDpadSource(
        profile, 1, buttonSource(layout, one + 7));  // 8
    hidMappingProfileSetButtonDpadSource(
        profile, 2, buttonSource(layout, one + 5));  // 6
    hidMappingProfileSetButtonDpadSource(
        profile, 3, buttonSource(layout, one + 3));  // 4
  }
  return true;
}

const char* hidDaptorD9ControllerName(const HidMappingProfileKey& key) {
  const Controller* controller = findController(key);
  return controller != nullptr ? controller->name : nullptr;
}
