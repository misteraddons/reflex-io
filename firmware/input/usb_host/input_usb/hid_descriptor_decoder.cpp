#if defined(ARDUINO)
#include "../../../product_config.h"
#endif

#include "hid_descriptor_decoder.h"

#include <string.h>

namespace {

constexpr uint16_t kUsagePageGenericDesktop = 0x01;
constexpr uint16_t kUsagePageSimulation = 0x02;
constexpr uint16_t kUsagePageButton = 0x09;
constexpr uint16_t kUsageHat = 0x39;
constexpr uint16_t kUsageStart = 0x3D;
constexpr uint16_t kUsageSelect = 0x3E;
constexpr uint8_t kCollectionPhysical = 0x00;
constexpr uint8_t kCollectionApplication = 0x01;

struct ParserGlobals {
  uint16_t usage_page;
  int32_t logical_min;
  // Both readings of the maximum: only the minimum tells which one is meant,
  // and a descriptor may give it later.
  int32_t logical_max_signed;
  int32_t logical_max_unsigned;
  uint16_t report_size;
  uint16_t report_count;
  uint8_t report_id;
};

struct ParserCollections {
  uint32_t application;
  uint32_t physical;
};

int32_t signedItemValue(const uint8_t* data, uint8_t size) {
  uint32_t value = 0;
  for (uint8_t i = 0; i < size; ++i) {
    value |= static_cast<uint32_t>(data[i]) << (i * 8);
  }
  if (size > 0 && size < 4 && (value & (1u << (size * 8 - 1)))) {
    value |= ~((1u << (size * 8)) - 1u);
  }
  return static_cast<int32_t>(value);
}

uint32_t unsignedItemValue(const uint8_t* data, uint8_t size) {
  uint32_t value = 0;
  for (uint8_t i = 0; i < size; ++i) {
    value |= static_cast<uint32_t>(data[i]) << (i * 8);
  }
  return value;
}

uint32_t qualifiedUsage(uint16_t usagePage, uint32_t value,
                        uint8_t itemSize) {
  // Four-byte local usages may carry their own page. Short usages inherit the
  // active global Usage Page.
  if (itemSize == 4 && (value & 0xFFFF0000u) != 0) {
    return value;
  }
  return (static_cast<uint32_t>(usagePage) << 16) | (value & 0xFFFFu);
}

bool isAxisUsage(uint16_t page, uint16_t usage) {
  if (page == kUsagePageGenericDesktop) {
    return (usage >= 0x30 && usage <= 0x38);
  }
  if (page == kUsagePageSimulation) {
    return usage == 0xBA || usage == 0xBB || usage == 0xC4 ||
           usage == 0xC5 || usage == 0xC6 || usage == 0xC8 || usage == 0xC9;
  }
  return false;
}

int dpadIndexForUsage(uint16_t page, uint16_t usage) {
  if (page != kUsagePageGenericDesktop) {
    return -1;
  }
  switch (usage) {
    case 0x90: return 0;  // Up
    case 0x91: return 1;  // Down
    case 0x92: return 2;  // Right
    case 0x93: return 3;  // Left
    default: return -1;
  }
}

bool isButtonUsage(uint16_t page, uint16_t usage) {
  return page == kUsagePageButton ||
         (page == kUsagePageGenericDesktop &&
          (usage == kUsageStart || usage == kUsageSelect));
}

void addField(HidDescriptorLayout& layout, const HidDecodedField& field) {
  if (isButtonUsage(field.usage_page, field.usage)) {
    if (layout.button_count < HID_DECODED_BUTTON_COUNT) {
      layout.buttons[layout.button_count++] = field;
    }
    return;
  }
  const int dpadIndex = dpadIndexForUsage(field.usage_page, field.usage);
  if (dpadIndex >= 0) {
    layout.dpad[dpadIndex] = field;
    layout.dpad_mask |= 1u << dpadIndex;
    return;
  }
  if (field.usage_page == kUsagePageGenericDesktop && field.usage == kUsageHat) {
    layout.hat = field;
    layout.has_hat = 1;
    return;
  }
  if (isAxisUsage(field.usage_page, field.usage) &&
      layout.axis_count < HID_DECODED_AXIS_COUNT) {
    layout.axes[layout.axis_count++] = field;
  }
}

bool readBits(const uint8_t* data, uint16_t dataLength, uint16_t bitOffset,
              uint8_t bitSize, uint32_t& value) {
  if (bitSize == 0 || bitSize > 32 ||
      static_cast<uint32_t>(bitOffset) + bitSize >
          static_cast<uint32_t>(dataLength) * 8u) {
    return false;
  }
  value = 0;
  for (uint8_t bit = 0; bit < bitSize; ++bit) {
    const uint16_t sourceBit = bitOffset + bit;
    if (data[sourceBit >> 3] & (1u << (sourceBit & 7))) {
      value |= 1u << bit;
    }
  }
  return true;
}

bool decodeField(const HidDecodedField& field, uint8_t reportId,
                 const uint8_t* data, uint16_t length, int32_t& value) {
  if (field.report_id != reportId) {
    return false;
  }
  uint32_t raw = 0;
  if (!readBits(data, length, field.bit_offset, field.bit_size, raw)) {
    return false;
  }
  if (field.logical_min < 0 && field.bit_size < 32 &&
      (raw & (1u << (field.bit_size - 1)))) {
    raw |= ~((1u << field.bit_size) - 1u);
  }
  value = static_cast<int32_t>(raw);
  return true;
}

// delta * scale / span. A 16-bit trigger times 65535 does not fit in 32 bits,
// and neither does an axis wider than 16 bits times 32767, so the product is
// formed in 64 bits. Operands that fit still use the 32-bit divider, which is
// every 8- and 10-bit axis and every 16-bit stick.
int32_t scaleAxisDelta(int64_t delta, int64_t span, int32_t scale) {
  if (span == 0) return 0;
  const int64_t product = delta * scale;
  if (product > INT32_MIN && product <= INT32_MAX &&
      span >= INT32_MIN && span <= INT32_MAX) {
    return static_cast<int32_t>(product) / static_cast<int32_t>(span);
  }
  const int64_t result = product / span;
  if (result < INT32_MIN) return INT32_MIN;
  if (result > INT32_MAX) return INT32_MAX;
  return static_cast<int32_t>(result);
}

int32_t normalizeSignedAxis(int32_t value, const HidDecodedField& field,
                            uint16_t learnedCenter, bool invert) {
  int32_t center = field.logical_min < 0
      ? static_cast<int16_t>(learnedCenter) : learnedCenter;
  if (center == 0 && field.logical_min >= 0) {
    center = field.logical_min + (field.logical_max - field.logical_min) / 2;
  }
  int32_t normalized = 0;
  if (value >= center) {
    const int64_t span = static_cast<int64_t>(field.logical_max) - center;
    normalized = span > 0
        ? scaleAxisDelta(static_cast<int64_t>(value) - center, span, 32767) : 0;
  } else {
    const int64_t span = static_cast<int64_t>(center) - field.logical_min;
    normalized = span > 0
        ? -scaleAxisDelta(static_cast<int64_t>(center) - value, span, 32768) : 0;
  }
  if (normalized < -32768) normalized = -32768;
  if (normalized > 32767) normalized = 32767;
  if (invert) normalized = -normalized;
  if (normalized < -32768) normalized = -32768;
  if (normalized > 32767) normalized = 32767;
  return normalized;
}

int32_t normalizeTrigger(int32_t value, const HidDecodedField& field,
                         uint16_t learnedBaseline, bool invert) {
  const int32_t decodedBaseline = field.logical_min < 0
      ? static_cast<int16_t>(learnedBaseline) : learnedBaseline;
  const int32_t baseline = decodedBaseline;
  const int32_t end = invert ? field.logical_min : field.logical_max;
  const int64_t span = static_cast<int64_t>(end) - baseline;
  // Trigger axes are unsigned even though stick axes share the same 16-bit
  // container. Use the complete 0..65535 range so converting to the neutral
  // frame's 8-bit trigger does not discard the upper half as 0..127.
  int32_t normalized =
      scaleAxisDelta(static_cast<int64_t>(value) - baseline, span, 65535);
  if (normalized < 0) normalized = 0;
  if (normalized > 65535) normalized = 65535;
  return normalized;
}

bool mappedButton(const HidDecodedState& state, uint8_t source) {
  return source < HID_DECODED_BUTTON_COUNT &&
         (state.button_valid_mask & (1u << source)) &&
         (state.buttons & (1u << source));
}

void applyButton(uint8_t destination, bool pressed, usb_input_report_t& out) {
  switch (destination) {
    case 0: out.A = pressed; break;
    case 1: out.B = pressed; break;
    case 2: out.X = pressed; break;
    case 3: out.Y = pressed; break;
    case 4: out.L1 = pressed; break;
    case 5: out.R1 = pressed; break;
    case 6: out.L2 = pressed; break;
    case 7: out.R2 = pressed; break;
    case 8: out.L3 = pressed; break;
    case 9: out.R3 = pressed; break;
    case 10: out.START = pressed; break;
    case 11: out.SELECT = pressed; break;
    case 12: out.HOME = pressed; break;
    case 13: out.CAPTURE = pressed; break;
    case 14: out.reserved_btns = (out.reserved_btns & ~0x01u) | (pressed ? 0x01u : 0u); break;
    case 15: out.reserved_btns = (out.reserved_btns & ~0x02u) | (pressed ? 0x02u : 0u); break;
    case 16: out.reserved_btns = (out.reserved_btns & ~0x04u) | (pressed ? 0x04u : 0u); break;
    case 17: out.reserved_btns = (out.reserved_btns & ~0x08u) | (pressed ? 0x08u : 0u); break;
    case 18: out.reserved_btns = (out.reserved_btns & ~0x10u) | (pressed ? 0x10u : 0u); break;
    default: break;
  }
}

}  // namespace

uint32_t hidDescriptorCrc32(const uint8_t* data, uint16_t length) {
  uint32_t crc = 0xFFFFFFFFu;
  for (uint16_t i = 0; data && i < length; ++i) {
    crc ^= data[i];
    for (uint8_t bit = 0; bit < 8; ++bit) {
      crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
  }
  return ~crc;
}

bool hidParseReportDescriptor(const uint8_t* descriptor, uint16_t length,
                              HidDescriptorLayout& layout) {
  memset(&layout, 0, sizeof(layout));
  layout.descriptor_crc32 = hidDescriptorCrc32(descriptor, length);
  if (!descriptor || length == 0) {
    return false;
  }

  ParserGlobals globals{};
  globals.report_count = 1;
  ParserGlobals stack[4] = {};
  uint8_t stackDepth = 0;
  uint16_t bitOffsets[256] = {};
  uint32_t usages[32] = {};
  uint8_t usageCount = 0;
  uint32_t usageMin = 0;
  uint32_t usageMax = 0;
  bool hasUsageRange = false;
  ParserCollections collections{};
  ParserCollections collectionStack[8] = {};
  uint8_t collectionDepth = 0;

  for (uint32_t offset = 0; offset < length;) {
    const uint8_t prefix = descriptor[offset++];
    if (prefix == 0xFE) {
      if (offset + 2 > length) return false;
      const uint8_t longSize = descriptor[offset];
      offset += 2 + longSize;
      if (offset > length) return false;
      continue;
    }
    uint8_t size = prefix & 0x03;
    if (size == 3) size = 4;
    if (offset + size > length) return false;
    const uint8_t type = (prefix >> 2) & 0x03;
    const uint8_t tag = (prefix >> 4) & 0x0F;
    const uint8_t* item = descriptor + offset;
    const uint32_t uvalue = unsignedItemValue(item, size);
    offset += size;

    if (type == 1) {
      if ((tag == 7 || tag == 9) && uvalue > UINT16_MAX) return false;
      switch (tag) {
        case 0: globals.usage_page = static_cast<uint16_t>(uvalue); break;
        case 1: globals.logical_min = signedItemValue(item, size); break;
        case 2:
          globals.logical_max_signed = signedItemValue(item, size);
          globals.logical_max_unsigned = static_cast<int32_t>(uvalue);
          break;
        case 7: globals.report_size = static_cast<uint16_t>(uvalue); break;
        case 8:
          globals.report_id = static_cast<uint8_t>(uvalue);
          layout.has_report_ids = 1;
          if (layout.first_report_id == 0) layout.first_report_id = globals.report_id;
          break;
        case 9: globals.report_count = static_cast<uint16_t>(uvalue); break;
        case 10:
          if (stackDepth < 4) stack[stackDepth++] = globals;
          break;
        case 11:
          if (stackDepth > 0) globals = stack[--stackDepth];
          break;
        default: break;
      }
      continue;
    }

    if (type == 2) {
      if (tag == 0 && usageCount < 32) {
        usages[usageCount++] = qualifiedUsage(
            globals.usage_page, uvalue, size);
      } else if (tag == 1) {
        usageMin = qualifiedUsage(globals.usage_page, uvalue, size);
        hasUsageRange = true;
      } else if (tag == 2) {
        usageMax = qualifiedUsage(globals.usage_page, uvalue, size);
        hasUsageRange = true;
      }
      continue;
    }

    if (type == 0) {
      if (tag == 10) {  // Collection
        if (collectionDepth >= 8) return false;
        collectionStack[collectionDepth++] = collections;
        uint32_t collectionUsage = 0;
        if (usageCount > 0) {
          collectionUsage = usages[0];
        } else if (hasUsageRange) {
          collectionUsage = usageMin;
        }
        const uint8_t collectionType = static_cast<uint8_t>(uvalue);
        if (collectionType == kCollectionApplication) {
          collections.application = collectionUsage;
        } else if (collectionType == kCollectionPhysical) {
          collections.physical = collectionUsage;
        }
      } else if (tag == 12) {  // End Collection
        if (collectionDepth == 0) return false;
        collections = collectionStack[--collectionDepth];
      } else if (tag == 8) {  // Input
        const bool constant = (uvalue & 0x01u) != 0;
        const bool variable = (uvalue & 0x02u) != 0;
        const uint16_t count = globals.report_count;
        // Keep the compact per-report offsets, but never let a field alias
        // earlier data by truncating the size or wrapping the accumulated bits.
        const uint32_t bits = static_cast<uint32_t>(count) * globals.report_size;
        if (bits > UINT16_MAX - static_cast<uint32_t>(bitOffsets[globals.report_id])) return false;
        for (uint16_t fieldIndex = 0; !constant && variable && fieldIndex < count; ++fieldIndex) {
          uint32_t usage = 0;
          if (fieldIndex < usageCount) {
            usage = usages[fieldIndex];
          } else if (hasUsageRange && usageMax >= usageMin) {
            const uint32_t ranged = usageMin + fieldIndex;
            usage = ranged <= usageMax ? ranged : usageMax;
          } else if (usageCount > 0) {
            usage = usages[usageCount - 1];
          }
          if (usage == 0) {
            usage = static_cast<uint32_t>(globals.usage_page) << 16;
          }
          if (globals.report_size <= 32) {
            HidDecodedField field{};
            field.bit_offset = bitOffsets[globals.report_id] +
                               fieldIndex * globals.report_size;
            field.bit_size = static_cast<uint8_t>(globals.report_size);
            field.report_id = globals.report_id;
            field.usage_page = static_cast<uint16_t>(usage >> 16);
            field.usage = static_cast<uint16_t>(usage);
            field.application = collections.application;
            field.physical = collections.physical;
            field.logical_min = globals.logical_min;
            field.logical_max = globals.logical_min < 0
                ? globals.logical_max_signed : globals.logical_max_unsigned;
            addField(layout, field);
          }
        }
        bitOffsets[globals.report_id] += bits;
      }
      usageCount = 0;
      usageMin = usageMax = 0;
      hasUsageRange = false;
    }
  }

  layout.valid = layout.button_count > 0 || layout.axis_count > 0 ||
                 layout.has_hat || layout.dpad_mask;
  return layout.valid != 0;
}

bool hidDecodeInputReport(const HidDescriptorLayout& layout,
                          const uint8_t* report, uint16_t length,
                          HidDecodedState& state) {
  memset(&state, 0, sizeof(state));
  if (!layout.valid || !report || length == 0) {
    return false;
  }
  const uint8_t reportId = layout.has_report_ids ? report[0] : 0;
  const uint8_t* data = report + (layout.has_report_ids ? 1 : 0);
  const uint16_t dataLength = length - (layout.has_report_ids ? 1 : 0);
  state.report_id = reportId;

  for (uint8_t i = 0; i < layout.button_count; ++i) {
    int32_t value = 0;
    if (decodeField(layout.buttons[i], reportId, data, dataLength, value)) {
      state.button_valid_mask |= 1u << i;
      if (value != 0) state.buttons |= 1u << i;
    }
  }
  for (uint8_t i = 0; i < layout.axis_count; ++i) {
    int32_t value = 0;
    if (decodeField(layout.axes[i], reportId, data, dataLength, value)) {
      state.axis_valid_mask |= 1u << i;
      state.axes[i] = value;
    }
  }
  for (uint8_t i = 0; i < 4; ++i) {
    int32_t value = 0;
    if ((layout.dpad_mask & (1u << i)) &&
        decodeField(layout.dpad[i], reportId, data, dataLength, value) && value) {
      state.dpad_mask |= 1u << i;
    }
  }
  int32_t hat = 0;
  if (layout.has_hat && decodeField(layout.hat, reportId, data, dataLength, hat)) {
    state.hat = static_cast<uint8_t>(hat - layout.hat.logical_min);
    state.hat_present = 1;
  }
  return state.button_valid_mask || state.axis_valid_mask ||
         state.dpad_mask || state.hat_present;
}

uint8_t hidPreferredGamepadReportId(const HidDescriptorLayout& layout) {
  if (!layout.has_report_ids) {
    return 0;
  }

  uint16_t scores[256] = {};
  for (uint8_t i = 0; i < layout.button_count; ++i) {
    scores[layout.buttons[i].report_id] += 16;
  }
  for (uint8_t i = 0; i < layout.axis_count; ++i) {
    scores[layout.axes[i].report_id] += 4;
  }
  if (layout.has_hat) {
    scores[layout.hat.report_id] += 12;
  }
  for (uint8_t i = 0; i < 4; ++i) {
    if (layout.dpad_mask & (1u << i)) {
      scores[layout.dpad[i].report_id] += 3;
    }
  }

  uint8_t preferred = layout.first_report_id;
  uint16_t bestScore = scores[preferred];
  for (uint16_t reportId = 1; reportId < 256; ++reportId) {
    if (scores[reportId] > bestScore) {
      preferred = static_cast<uint8_t>(reportId);
      bestScore = scores[reportId];
    }
  }
  return preferred;
}

bool hidDescriptorLooksLikeWheel(const HidDescriptorLayout& layout,
                                 uint8_t reportId) {
  if (!layout.valid) return false;
  constexpr uint32_t kAppAutomobileSim = 0x00020002u;
  for (uint8_t i = 0; i < layout.axis_count; ++i) {
    const HidDecodedField& field = layout.axes[i];
    if (field.report_id != reportId) continue;
    if (field.application == kAppAutomobileSim) return true;
    if (field.usage_page == kUsagePageSimulation &&
        (field.usage == 0xC8 || field.usage == 0xC4 || field.usage == 0xC5)) {
      return true;
    }
  }
  return false;
}

namespace {

void configureWheelPedalDestination(const HidDecodedField& field,
                                    uint8_t source,
                                    bool invertGenericPedals,
                                    const HidDecodedState* restState,
                                    uint8_t destination,
                                    HidMappingProfile& profile) {
  profile.axis_source[destination] = source;
  bool invert = false;
  if (restState != nullptr && (restState->axis_valid_mask & (1u << source))) {
    const int64_t midpoint =
        static_cast<int64_t>(field.logical_min) +
        (static_cast<int64_t>(field.logical_max) - field.logical_min) / 2;
    invert = restState->axes[source] > midpoint;
    profile.axis_center[destination] =
        static_cast<uint16_t>(invert ? field.logical_max : field.logical_min);
  } else {
    invert = field.usage_page != kUsagePageSimulation && invertGenericPedals;
    profile.axis_center[destination] =
        static_cast<uint16_t>(invert ? field.logical_max : field.logical_min);
  }
  profile.axis_flags[destination] = static_cast<uint8_t>(
      HID_MAPPING_AXIS_TRIGGER | (invert ? HID_MAPPING_AXIS_INVERT : 0));
}

}  // namespace

bool hidBuildWheelMappingProfile(const HidDescriptorLayout& layout,
                                 const HidMappingProfileKey& key,
                                 bool invertGenericPedals,
                                 const HidDecodedState* restState,
                                 HidMappingProfile& profile) {
  hidMappingProfileInitialize(profile, key);
  if (!layout.valid ||
      (restState != nullptr && restState->report_id != key.report_id)) {
    return false;
  }

  uint8_t buttonDest = 0;
  for (uint8_t source = 0;
       source < layout.button_count && buttonDest < 14;
       ++source) {
    if (layout.buttons[source].report_id != key.report_id) continue;
    if (restState != nullptr &&
        !(restState->button_valid_mask & (1u << source))) {
      continue;
    }
    profile.button_source[buttonDest++] = source;
  }

  uint8_t steeringSource = HID_MAPPING_SOURCE_NONE;
  uint8_t gasSource = HID_MAPPING_SOURCE_NONE;
  uint8_t brakeSource = HID_MAPPING_SOURCE_NONE;
  uint8_t firstDesktopX = HID_MAPPING_SOURCE_NONE;
  uint8_t firstReportAxis = HID_MAPPING_SOURCE_NONE;

  for (uint8_t source = 0; source < layout.axis_count; ++source) {
    const HidDecodedField& field = layout.axes[source];
    if (field.report_id != key.report_id) continue;
    if (restState != nullptr && !(restState->axis_valid_mask & (1u << source))) {
      continue;
    }
    if (firstReportAxis == HID_MAPPING_SOURCE_NONE) firstReportAxis = source;
    if (field.usage_page == kUsagePageSimulation) {
      if (field.usage == 0xC8 && steeringSource == HID_MAPPING_SOURCE_NONE) {
        steeringSource = source;
      } else if (field.usage == 0xC4 && gasSource == HID_MAPPING_SOURCE_NONE) {
        gasSource = source;
      } else if (field.usage == 0xC5 && brakeSource == HID_MAPPING_SOURCE_NONE) {
        brakeSource = source;
      }
    } else if (field.usage_page == kUsagePageGenericDesktop &&
               field.usage == 0x30 &&
               firstDesktopX == HID_MAPPING_SOURCE_NONE) {
      firstDesktopX = source;
    }
  }

  if (steeringSource == HID_MAPPING_SOURCE_NONE) {
    steeringSource = firstDesktopX != HID_MAPPING_SOURCE_NONE
        ? firstDesktopX : firstReportAxis;
  }
  if (steeringSource == HID_MAPPING_SOURCE_NONE) {
    return false;
  }

  // Fallback for Generic Desktop DInput wheels: collect non-steering pedal
  // axes (typically Y/Z for accelerator and Rz/Z for brake) when at least two
  // non-steering axes exist so a single combined pedal axis is not misread as
  // half-held gas.
  if (gasSource == HID_MAPPING_SOURCE_NONE ||
      brakeSource == HID_MAPPING_SOURCE_NONE) {
    uint8_t extraAxes[4] = {
        HID_MAPPING_SOURCE_NONE, HID_MAPPING_SOURCE_NONE,
        HID_MAPPING_SOURCE_NONE, HID_MAPPING_SOURCE_NONE};
    uint8_t extraCount = 0;
    for (uint8_t source = 0;
         source < layout.axis_count && extraCount < 4;
         ++source) {
      const HidDecodedField& field = layout.axes[source];
      if (source == steeringSource || field.report_id != key.report_id) continue;
      if (restState != nullptr &&
          !(restState->axis_valid_mask & (1u << source))) {
        continue;
      }
      if (source == gasSource || source == brakeSource) continue;
      // Skip explicit clutch (0x02:0xC6) when picking gas/brake fallbacks.
      if (field.usage_page == kUsagePageSimulation && field.usage == 0xC6) {
        continue;
      }
      extraAxes[extraCount++] = source;
    }
    if (gasSource == HID_MAPPING_SOURCE_NONE &&
        brakeSource == HID_MAPPING_SOURCE_NONE) {
      if (extraCount >= 2) {
        gasSource = extraAxes[0];
        brakeSource = extraAxes[1];
      }
    } else if (gasSource == HID_MAPPING_SOURCE_NONE && extraCount >= 1) {
      gasSource = extraAxes[0];
    } else if (brakeSource == HID_MAPPING_SOURCE_NONE && extraCount >= 1) {
      brakeSource = extraAxes[0];
    }
  }

  const HidDecodedField& steerField = layout.axes[steeringSource];
  profile.axis_source[0] = steeringSource;
  const int32_t defaultSteerCenter =
      steerField.logical_min +
      (steerField.logical_max - steerField.logical_min) / 2;
  profile.axis_center[0] = static_cast<uint16_t>(
      restState != nullptr ? restState->axes[steeringSource]
                           : defaultSteerCenter);

  const bool hasAnalogPedalPair =
      gasSource != HID_MAPPING_SOURCE_NONE &&
      brakeSource != HID_MAPPING_SOURCE_NONE;
  if (hasAnalogPedalPair) {
    configureWheelPedalDestination(layout.axes[brakeSource], brakeSource,
                                   invertGenericPedals, restState, 4, profile);
    configureWheelPedalDestination(layout.axes[gasSource], gasSource,
                                   invertGenericPedals, restState, 5, profile);
  }

  profile.hat_source =
      (layout.has_hat && layout.hat.report_id == key.report_id &&
       (restState == nullptr || restState->hat_present))
          ? 0 : HID_MAPPING_SOURCE_NONE;
  profile.layout = static_cast<uint8_t>(
      HID_MAPPING_LAYOUT_RACING_WHEEL | HID_MAPPING_LAYOUT_HAS_SHOULDERS |
      (hasAnalogPedalPair ? HID_MAPPING_LAYOUT_TRIGGER_ANALOG
                          : HID_MAPPING_LAYOUT_TRIGGER_DIGITAL));
  profile.flags = HID_MAPPING_PROFILE_VALID |
                  HID_MAPPING_PROFILE_LAYOUT_CLASSIFIED;
  return true;
}

void hidBuildDefaultMappingProfile(const HidDescriptorLayout& layout,
                                   const HidMappingProfileKey& key,
                                   HidMappingProfile& profile) {
  if (hidDescriptorLooksLikeWheel(layout, key.report_id) &&
      hidBuildWheelMappingProfile(layout, key, false, nullptr, profile)) {
    return;
  }
  hidMappingProfileInitialize(profile, key);
  uint8_t destination = 0;
  for (uint8_t source = 0;
       source < layout.button_count && destination < 14;
       ++source) {
    if (layout.buttons[source].report_id == key.report_id) {
      profile.button_source[destination++] = source;
    }
  }

  // HID's semantic axis order is normally X,Y,Rx,Ry followed by triggers.
  destination = 0;
  for (uint8_t source = 0;
       source < layout.axis_count && destination < HID_MAPPING_AXIS_COUNT;
       ++source) {
    const HidDecodedField& field = layout.axes[source];
    if (field.report_id != key.report_id) {
      continue;
    }
    profile.axis_source[destination] = source;
    const int32_t defaultBaseline = destination >= 4
        ? field.logical_min
        : field.logical_min + (field.logical_max - field.logical_min) / 2;
    profile.axis_center[destination] =
        static_cast<uint16_t>(defaultBaseline);
    if (destination >= 4) {
      profile.axis_flags[destination] = HID_MAPPING_AXIS_TRIGGER;
    }
    ++destination;
  }
  profile.hat_source =
      layout.has_hat && layout.hat.report_id == key.report_id
          ? 0 : HID_MAPPING_SOURCE_NONE;
}

bool hidBuildAutomaticMappingProfile(const HidDescriptorLayout& layout,
                                     const HidDecodedState& state,
                                     const HidMappingProfileKey& key,
                                     HidMappingProfile& profile) {
  if (hidDescriptorLooksLikeWheel(layout, key.report_id) &&
      hidBuildWheelMappingProfile(layout, key, false, &state, profile)) {
    return true;
  }
  hidMappingProfileInitialize(profile, key);
  if (!layout.valid || state.report_id != key.report_id) {
    return false;
  }

  bool hasUsableField = false;
  uint8_t destination = 0;
  for (uint8_t source = 0;
       source < layout.button_count && destination < 14;
       ++source) {
    if (layout.buttons[source].report_id != key.report_id ||
        !(state.button_valid_mask & (1u << source))) {
      continue;
    }
    profile.button_source[destination++] = source;
    hasUsableField = true;
  }

  destination = 0;
  for (uint8_t source = 0;
       source < layout.axis_count && destination < HID_MAPPING_AXIS_COUNT;
       ++source) {
    if (layout.axes[source].report_id != key.report_id ||
        !(state.axis_valid_mask & (1u << source))) {
      continue;
    }
    profile.axis_source[destination] = source;
    profile.axis_center[destination] =
        static_cast<uint16_t>(state.axes[source]);
    if (destination >= 4) {
      profile.axis_flags[destination] = HID_MAPPING_AXIS_TRIGGER;
    }
    ++destination;
    hasUsableField = true;
  }

  if (layout.has_hat && layout.hat.report_id == key.report_id &&
      state.hat_present) {
    profile.hat_source = 0;
    hasUsableField = true;
  }

  // Discrete d-pad fields are applied directly rather than stored in the
  // profile. A currently asserted direction still proves that this preferred
  // report decoded usable controls for a d-pad-only device.
  for (uint8_t source = 0; source < 4; ++source) {
    if ((layout.dpad_mask & (1u << source)) &&
        layout.dpad[source].report_id == key.report_id &&
        (state.dpad_mask & (1u << source))) {
      hasUsableField = true;
    }
  }
  return hasUsableField;
}

void hidApplyMappingProfile(const HidDescriptorLayout& layout,
                            const HidDecodedState& state,
                            const HidMappingProfile& profile,
                            usb_input_report_t& out) {
  const usb_input_config_t config = out.CONFIG;
  memset(&out, 0, sizeof(out));
  out.CONFIG = config;
  out.CONFIG.DEVICE_TYPE = DEVICE_TYPE_DUALSTICK;
  out.CONFIG.FACE_BUTTONS_LAYOUT =
      hidMappingStyleUsesSixControls(profile.layout)
          ? HID_MAPPING_LAYOUT_SIX_FACE
          : HID_MAPPING_LAYOUT_FOUR_FACE;
  for (uint8_t destination = 0; destination < HID_MAPPING_BUTTON_COUNT; ++destination) {
    applyButton(destination, mappedButton(state, profile.button_source[destination]), out);
  }

  // A learned button or axis d-pad is a deliberate answer from the player and
  // outranks a hat the descriptor happens to expose. Some pads idle their hat
  // at logical zero, which reads as Up held down.
  const bool taughtDpad = (profile.flags & (HID_MAPPING_PROFILE_BUTTON_DPAD |
                                            HID_MAPPING_PROFILE_AXIS_DPAD)) != 0;
  if (!taughtDpad && state.hat_present &&
      profile.hat_source != HID_MAPPING_SOURCE_NONE) {
    const bool fourWay = (layout.hat.logical_max - layout.hat.logical_min) == 3;
    const uint8_t hat = fourWay
        ? (state.hat <= 3 ? static_cast<uint8_t>(state.hat * 2u) : 8u)
        : state.hat;
    out.PAD_U = hat == 0 || hat == 1 || hat == 7;
    out.PAD_R = hat == 1 || hat == 2 || hat == 3;
    out.PAD_D = hat == 3 || hat == 4 || hat == 5;
    out.PAD_L = hat == 5 || hat == 6 || hat == 7;
  } else if (profile.flags & HID_MAPPING_PROFILE_BUTTON_DPAD) {
    out.PAD_U = mappedButton(state, hidMappingProfileButtonDpadSource(profile, 0));
    out.PAD_D = mappedButton(state, hidMappingProfileButtonDpadSource(profile, 1));
    out.PAD_R = mappedButton(state, hidMappingProfileButtonDpadSource(profile, 2));
    out.PAD_L = mappedButton(state, hidMappingProfileButtonDpadSource(profile, 3));
  } else if (profile.flags & HID_MAPPING_PROFILE_AXIS_DPAD) {
    for (uint8_t direction = 0; direction < 4; ++direction) {
      const uint8_t source = hidMappingProfileAxisDpadSource(profile, direction);
      if (source >= layout.axis_count ||
          !(state.axis_valid_mask & (1u << source))) {
        continue;
      }
      const int8_t value = hidAxisDpadDirection(layout.axes[source],
                                               state.axes[source]);
      const bool pressed = hidMappingProfileAxisDpadPositive(
          profile, direction)
          ? value > 0 : value < 0;
      switch (direction) {
        case 0: out.PAD_U = pressed; break;
        case 1: out.PAD_D = pressed; break;
        case 2: out.PAD_R = pressed; break;
        case 3: out.PAD_L = pressed; break;
        default: break;
      }
    }
  } else {
    out.PAD_U = (state.dpad_mask & 0x01) != 0;
    out.PAD_D = (state.dpad_mask & 0x02) != 0;
    out.PAD_R = (state.dpad_mask & 0x04) != 0;
    out.PAD_L = (state.dpad_mask & 0x08) != 0;
  }

  usb_analog_axis_t* outputs[HID_MAPPING_AXIS_COUNT] = {
      &out.LX, &out.LY, &out.RX, &out.RY, &out.ANALOG_L2, &out.ANALOG_R2};
  for (uint8_t destination = 0; destination < HID_MAPPING_AXIS_COUNT; ++destination) {
    const uint8_t source = profile.axis_source[destination];
    if (source >= layout.axis_count || !(state.axis_valid_mask & (1u << source))) {
      continue;
    }
    const bool invert = (profile.axis_flags[destination] & HID_MAPPING_AXIS_INVERT) != 0;
    const bool trigger = destination >= 4 ||
        (profile.axis_flags[destination] & HID_MAPPING_AXIS_TRIGGER) != 0;
    outputs[destination]->value = trigger
        ? normalizeTrigger(state.axes[source], layout.axes[source],
                           profile.axis_center[destination], invert)
        : normalizeSignedAxis(state.axes[source], layout.axes[source],
                              profile.axis_center[destination], invert);
    outputs[destination]->precision = 16;
  }
  const bool hasMappedTriggerAxis =
      profile.axis_source[4] != HID_MAPPING_SOURCE_NONE ||
      profile.axis_source[5] != HID_MAPPING_SOURCE_NONE;
  out.CONFIG.HAS_ANALOG_TRIGGERS =
      (profile.flags & HID_MAPPING_PROFILE_LAYOUT_CLASSIFIED)
          ? hidMappingLayoutTriggerType(profile.layout) ==
                HID_MAPPING_LAYOUT_TRIGGER_ANALOG &&
                hasMappedTriggerAxis
          : hasMappedTriggerAxis;
  out.CONFIG.HAS_BTN_HOME = profile.button_source[12] != HID_MAPPING_SOURCE_NONE;
}

// Only USB-host images reach the signature tier. Keeping its symbols out of
// the others leaves their link, and ld's veneer order, unchanged.
#if !defined(ARDUINO) || defined(ENABLE_INPUT_USB)

namespace {

constexpr uint32_t kPs3HandshakeUsage = 0xFF002621u;
constexpr uint32_t kDs4DefinitionUsage = 0xFF002721u;  // Feature 0x03
constexpr uint16_t kPs3PressureMask = 0x0FFF;  // vendor usages 0x20-0x2B
constexpr uint16_t kDs4InputBits = 63 * 8;      // report ID 1 + 63 bytes

// What the layout parser drops: Feature reports, vendor inputs and the
// gamepad report's total input size.
struct SignatureScan {
  uint32_t feature_ids[8];
  uint32_t input_bits;
  uint16_t pressure_mask;
  bool ps3_handshake_feature;
  bool ds4_definition_feature;
};

bool hasFeature(const SignatureScan& scan, uint8_t reportId) {
  return (scan.feature_ids[reportId >> 5] & (1u << (reportId & 31))) != 0;
}

bool scanSignatureItems(const uint8_t* descriptor, uint16_t length,
                        uint8_t reportId, SignatureScan& scan) {
  memset(&scan, 0, sizeof(scan));
  ParserGlobals globals{};
  globals.report_count = 1;
  ParserGlobals stack[4] = {};
  uint8_t stackDepth = 0;
  uint32_t usages[16] = {};
  uint8_t usageCount = 0;
  uint32_t usageMin = 0;
  bool hasUsageRange = false;

  for (uint32_t offset = 0; offset < length;) {
    const uint8_t prefix = descriptor[offset++];
    if (prefix == 0xFE) {
      if (offset + 2 > length) return false;
      offset += 2 + descriptor[offset];
      if (offset > length) return false;
      continue;
    }
    uint8_t size = prefix & 0x03;
    if (size == 3) size = 4;
    if (offset + size > length) return false;
    const uint8_t type = (prefix >> 2) & 0x03;
    const uint8_t tag = (prefix >> 4) & 0x0F;
    const uint32_t uvalue = unsignedItemValue(descriptor + offset, size);
    offset += size;

    if (type == 1) {
      if ((tag == 7 || tag == 9) && uvalue > UINT16_MAX) return false;
      switch (tag) {
        case 0: globals.usage_page = static_cast<uint16_t>(uvalue); break;
        case 7: globals.report_size = static_cast<uint16_t>(uvalue); break;
        case 8: globals.report_id = static_cast<uint8_t>(uvalue); break;
        case 9: globals.report_count = static_cast<uint16_t>(uvalue); break;
        case 10: if (stackDepth < 4) stack[stackDepth++] = globals; break;
        case 11: if (stackDepth > 0) globals = stack[--stackDepth]; break;
        default: break;
      }
      continue;
    }
    if (type == 2) {
      const uint32_t usage = qualifiedUsage(globals.usage_page, uvalue, size);
      if (tag == 0 && usageCount < 16) {
        usages[usageCount++] = usage;
      } else if (tag == 1) {
        usageMin = usage;
        hasUsageRange = true;
      }
      continue;
    }
    if (type != 0) continue;

    const uint16_t count = globals.report_count;
    if (tag == 8 && globals.report_id == reportId) {  // Input
      const uint32_t bits = static_cast<uint32_t>(count) * globals.report_size;
      if (bits > UINT16_MAX - scan.input_bits) return false;
      scan.input_bits += bits;
      const bool data = (uvalue & 0x03u) == 0x02u;  // Data, Variable
      for (uint16_t field = 0; data && globals.report_size == 8 &&
                               field < count; ++field) {
        const uint32_t usage = field < usageCount ? usages[field]
            : hasUsageRange ? usageMin + field
            : usageCount > 0 ? usages[usageCount - 1] : 0;
        const uint16_t page = static_cast<uint16_t>(usage >> 16);
        const uint16_t id = static_cast<uint16_t>(usage);
        if (page == 0xFF00 && id >= 0x20 && id <= 0x2B) {
          scan.pressure_mask |= static_cast<uint16_t>(1u << (id - 0x20));
        }
      }
    } else if (tag == 11) {  // Feature
      scan.feature_ids[globals.report_id >> 5] |=
          1u << (globals.report_id & 31);
      for (uint8_t index = 0; index < usageCount; ++index) {
        if (usages[index] == kPs3HandshakeUsage) {
          scan.ps3_handshake_feature = true;
        }
        if (globals.report_id == 0x03 &&
            usages[index] == kDs4DefinitionUsage) {
          scan.ds4_definition_feature = true;
        }
      }
    }
    usageCount = 0;
    usageMin = 0;
    hasUsageRange = false;
  }
  return true;
}

uint8_t findButtonSource(const HidDescriptorLayout& layout, uint8_t reportId,
                         uint16_t usage) {
  for (uint8_t source = 0; source < layout.button_count; ++source) {
    const HidDecodedField& field = layout.buttons[source];
    if (field.report_id == reportId && field.usage_page == kUsagePageButton &&
        field.usage == usage) {
      return source;
    }
  }
  return HID_MAPPING_SOURCE_NONE;
}

uint8_t findAxisSource(const HidDescriptorLayout& layout, uint8_t reportId,
                       uint16_t usage) {
  for (uint8_t source = 0; source < layout.axis_count; ++source) {
    const HidDecodedField& field = layout.axes[source];
    if (field.report_id == reportId &&
        field.usage_page == kUsagePageGenericDesktop && field.usage == usage) {
      return source;
    }
  }
  return HID_MAPPING_SOURCE_NONE;
}

// The gamepad report holds exactly Button 1..N (minButtons <= N <= 14), a
// 4-bit 0..7 hat, the listed 8-bit 0..255 Generic Desktop axes (bit n =
// usage 0x30 + n), no discrete d-pad and nothing else the decoder reads.
bool signatureLayoutMatches(const HidDescriptorLayout& layout,
                            uint8_t reportId, uint8_t minButtons,
                            uint16_t axisMask) {
  uint32_t buttons = 0;
  for (uint8_t source = 0; source < layout.button_count; ++source) {
    const HidDecodedField& field = layout.buttons[source];
    if (field.report_id != reportId) continue;
    if (field.usage_page != kUsagePageButton || field.usage == 0 ||
        field.usage > 14 || (buttons & (1u << (field.usage - 1))) != 0) {
      return false;
    }
    buttons |= 1u << (field.usage - 1);
  }
  if (buttons != (1u << minButtons) - 1u && buttons != 0x3FFFu) return false;

  uint16_t axes = 0;
  for (uint8_t source = 0; source < layout.axis_count; ++source) {
    const HidDecodedField& field = layout.axes[source];
    if (field.report_id != reportId) continue;
    if (field.usage_page != kUsagePageGenericDesktop || field.usage < 0x30 ||
        field.usage > 0x38) {
      return false;
    }
    const uint16_t bit = static_cast<uint16_t>(1u << (field.usage - 0x30));
    if ((axisMask & bit) == 0 || (axes & bit) != 0 || field.bit_size != 8 ||
        field.logical_min != 0 || field.logical_max != 255) {
      return false;
    }
    axes |= bit;
  }
  if (axes != axisMask) return false;

  for (uint8_t direction = 0; direction < 4; ++direction) {
    if ((layout.dpad_mask & (1u << direction)) &&
        layout.dpad[direction].report_id == reportId) {
      return false;
    }
  }
  return layout.has_hat && layout.hat.report_id == reportId &&
         layout.hat.bit_size == 4 && layout.hat.logical_min == 0 &&
         layout.hat.logical_max == 7;
}

}  // namespace

HidSignatureFamily hidClassifyDescriptorSignature(
    const uint8_t* descriptor, uint16_t length,
    const HidDescriptorLayout& layout, uint8_t reportId) {
  SignatureScan scan;
  if (!layout.valid || descriptor == nullptr ||
      !scanSignatureItems(descriptor, length, reportId, scan)) {
    return HID_SIGNATURE_FAMILY_NONE;
  }
  constexpr uint16_t kSticks = 0x0027;              // X, Y, Z, Rz
  constexpr uint16_t kSticksAndTriggers = 0x003F;   // plus Rx, Ry
  if (scan.ps3_handshake_feature && scan.pressure_mask == kPs3PressureMask &&
      signatureLayoutMatches(layout, reportId, 13, kSticks)) {
    return HID_SIGNATURE_FAMILY_PS3;
  }
  if (reportId == 1 && layout.has_report_ids &&
      scan.input_bits == kDs4InputBits && scan.ds4_definition_feature &&
      hasFeature(scan, 0xF0) && hasFeature(scan, 0xF1) &&
      hasFeature(scan, 0xF2) && hasFeature(scan, 0xF3) &&
      signatureLayoutMatches(layout, reportId, 14, kSticksAndTriggers)) {
    return HID_SIGNATURE_FAMILY_DS4;
  }
  return HID_SIGNATURE_FAMILY_NONE;
}

bool hidBuildSignatureFamilyProfile(HidSignatureFamily family,
                                    const HidDescriptorLayout& layout,
                                    const HidMappingProfileKey& key,
                                    HidMappingProfile& profile) {
  hidMappingProfileInitialize(profile, key);
  if (family != HID_SIGNATURE_FAMILY_PS3 &&
      family != HID_SIGNATURE_FAMILY_DS4) {
    return false;
  }
  const bool ds4 = family == HID_SIGNATURE_FAMILY_DS4;
  // Button usage per destination A, B, X, Y, L1, R1, L2, R2, L3, R3, Start,
  // Select, Home, Capture: the native decoders' Cross, Circle, Square,
  // Triangle, ..., Options/Start, Share/Select, PS, touchpad click. A PS3-style
  // descriptor may stop at the PS button (13).
  static const uint8_t kButtonUsages[14] = {
      2, 3, 1, 4, 5, 6, 7, 8, 11, 12, 10, 9, 13, 14};
  for (uint8_t destination = 0; destination < 14; ++destination) {
    const uint8_t source = findButtonSource(layout, key.report_id,
                                            kButtonUsages[destination]);
    if (source == HID_MAPPING_SOURCE_NONE && (ds4 || destination < 13)) {
      return false;
    }
    profile.button_source[destination] = source;
  }
  // LX, LY, RX, RY from X, Y, Z, Rz; DS4 L2/R2 from Rx, Ry.
  static const uint8_t kAxisUsages[HID_MAPPING_AXIS_COUNT] = {
      0x30, 0x31, 0x32, 0x35, 0x33, 0x34};
  for (uint8_t destination = 0; destination < (ds4 ? 6 : 4); ++destination) {
    const uint8_t source = findAxisSource(layout, key.report_id,
                                          kAxisUsages[destination]);
    if (source == HID_MAPPING_SOURCE_NONE) return false;
    const HidDecodedField& field = layout.axes[source];
    profile.axis_source[destination] = source;
    // Both families idle their sticks at 0x80, as the native decoders assume.
    profile.axis_center[destination] = static_cast<uint16_t>(
        destination >= 4 ? field.logical_min
                         : (field.logical_min + field.logical_max + 1) / 2);
    if (destination >= 4) {
      profile.axis_flags[destination] = HID_MAPPING_AXIS_TRIGGER;
    }
  }
  if (!layout.has_hat || layout.hat.report_id != key.report_id) return false;
  profile.hat_source = 0;
  profile.layout = static_cast<uint8_t>(
      HID_MAPPING_LAYOUT_FOUR_FACE | HID_MAPPING_LAYOUT_HAS_SHOULDERS |
      (ds4 ? HID_MAPPING_LAYOUT_TRIGGER_ANALOG
           : HID_MAPPING_LAYOUT_TRIGGER_DIGITAL));
  profile.flags = HID_MAPPING_PROFILE_VALID |
                  HID_MAPPING_PROFILE_LAYOUT_CLASSIFIED;
  return true;
}

#endif  // !ARDUINO || ENABLE_INPUT_USB
