#pragma once

#include "hid_descriptor_decoder.h"

// 2600-daptor D9: one USB adapter for about 30 kinds of 9-pin controllers.
// Byte 4 of every joystick report names the attached controller; nothing else
// over USB does. That ID goes into HidMappingProfileKey::identity_crc16, so
// each controller gets its own built-in map and its own saved map.
// Evidence for every ID and button: docs/internal/2600-daptor-d9.md.

// 0 means "not known yet". Otherwise the low byte is the reported ID.
constexpr uint16_t HID_DAPTOR_D9_CONTROLLER = 0x0100;
// ID 0 covers the Atari 2600 joystick and paddles, which can be swapped
// without replugging the adapter. Paddles get an identity of their own.
constexpr uint16_t HID_DAPTOR_D9_PADDLES = 0x0200;

// Call with the parsed layout before genericHidApplyLayoutQuirks() drops the
// ID byte from the axes.
bool hidIsDaptorD9(uint16_t vid, uint16_t pid,
                   const HidDescriptorLayout& layout);
// Identity after this report. Returns `current` when the report changes
// nothing.
uint16_t hidDaptorD9Identity(const uint8_t* report, uint16_t length,
                             uint16_t current);
// False, leaving profile untouched, when key is not a known D9 controller.
bool hidBuildDaptorD9Profile(const HidDescriptorLayout& layout,
                             const HidMappingProfileKey& key,
                             HidMappingProfile& profile);
// At most 15 characters. nullptr when key is not a known D9 controller.
const char* hidDaptorD9ControllerName(const HidMappingProfileKey& key);
