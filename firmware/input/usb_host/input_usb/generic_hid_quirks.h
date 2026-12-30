#pragma once

#include <stdint.h>

#include "hid_descriptor_decoder.h"

constexpr uint16_t GENERIC_HID_QUIRK_DESCRIPTOR_CAPACITY = 384;

enum GenericHidQuirkFlags : uint16_t {
  GENERIC_HID_QUIRK_NONE = 0,
  GENERIC_HID_QUIRK_AUREAL_DESCRIPTOR = 1u << 0,
  GENERIC_HID_QUIRK_SAITEK_PS1000_DESCRIPTOR = 1u << 1,
  GENERIC_HID_QUIRK_BADPAD_XY = 1u << 2,
  GENERIC_HID_QUIRK_INCREMENT_DUPLICATE_BUTTONS = 1u << 3,
  GENERIC_HID_QUIRK_INCREMENT_DUPLICATE_AXES = 1u << 4,
  GENERIC_HID_QUIRK_SKIP_USAGE_Z = 1u << 5,
};

struct GenericHidQuirkContext {
  uint16_t vid;
  uint16_t pid;
  uint16_t bcd_device;
  uint16_t flags;
  uint8_t interface_number;
};

GenericHidQuirkContext genericHidQuirkContext(
    uint16_t vid, uint16_t pid, uint16_t bcdDevice,
    uint8_t interfaceNumber);

// Copies and repairs a descriptor only when an exact device rule and its
// structural guards match. The caller must keep using source when false is
// returned.
bool genericHidApplyDescriptorFixup(
    const GenericHidQuirkContext& context, const uint8_t* source,
    uint16_t length, uint8_t* destination, uint16_t capacity);

// Linux-style input_mapping stage: correct logical domains and resolve the
// duplicate usages used by a small set of known controllers.
void genericHidApplyLayoutQuirks(
    const GenericHidQuirkContext& context, HidDescriptorLayout& layout);

// Linux-style raw_event stage after bit extraction. This currently bounds
// known BADPAD X/Y reports to the corrected logical domain.
void genericHidApplyDecodedStateQuirks(
    const GenericHidQuirkContext& context,
    const HidDescriptorLayout& layout, HidDecodedState& state);

