#include "generic_hid_quirks.h"

#include <string.h>

namespace {

struct DeviceQuirk {
  uint16_t vid;
  uint16_t pid;
  uint16_t flags;
};

// These are independently implemented behavioral compatibility rules. The
// device identities and behavior were cross-checked against Linux HID, but no
// GPL implementation code is included here.
constexpr DeviceQuirk kDeviceQuirks[] = {
    // Descriptor corrections.
    {0x0755, 0x2626, GENERIC_HID_QUIRK_AUREAL_DESCRIPTOR},
    {0x06A3, 0x0621, GENERIC_HID_QUIRK_SAITEK_PS1000_DESCRIPTOR},

    // Legacy pads whose X/Y descriptors do not describe their 0..255 data.
    {0x06D6, 0x0025, GENERIC_HID_QUIRK_BADPAD_XY},
    {0x06D6, 0x0026, GENERIC_HID_QUIRK_BADPAD_XY},
    {0x0433, 0x1101, GENERIC_HID_QUIRK_BADPAD_XY},
    {0x05FE, 0x0014, GENERIC_HID_QUIRK_BADPAD_XY},
    {0x078B, 0x0010, GENERIC_HID_QUIRK_BADPAD_XY},
    {0x078B, 0x0020, GENERIC_HID_QUIRK_BADPAD_XY},
    {0x078B, 0x0030, GENERIC_HID_QUIRK_BADPAD_XY},
    {0x08B7, 0x0001, GENERIC_HID_QUIRK_BADPAD_XY},
    {0x073E, 0x0301, GENERIC_HID_QUIRK_BADPAD_XY},
    {0x06A3, 0xFF17, GENERIC_HID_QUIRK_BADPAD_XY},
    {0x0663, 0x0103, GENERIC_HID_QUIRK_BADPAD_XY},

    // Controllers whose repeated HID usages represent distinct controls.
    {0x0079, 0x0006,
     GENERIC_HID_QUIRK_INCREMENT_DUPLICATE_BUTTONS |
         GENERIC_HID_QUIRK_INCREMENT_DUPLICATE_AXES},
    {0x0079, 0x0011, GENERIC_HID_QUIRK_INCREMENT_DUPLICATE_AXES},
    {0x27F8, 0x0BBE, GENERIC_HID_QUIRK_INCREMENT_DUPLICATE_BUTTONS},
    {0x27F8, 0x0BBF, GENERIC_HID_QUIRK_INCREMENT_DUPLICATE_BUTTONS},
    {0xF000, 0x0003, GENERIC_HID_QUIRK_INCREMENT_DUPLICATE_BUTTONS},
    {0xF000, 0x00F1, GENERIC_HID_QUIRK_INCREMENT_DUPLICATE_BUTTONS},
    {0x06A3, 0x075C, GENERIC_HID_QUIRK_INCREMENT_DUPLICATE_BUTTONS},
    {0x06A3, 0x0255, GENERIC_HID_QUIRK_INCREMENT_DUPLICATE_BUTTONS},
    {0x06A3, 0x0762, GENERIC_HID_QUIRK_INCREMENT_DUPLICATE_BUTTONS},
    {0x06A3, 0x0B6A, GENERIC_HID_QUIRK_INCREMENT_DUPLICATE_BUTTONS},

    // 2600-daptor-d9 carries its auto-detected controller ID in the 8-bit Z
    // axis (Usage 0x32), which otherwise shifts Rx/Ry onto the wrong stick.
    {0x04D8, 0xF6EB, GENERIC_HID_QUIRK_SKIP_USAGE_Z},
    // The same adapter on the maker's alternate "2600=daptor" firmware.
    {0x04D8, 0xEDD9, GENERIC_HID_QUIRK_SKIP_USAGE_Z},
};

uint8_t buttonNamespace(const HidDecodedField& field) {
  switch (field.application) {
    case 0x00010001:  // Pointer
    case 0x00010002:  // Mouse
      return 1;
    case 0x00010004:  // Joystick
      return 2;
    case 0x00010005:  // Game Pad
      return 3;
    default:
      break;
  }
  switch (field.physical) {
    case 0x00010001:
    case 0x00010002:
      return 1;
    case 0x00010004:
      return 2;
    case 0x00010005:
      return 3;
    default:
      return 0;
  }
}

bool sameFieldNamespace(const HidDecodedField& left,
                        const HidDecodedField& right) {
  return left.report_id == right.report_id &&
         left.usage_page == right.usage_page &&
         (left.usage_page != 0x09 ||
          buttonNamespace(left) == buttonNamespace(right));
}

bool priorFieldUses(const HidDecodedField* fields, uint8_t count,
                    const HidDecodedField& field, uint16_t usage) {
  for (uint8_t index = 0; index < count; ++index) {
    if (sameFieldNamespace(fields[index], field) &&
        fields[index].usage == usage) {
      return true;
    }
  }
  return false;
}

void incrementDuplicateButtons(HidDescriptorLayout& layout) {
  for (uint8_t index = 0; index < layout.button_count; ++index) {
    HidDecodedField& field = layout.buttons[index];
    if (field.usage_page != 0x09 || field.usage == 0) continue;
    uint16_t candidate = field.usage;
    while (candidate != 0xFFFF &&
           priorFieldUses(layout.buttons, index, field, candidate)) {
      ++candidate;
    }
    field.usage = candidate;
  }
}

void incrementDuplicateAxes(HidDescriptorLayout& layout) {
  for (uint8_t index = 0; index < layout.axis_count; ++index) {
    HidDecodedField& field = layout.axes[index];
    if (field.usage_page != 0x01 || field.usage < 0x30 ||
        field.usage > 0x38) {
      continue;
    }
    uint16_t candidate = field.usage;
    while (candidate <= 0x38 &&
           priorFieldUses(layout.axes, index, field, candidate)) {
      ++candidate;
    }
    if (candidate <= 0x38) field.usage = candidate;
  }
}

}  // namespace

GenericHidQuirkContext genericHidQuirkContext(
    uint16_t vid, uint16_t pid, uint16_t bcdDevice,
    uint8_t interfaceNumber) {
  GenericHidQuirkContext context{};
  context.vid = vid;
  context.pid = pid;
  context.bcd_device = bcdDevice;
  context.interface_number = interfaceNumber;
  for (const DeviceQuirk& quirk : kDeviceQuirks) {
    if (quirk.vid == vid && quirk.pid == pid) {
      context.flags |= quirk.flags;
    }
  }
  return context;
}

bool genericHidApplyDescriptorFixup(
    const GenericHidQuirkContext& context, const uint8_t* source,
    uint16_t length, uint8_t* destination, uint16_t capacity) {
  if (!source || !destination || length == 0 || length > capacity) {
    return false;
  }

  if ((context.flags & GENERIC_HID_QUIRK_AUREAL_DESCRIPTOR) != 0 &&
      length >= 54 && source[52] == 0x25 && source[53] == 0x01) {
    memcpy(destination, source, length);
    destination[53] = 0x65;
    return true;
  }

  if ((context.flags & GENERIC_HID_QUIRK_SAITEK_PS1000_DESCRIPTOR) != 0 &&
      length == 137 && source[20] == 0x09 && source[21] == 0x33 &&
      source[94] == 0x81 && source[95] == 0x03 &&
      source[110] == 0x81 && source[111] == 0x03) {
    memcpy(destination, source, length);
    destination[20] = 0x15;
    destination[21] = 0x00;
    destination[95] = 0x02;
    destination[111] = 0x02;
    return true;
  }

  return false;
}

void genericHidApplyLayoutQuirks(
    const GenericHidQuirkContext& context, HidDescriptorLayout& layout) {
  if ((context.flags & GENERIC_HID_QUIRK_BADPAD_XY) != 0) {
    for (uint8_t index = 0; index < layout.axis_count; ++index) {
      HidDecodedField& field = layout.axes[index];
      if (field.usage_page == 0x01 &&
          (field.usage == 0x30 || field.usage == 0x31)) {
        field.logical_min = 0;
        field.logical_max = 255;
      }
    }
  }
  if ((context.flags & GENERIC_HID_QUIRK_INCREMENT_DUPLICATE_BUTTONS) != 0) {
    incrementDuplicateButtons(layout);
  }
  if ((context.flags & GENERIC_HID_QUIRK_INCREMENT_DUPLICATE_AXES) != 0) {
    incrementDuplicateAxes(layout);
  }
  if ((context.flags & GENERIC_HID_QUIRK_SKIP_USAGE_Z) != 0) {
    uint8_t writeIndex = 0;
    for (uint8_t index = 0; index < layout.axis_count; ++index) {
      const HidDecodedField& field = layout.axes[index];
      if (field.usage_page == 0x01 && field.usage == 0x32) {
        continue;
      }
      if (writeIndex != index) {
        layout.axes[writeIndex] = field;
      }
      ++writeIndex;
    }
    layout.axis_count = writeIndex;
  }
}

void genericHidApplyDecodedStateQuirks(
    const GenericHidQuirkContext& context,
    const HidDescriptorLayout& layout, HidDecodedState& state) {
  if ((context.flags & GENERIC_HID_QUIRK_BADPAD_XY) == 0) return;
  for (uint8_t index = 0; index < layout.axis_count; ++index) {
    if ((state.axis_valid_mask & (1u << index)) == 0) continue;
    const HidDecodedField& field = layout.axes[index];
    if (field.usage_page != 0x01 ||
        (field.usage != 0x30 && field.usage != 0x31)) {
      continue;
    }
    if (state.axes[index] < 0) state.axes[index] = 0;
    if (state.axes[index] > 255) state.axes[index] = 255;
  }
}
