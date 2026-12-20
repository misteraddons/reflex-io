#include "../../../product_config.h"

#include "sdl_gamecontrollerdb.h"
#include "sdl_gamecontrollerdb_table_format.h"

#include <stddef.h>
#include <stdio.h>
#include <string.h>

#if defined(ADAPT_CAP_SDL_CONTROLLER_FLASH_TABLE) && \
    !defined(SDL_GAMECONTROLLERDB_HOST_TEST)
#include <hardware/regs/addressmap.h>
#include "../../../core/rp2040_update_rollback_format.h"
#endif

namespace {

constexpr uint8_t kSelectorNone = 0xFF;
constexpr uint8_t kSelectorAxis = 0x20;
constexpr uint8_t kSelectorAxisPositive = 0x40;
constexpr uint8_t kSelectorAxisNegative = 0x60;
constexpr uint8_t kSelectorInvert = 0x80;
constexpr uint8_t kSelectorKindMask = 0x60;
constexpr uint8_t kSelectorIndexMask = 0x0F;
constexpr uint8_t kBlockedMappingIndex = 0xFF;

constexpr uint8_t kDpadHat = 0x01;
constexpr uint8_t kDpadButton = 0x02;
constexpr uint8_t kDpadAxis = 0x04;

// Linux evdev public event codes used by the generic HID compatibility
// subset. The implementation is independent; no Linux driver source is
// compiled or vendored into the firmware.
constexpr uint16_t kEvdevBtnMisc = 0x100;
constexpr uint16_t kEvdevBtnMouse = 0x110;
constexpr uint16_t kEvdevBtnJoystick = 0x120;
constexpr uint16_t kEvdevBtnGamepad = 0x130;
constexpr uint16_t kEvdevBtnSelect = 0x13A;
constexpr uint16_t kEvdevBtnStart = 0x13B;
constexpr uint16_t kEvdevBtnTriggerHappy = 0x2C0;
constexpr uint16_t kEvdevKeyMax = 0x2FF;
constexpr uint32_t kHidGdPointer = 0x00010001;
constexpr uint32_t kHidGdMouse = 0x00010002;
constexpr uint32_t kHidGdJoystick = 0x00010004;
constexpr uint32_t kHidGdGamepad = 0x00010005;
constexpr uint16_t kHidGdStart = 0x003D;
constexpr uint16_t kHidGdSelect = 0x003E;

constexpr uint8_t kButtonDestinationCount = HID_MAPPING_BUTTON_COUNT;
constexpr uint8_t kAxisDestinationCount = HID_MAPPING_AXIS_COUNT;
constexpr uint8_t kDpadDestinationCount = 4;
constexpr uint8_t kSelectorCount = kButtonDestinationCount +
                                   kAxisDestinationCount +
                                   kDpadDestinationCount;

struct __attribute__((packed)) SdlGameControllerDbMapping {
  uint8_t selectors[kSelectorCount];
  uint8_t flags;
};

struct __attribute__((packed)) SdlGameControllerDbIdentity {
  uint16_t vid;
  uint16_t pid;
  uint8_t version_index;
  uint8_t mapping_index;
};

struct __attribute__((packed)) SdlGameControllerDbNameIdentity {
  uint16_t vid;
  uint16_t pid;
  uint8_t version_index;
  uint16_t name_offset;
};

static_assert(sizeof(SdlGameControllerDbMapping) == 30,
              "compact SDL mapping must remain 30 bytes");
static_assert(sizeof(SdlGameControllerDbIdentity) == 6,
              "compact SDL identity must remain 6 bytes");
static_assert(sizeof(SdlGameControllerDbNameIdentity) == 7,
              "compact SDL name identity must remain 7 bytes");

#if defined(ADAPT_CAP_SDL_CONTROLLER_IDENTITIES) || \
    defined(ADAPT_CAP_SDL_CONTROLLER_MAPPINGS) || \
    defined(SDL_GAMECONTROLLERDB_HOST_TEST)
#include "sdl_gamecontrollerdb_generated.inc"
#else
constexpr uint16_t kSdlGameControllerDbSourceRecords = 0;
constexpr uint16_t kSdlGameControllerDbCompatibleRecords = 0;
constexpr uint16_t kSdlGameControllerDbVersions[] = {0};
constexpr uint16_t kSdlGameControllerDbIdentityCount = 0;
constexpr uint16_t kSdlGameControllerDbVersionCount = 0;
constexpr uint16_t kSdlGameControllerDbMappingCount = 0;
constexpr uint16_t kSdlGameControllerDbBlockedIdentityCount = 0;
constexpr uint16_t kSdlGameControllerDbDeduplicatedPayloadCount = 0;
constexpr uint16_t kSdlGameControllerDbNamedIdentityCount = 0;
constexpr uint16_t kSdlGameControllerDbUniqueNameCount = 0;
constexpr uint16_t kSdlGameControllerDbNameBlobSize = 0;
constexpr uint8_t kSdlGameControllerDbNameBlob[] = {0};
constexpr char kSdlGameControllerDbSourceSha256[] = "";
#endif

static_assert(kSdlGameControllerDbMappingCount < kBlockedMappingIndex,
              "SDL mappings exceed the compact 8-bit index");
static_assert(kSdlGameControllerDbVersionCount <= 0x100,
              "SDL versions exceed the compact 8-bit dictionary");

// Where lookups read the rows: the arrays compiled in above (USB2DB15), or a
// validated table in flash (ADAPT_CAP_SDL_CONTROLLER_FLASH_TABLE, MODERN2USB).
// Both have the same record layout, so the search and decoder are shared.
struct TableView {
  const SdlGameControllerDbMapping* mappings;
  const SdlGameControllerDbIdentity* identities;
  const uint16_t* versions;
  const SdlGameControllerDbNameIdentity* name_identities;
  const uint8_t* name_blob;
  const char* source_sha256;
  uint16_t mapping_count;
  uint16_t identity_count;
  uint16_t version_count;
  uint16_t name_identity_count;
  uint16_t name_blob_size;
  uint16_t unique_name_count;
  uint16_t source_records;
  uint16_t compatible_records;
  uint16_t blocked_identities;
  uint16_t deduplicated_payloads;
};

#if defined(ADAPT_CAP_SDL_CONTROLLER_MAPPINGS) || \
    defined(SDL_GAMECONTROLLERDB_HOST_TEST)
constexpr const SdlGameControllerDbMapping* kEmbeddedMappings =
    kSdlGameControllerDbMappings;
constexpr const SdlGameControllerDbIdentity* kEmbeddedIdentities =
    kSdlGameControllerDbIdentities;
#else
constexpr const SdlGameControllerDbMapping* kEmbeddedMappings = nullptr;
constexpr const SdlGameControllerDbIdentity* kEmbeddedIdentities = nullptr;
#endif
#if defined(ADAPT_CAP_SDL_CONTROLLER_IDENTITIES) || \
    defined(ADAPT_CAP_SDL_CONTROLLER_MAPPINGS) || \
    defined(SDL_GAMECONTROLLERDB_HOST_TEST)
constexpr const SdlGameControllerDbNameIdentity* kEmbeddedNameIdentities =
    kSdlGameControllerDbNameIdentities;
#else
constexpr const SdlGameControllerDbNameIdentity* kEmbeddedNameIdentities =
    nullptr;
#endif

constexpr TableView kEmbeddedTable{
    kEmbeddedMappings,
    kEmbeddedIdentities,
    kSdlGameControllerDbVersions,
    kEmbeddedNameIdentities,
    kSdlGameControllerDbNameBlob,
    kSdlGameControllerDbSourceSha256,
    kSdlGameControllerDbMappingCount,
    kSdlGameControllerDbIdentityCount,
    kSdlGameControllerDbVersionCount,
    kSdlGameControllerDbNamedIdentityCount,
    kSdlGameControllerDbNameBlobSize,
    kSdlGameControllerDbUniqueNameCount,
    kSdlGameControllerDbSourceRecords,
    kSdlGameControllerDbCompatibleRecords,
    kSdlGameControllerDbBlockedIdentityCount,
    kSdlGameControllerDbDeduplicatedPayloadCount,
};

#if defined(ADAPT_CAP_SDL_CONTROLLER_FLASH_TABLE) || \
    defined(SDL_GAMECONTROLLERDB_HOST_TEST)
bool sectionFits(uint32_t offset, uint32_t length, uint32_t alignment,
                 uint32_t payloadEnd) {
  return offset >= sizeof(SdlGameControllerDbTableHeader) &&
         offset % alignment == 0 && offset <= payloadEnd &&
         length <= payloadEnd - offset;
}

// Accept a flash image only when every field matches this firmware's record
// layout and the CRC covers it, so a blank, torn or foreign region reads as no
// table rather than as rows.
bool parseTableImage(const uint8_t* image, uint32_t capacity, TableView& view) {
  SdlGameControllerDbTableHeader header;
  if (image == nullptr || capacity < sizeof(header) + sizeof(uint32_t) ||
      capacity > 0xFFFFu) {
    return false;
  }
  memcpy(&header, image, sizeof(header));
  if (header.magic != SDL_GAMECONTROLLERDB_TABLE_MAGIC ||
      header.schema != SDL_GAMECONTROLLERDB_TABLE_SCHEMA ||
      header.selector_count != kSelectorCount ||
      header.mapping_size != sizeof(SdlGameControllerDbMapping) ||
      header.identity_size != sizeof(SdlGameControllerDbIdentity) ||
      header.name_identity_size != sizeof(SdlGameControllerDbNameIdentity) ||
      header.total_size < sizeof(header) + sizeof(uint32_t) ||
      header.total_size > capacity ||
      header.mapping_count >= kBlockedMappingIndex ||
      header.version_count > 0x100 || header.name_blob_size == 0 ||
      header.source_sha256[SDL_GAMECONTROLLERDB_TABLE_SHA256_TEXT - 1] != '\0' ||
      header.overlay_sha256[SDL_GAMECONTROLLERDB_TABLE_SHA256_TEXT - 1] != '\0') {
    return false;
  }
  const uint32_t payloadEnd = header.total_size - sizeof(uint32_t);
  if (!sectionFits(header.mappings_offset,
                   uint32_t(header.mapping_count) *
                       sizeof(SdlGameControllerDbMapping),
                   4, payloadEnd) ||
      !sectionFits(header.identities_offset,
                   uint32_t(header.identity_count) *
                       sizeof(SdlGameControllerDbIdentity),
                   4, payloadEnd) ||
      !sectionFits(header.versions_offset,
                   uint32_t(header.version_count) * sizeof(uint16_t), 4,
                   payloadEnd) ||
      !sectionFits(header.name_identities_offset,
                   uint32_t(header.name_identity_count) *
                       sizeof(SdlGameControllerDbNameIdentity),
                   4, payloadEnd) ||
      !sectionFits(header.name_blob_offset, header.name_blob_size, 4,
                   payloadEnd) ||
      image[header.name_blob_offset + header.name_blob_size - 1] != 0) {
    return false;
  }
  uint32_t storedCrc = 0;
  memcpy(&storedCrc, image + payloadEnd, sizeof(storedCrc));
  if (hidDescriptorCrc32(image, static_cast<uint16_t>(payloadEnd)) !=
      storedCrc) {
    return false;
  }
  view = TableView{
      reinterpret_cast<const SdlGameControllerDbMapping*>(
          image + header.mappings_offset),
      reinterpret_cast<const SdlGameControllerDbIdentity*>(
          image + header.identities_offset),
      reinterpret_cast<const uint16_t*>(image + header.versions_offset),
      reinterpret_cast<const SdlGameControllerDbNameIdentity*>(
          image + header.name_identities_offset),
      image + header.name_blob_offset,
      reinterpret_cast<const char*>(
          image + offsetof(SdlGameControllerDbTableHeader, source_sha256)),
      header.mapping_count,
      header.identity_count,
      header.version_count,
      header.name_identity_count,
      header.name_blob_size,
      header.unique_name_count,
      header.source_records,
      header.compatible_records,
      header.blocked_identities,
      header.deduplicated_payloads,
  };
  return true;
}
#endif

#if defined(SDL_GAMECONTROLLERDB_HOST_TEST)
TableView hostFlashTable{};
const TableView* hostTable = &kEmbeddedTable;
const TableView& table() { return *hostTable; }
#elif defined(ADAPT_CAP_SDL_CONTROLLER_FLASH_TABLE)
// Empty until sdlGameControllerDbInit() accepts the flash copy on core 0,
// before the USB host starts on core 1; it never changes after that.
TableView flashTable{};
const TableView& table() { return flashTable; }
#else
constexpr const TableView& table() { return kEmbeddedTable; }
#endif

uint16_t identityVersion(const SdlGameControllerDbIdentity& identity) {
  const TableView& rows = table();
  return identity.version_index < rows.version_count
      ? rows.versions[identity.version_index]
      : 0xFFFF;
}

int compareIdentity(const SdlGameControllerDbIdentity& candidate,
                    uint16_t vid, uint16_t pid, uint16_t version) {
  if (candidate.vid != vid) return candidate.vid < vid ? -1 : 1;
  if (candidate.pid != pid) return candidate.pid < pid ? -1 : 1;
  const uint16_t candidateVersion = identityVersion(candidate);
  if (candidateVersion != version) {
    return candidateVersion < version ? -1 : 1;
  }
  return 0;
}

const SdlGameControllerDbIdentity* findIdentity(uint16_t vid, uint16_t pid,
                                                uint16_t version) {
#if defined(ADAPT_CAP_SDL_CONTROLLER_MAPPINGS) || \
    defined(ADAPT_CAP_SDL_CONTROLLER_FLASH_TABLE) || \
    defined(SDL_GAMECONTROLLERDB_HOST_TEST)
  const TableView& rows = table();
  size_t low = 0;
  size_t high = rows.identity_count;
  while (low < high) {
    const size_t middle = low + (high - low) / 2;
    const int comparison = compareIdentity(
        rows.identities[middle], vid, pid, version);
    if (comparison < 0) {
      low = middle + 1;
    } else {
      high = middle;
    }
  }
  if (low < rows.identity_count &&
      compareIdentity(rows.identities[low], vid, pid, version) == 0) {
    return &rows.identities[low];
  }
#else
  (void)vid;
  (void)pid;
  (void)version;
#endif
  return nullptr;
}

const SdlGameControllerDbNameIdentity* findNameIdentity(
    uint16_t vid, uint16_t pid, uint16_t version) {
#if defined(ADAPT_CAP_SDL_CONTROLLER_IDENTITIES) || \
    defined(ADAPT_CAP_SDL_CONTROLLER_FLASH_TABLE) || \
    defined(SDL_GAMECONTROLLERDB_HOST_TEST)
  const TableView& rows = table();
  size_t low = 0;
  size_t high = rows.name_identity_count;
  while (low < high) {
    const size_t middle = low + (high - low) / 2;
    const SdlGameControllerDbNameIdentity& candidate =
        rows.name_identities[middle];
    int comparison = 0;
    if (candidate.vid != vid) {
      comparison = candidate.vid < vid ? -1 : 1;
    } else if (candidate.pid != pid) {
      comparison = candidate.pid < pid ? -1 : 1;
    } else {
      const uint16_t candidateVersion =
          candidate.version_index < rows.version_count
              ? rows.versions[candidate.version_index]
              : 0xFFFF;
      if (candidateVersion != version) {
        comparison = candidateVersion < version ? -1 : 1;
      }
    }
    if (comparison < 0) low = middle + 1;
    else high = middle;
  }
  if (low < rows.name_identity_count) {
    const SdlGameControllerDbNameIdentity& candidate =
        rows.name_identities[low];
    const uint16_t candidateVersion =
        candidate.version_index < rows.version_count
            ? rows.versions[candidate.version_index]
            : 0xFFFF;
    if (candidate.vid == vid && candidate.pid == pid &&
        candidateVersion == version) {
      return &candidate;
    }
  }
#else
  (void)vid;
  (void)pid;
  (void)version;
#endif
  return nullptr;
}

bool linuxEvdevButtonCode(const HidDecodedField& field, uint16_t& code) {
  if (field.usage_page == 0x01 && field.usage == kHidGdStart) {
    code = kEvdevBtnStart;
    return true;
  }
  if (field.usage_page == 0x01 && field.usage == kHidGdSelect) {
    code = kEvdevBtnSelect;
    return true;
  }
  if (field.usage_page != 0x09 || field.usage == 0) return false;

  uint32_t mapped = static_cast<uint32_t>(field.usage - 1u);
  switch (field.application) {
    case kHidGdMouse:
    case kHidGdPointer:
      mapped += kEvdevBtnMouse;
      break;
    case kHidGdJoystick:
      mapped += mapped <= 0x0Fu
          ? kEvdevBtnJoystick
          : kEvdevBtnTriggerHappy - 0x10u;
      break;
    case kHidGdGamepad:
      mapped += mapped <= 0x0Fu
          ? kEvdevBtnGamepad
          : kEvdevBtnTriggerHappy - 0x10u;
      break;
    default:
      switch (field.physical) {
        case kHidGdMouse:
        case kHidGdPointer: mapped += kEvdevBtnMouse; break;
        case kHidGdJoystick: mapped += kEvdevBtnJoystick; break;
        case kHidGdGamepad: mapped += kEvdevBtnGamepad; break;
        default: mapped += kEvdevBtnMisc; break;
      }
      break;
  }
  if (mapped >= kEvdevKeyMax) return false;
  code = static_cast<uint16_t>(mapped);
  return true;
}

bool linuxSdlButtonBefore(uint16_t leftCode, uint16_t rightCode) {
  // SDL2 enumerates joystick-class keys first, then lower keyboard/misc keys.
  const bool leftJoystick = leftCode >= kEvdevBtnJoystick;
  const bool rightJoystick = rightCode >= kEvdevBtnJoystick;
  if (leftJoystick != rightJoystick) return leftJoystick;
  return leftCode < rightCode;
}

uint8_t findLinuxButtonSource(const HidDescriptorLayout& layout,
                              uint8_t reportId, uint8_t linuxIndex) {
  uint8_t ordered[HID_DECODED_BUTTON_COUNT] = {};
  uint16_t codes[HID_DECODED_BUTTON_COUNT] = {};
  uint8_t count = 0;
  for (uint8_t source = 0; source < layout.button_count; ++source) {
    if (layout.buttons[source].report_id != reportId) continue;
    uint16_t code = 0;
    if (!linuxEvdevButtonCode(layout.buttons[source], code)) return HID_MAPPING_SOURCE_NONE;
    for (uint8_t existing = 0; existing < count; ++existing) {
      if (codes[existing] == code) {
        // Linux collision resolution and device quirks are outside this
        // compatibility subset; ambiguous candidates require confirmation.
        return HID_MAPPING_SOURCE_NONE;
      }
    }
    uint8_t insertion = count;
    while (insertion > 0 &&
           linuxSdlButtonBefore(code, codes[insertion - 1])) {
      ordered[insertion] = ordered[insertion - 1];
      codes[insertion] = codes[insertion - 1];
      --insertion;
    }
    ordered[insertion] = source;
    codes[insertion] = code;
    ++count;
  }
  return linuxIndex < count ? ordered[linuxIndex] : HID_MAPPING_SOURCE_NONE;
}

uint16_t linuxAxisOrder(const HidDecodedField& field) {
  // SDL aN follows ascending Linux evdev ABS codes. Unknown codes sort last
  // and will still fail if a selected index cannot be represented raw.
  if (field.usage_page == 0x01 && field.usage >= 0x30 && field.usage <= 0x38) {
    return static_cast<uint16_t>(field.usage - 0x30);
  }
  if (field.usage_page == 0x02) {
    switch (field.usage) {
      case 0xBB: return 0x06;  // ABS_THROTTLE
      case 0xBA: return 0x07;  // ABS_RUDDER
      case 0xC8: return 0x08;  // ABS_WHEEL
      case 0xC4: return 0x09;  // ABS_GAS
      case 0xC5: return 0x0A;  // ABS_BRAKE
      default: break;
    }
  }
  return 0xFFFF;
}

bool axisBefore(const HidDecodedField& left, const HidDecodedField& right) {
  const uint16_t leftOrder = linuxAxisOrder(left);
  const uint16_t rightOrder = linuxAxisOrder(right);
  if (leftOrder != rightOrder) return leftOrder < rightOrder;
  return left.bit_offset < right.bit_offset;
}

uint8_t findLinuxAxisSource(const HidDescriptorLayout& layout,
                            uint8_t reportId, uint8_t linuxIndex) {
  uint8_t ordered[HID_DECODED_AXIS_COUNT] = {};
  uint8_t count = 0;
  for (uint8_t source = 0; source < layout.axis_count; ++source) {
    if (layout.axes[source].report_id != reportId) continue;
    if (linuxAxisOrder(layout.axes[source]) == 0xFFFF) return HID_MAPPING_SOURCE_NONE;
    uint8_t insertion = count;
    while (insertion > 0 &&
           axisBefore(layout.axes[source],
                      layout.axes[ordered[insertion - 1]])) {
      ordered[insertion] = ordered[insertion - 1];
      --insertion;
    }
    ordered[insertion] = source;
    ++count;
  }
  return linuxIndex < count ? ordered[linuxIndex] : HID_MAPPING_SOURCE_NONE;
}

bool selectorIsAxis(uint8_t selector) {
  const uint8_t kind = selector & kSelectorKindMask;
  return selector != kSelectorNone &&
         (kind == kSelectorAxis || kind == kSelectorAxisPositive ||
          kind == kSelectorAxisNegative);
}

uint16_t defaultAxisBaseline(const HidDecodedField& field, uint8_t selector,
                             bool trigger) {
  const bool invert = (selector & kSelectorInvert) != 0;
  const uint8_t kind = selector & kSelectorKindMask;
  int32_t baseline = field.logical_min +
      (field.logical_max - field.logical_min) / 2;
  if (trigger && kind == kSelectorAxis) {
    baseline = invert ? field.logical_max : field.logical_min;
  }
  return static_cast<uint16_t>(baseline);
}

bool buildProfileFromMapping(const SdlGameControllerDbMapping& mapping,
                             const HidDescriptorLayout& layout,
                             const HidMappingProfileKey& key,
                             HidMappingProfile& profile) {
  hidMappingProfileInitialize(profile, key);
  profile.layout = HID_MAPPING_LAYOUT_FOUR_FACE;

  for (uint8_t destination = 0; destination < kButtonDestinationCount;
       ++destination) {
    const uint8_t selector = mapping.selectors[destination];
    if (selector == kSelectorNone) continue;
    if (selector >= 32) return false;
    const uint8_t source = findLinuxButtonSource(
        layout, key.report_id, selector);
    if (source == HID_MAPPING_SOURCE_NONE) return false;
    profile.button_source[destination] = source;
  }

  const uint8_t axisOffset = kButtonDestinationCount;
  for (uint8_t destination = 0; destination < kAxisDestinationCount;
       ++destination) {
    const uint8_t selector = mapping.selectors[axisOffset + destination];
    if (selector == kSelectorNone) continue;
    if (!selectorIsAxis(selector)) return false;
    const uint8_t source = findLinuxAxisSource(
        layout, key.report_id, selector & kSelectorIndexMask);
    if (source == HID_MAPPING_SOURCE_NONE) return false;
    profile.axis_source[destination] = source;
    const bool invert = (selector & kSelectorInvert) != 0 ||
        (selector & kSelectorKindMask) == kSelectorAxisNegative;
    if (invert) profile.axis_flags[destination] |= HID_MAPPING_AXIS_INVERT;
    if (destination >= 4) {
      profile.axis_flags[destination] |= HID_MAPPING_AXIS_TRIGGER;
    }
    profile.axis_center[destination] = defaultAxisBaseline(
        layout.axes[source], selector, destination >= 4);
  }

  const uint8_t dpadOffset = axisOffset + kAxisDestinationCount;
  if (mapping.flags & kDpadHat) {
    if (!layout.has_hat || layout.hat.report_id != key.report_id) return false;
    profile.hat_source = 0;
  } else if (mapping.flags & kDpadButton) {
    for (uint8_t direction = 0; direction < kDpadDestinationCount; ++direction) {
      const uint8_t selector = mapping.selectors[dpadOffset + direction];
      if (selector == kSelectorNone) continue;
      if (selector >= 32) return false;
      const uint8_t source = findLinuxButtonSource(
          layout, key.report_id, selector);
      if (source == HID_MAPPING_SOURCE_NONE) return false;
      hidMappingProfileSetButtonDpadSource(profile, direction, source);
    }
  } else if (mapping.flags & kDpadAxis) {
    for (uint8_t direction = 0; direction < kDpadDestinationCount; ++direction) {
      const uint8_t selector = mapping.selectors[dpadOffset + direction];
      if (selector == kSelectorNone) continue;
      if (!selectorIsAxis(selector)) return false;
      const uint8_t source = findLinuxAxisSource(
          layout, key.report_id, selector & kSelectorIndexMask);
      if (source == HID_MAPPING_SOURCE_NONE) return false;
      bool positive = (selector & kSelectorKindMask) == kSelectorAxisPositive;
      if (selector & kSelectorInvert) positive = !positive;
      hidMappingProfileSetAxisDpadSource(profile, direction, source, positive);
    }
  }

  // SDL names the semantic destinations. Preserve those capabilities in the
  // temporary profile so the OLED classifier can distinguish digital L2/R2
  // buttons from analog LT/RT axes before asking the user to confirm it.
  const bool hasShoulders =
      profile.button_source[4] != HID_MAPPING_SOURCE_NONE ||
      profile.button_source[5] != HID_MAPPING_SOURCE_NONE;
  const bool hasDigitalTriggers =
      profile.button_source[6] != HID_MAPPING_SOURCE_NONE ||
      profile.button_source[7] != HID_MAPPING_SOURCE_NONE;
  const bool hasAnalogTriggers =
      profile.axis_source[4] != HID_MAPPING_SOURCE_NONE ||
      profile.axis_source[5] != HID_MAPPING_SOURCE_NONE;
  const bool hasGrips =
      profile.button_source[17] != HID_MAPPING_SOURCE_NONE ||
      profile.button_source[18] != HID_MAPPING_SOURCE_NONE;
  profile.layout = static_cast<uint8_t>(
      HID_MAPPING_LAYOUT_FOUR_FACE |
      (hasShoulders ? HID_MAPPING_LAYOUT_HAS_SHOULDERS : 0) |
      (hasAnalogTriggers ? HID_MAPPING_LAYOUT_TRIGGER_ANALOG
                         : hasDigitalTriggers
                         ? HID_MAPPING_LAYOUT_TRIGGER_DIGITAL : 0) |
      (hasGrips ? HID_MAPPING_LAYOUT_HAS_GRIPS : 0));
  return true;
}

}  // namespace

bool hidBuildSdlGameControllerDbMappingProfile(
    const HidDescriptorLayout& layout,
    const HidMappingProfileKey& key,
    HidMappingProfile& profile) {
#if defined(ADAPT_CAP_SDL_CONTROLLER_MAPPINGS) || \
    defined(ADAPT_CAP_SDL_CONTROLLER_FLASH_TABLE) || \
    defined(SDL_GAMECONTROLLERDB_HOST_TEST)
  if (!layout.valid || key.transport != HID_MAPPING_TRANSPORT_USB ||
      key.vid == 0 || key.pid == 0) {
    return false;
  }

  const SdlGameControllerDbIdentity* identity = findIdentity(
      key.vid, key.pid, key.bcd_device);
  if (identity != nullptr && identity->mapping_index == kBlockedMappingIndex) {
    return false;
  }
  if (identity == nullptr && key.bcd_device != 0) {
    identity = findIdentity(key.vid, key.pid, 0);
  }
  const TableView& rows = table();
  if (identity == nullptr || identity->mapping_index == kBlockedMappingIndex ||
      identity->mapping_index >= rows.mapping_count) {
    return false;
  }
  return buildProfileFromMapping(
      rows.mappings[identity->mapping_index], layout, key, profile);
#else
  (void)layout;
  (void)key;
  (void)profile;
  return false;
#endif
}

const char* sdlGameControllerDbName(uint16_t vid, uint16_t pid,
                                    uint16_t bcd_device) {
  if (vid == 0 || pid == 0) return nullptr;
  const SdlGameControllerDbNameIdentity* identity =
      findNameIdentity(vid, pid, bcd_device);
  if (identity == nullptr && bcd_device != 0) {
    identity = findNameIdentity(vid, pid, 0);
  }
  const TableView& rows = table();
  if (identity == nullptr || identity->name_offset >= rows.name_blob_size) {
    return nullptr;
  }
  return reinterpret_cast<const char*>(&rows.name_blob[identity->name_offset]);
}

void sdlGameControllerDbInit() {
#if defined(ADAPT_CAP_SDL_CONTROLLER_FLASH_TABLE) && \
    !defined(SDL_GAMECONTROLLERDB_HOST_TEST)
  TableView view{};
  if (parseTableImage(
          reinterpret_cast<const uint8_t*>(
              XIP_BASE + MODERN2USB_RP2040_SDL_TABLE_OFFSET),
          MODERN2USB_RP2040_SDL_TABLE_SIZE, view)) {
    flashTable = view;
    __sync_synchronize();
  }
#endif
}

#if defined(SDL_GAMECONTROLLERDB_HOST_TEST)
bool sdlGameControllerDbHostUseTableImage(const uint8_t* image,
                                          uint32_t capacity) {
  if (image == nullptr) {
    hostTable = &kEmbeddedTable;
    return true;
  }
  TableView view{};
  if (!parseTableImage(image, capacity, view)) return false;
  hostFlashTable = view;
  hostTable = &hostFlashTable;
  return true;
}

bool sdlGameControllerDbHostMappingRecord(uint16_t vid, uint16_t pid,
                                          uint16_t version, uint8_t* record,
                                          size_t capacity) {
  const SdlGameControllerDbIdentity* identity = findIdentity(vid, pid, version);
  const TableView& rows = table();
  if (identity == nullptr || record == nullptr ||
      capacity < sizeof(SdlGameControllerDbMapping)) {
    return false;
  }
  if (identity->mapping_index >= rows.mapping_count) {
    memset(record, 0xFF, sizeof(SdlGameControllerDbMapping));
    return true;
  }
  memcpy(record, &rows.mappings[identity->mapping_index],
         sizeof(SdlGameControllerDbMapping));
  return true;
}
#endif


namespace {

// The destination order the generator writes and the parser reads
// (BUTTON_DESTINATIONS in tools/generate_sdl_gamecontrollerdb.py), so a
// cached line imports back into the same destinations. USB2DB15 teaches
// C/Z into 14/15 and GL/GR into 17/18, which that table names
// paddle1/paddle2 and paddle4/touchpad.
const char* const kButtonNames[HID_MAPPING_BUTTON_COUNT] = {
    "a", "b", "x", "y", "leftshoulder", "rightshoulder", "lefttrigger",
    "righttrigger", "leftstick", "rightstick", "start", "back", "guide",
    "misc1", "paddle1", "paddle2", "paddle3", "paddle4", "touchpad",
};
const char* const kAxisNames[HID_MAPPING_AXIS_COUNT] = {
    "leftx", "lefty", "rightx", "righty", "lefttrigger", "righttrigger",
};
const char* const kDpadNames[4] = {"dpup", "dpdown", "dpright", "dpleft"};

// Inverse of findLinuxButtonSource: which bN names this HID field.
uint8_t linuxIndexForButtonSource(const HidDescriptorLayout& layout,
                                  uint8_t reportId, uint8_t source) {
  for (uint8_t index = 0; index < HID_DECODED_BUTTON_COUNT; ++index) {
    const uint8_t candidate = findLinuxButtonSource(layout, reportId, index);
    if (candidate == HID_MAPPING_SOURCE_NONE) break;
    if (candidate == source) return index;
  }
  return HID_MAPPING_SOURCE_NONE;
}

uint8_t linuxIndexForAxisSource(const HidDescriptorLayout& layout,
                                uint8_t reportId, uint8_t source) {
  for (uint8_t index = 0; index < HID_DECODED_AXIS_COUNT; ++index) {
    const uint8_t candidate = findLinuxAxisSource(layout, reportId, index);
    if (candidate == HID_MAPPING_SOURCE_NONE) break;
    if (candidate == source) return index;
  }
  return HID_MAPPING_SOURCE_NONE;
}

// One "name:selector," pair, or nothing when the field cannot be named.
bool appendField(char* out, size_t capacity, size_t& length,
                 const char* name, char kind, uint8_t index,
                 uint8_t hatBit = 0, char half = '\0', bool invert = false) {
  char piece[40];
  int written = 0;
  if (kind == 'h') {
    written = snprintf(piece, sizeof(piece), "%s:h0.%u,", name,
                       (unsigned)hatBit);
  } else {
    written = snprintf(piece, sizeof(piece), "%s:%s%c%u%s,", name,
                       half == '+' ? "+" : half == '-' ? "-" : "", kind,
                       (unsigned)index, invert ? "~" : "");
  }
  if (written <= 0 || (size_t)written >= sizeof(piece) ||
      length + (size_t)written >= capacity) return false;
  memcpy(out + length, piece, (size_t)written);
  length += (size_t)written;
  return true;
}

}  // namespace

size_t sdlGameControllerDbFormatMapping(const HidDescriptorLayout& layout,
                                        const HidMappingProfileKey& key,
                                        const HidMappingProfile& profile,
                                        const char* name,
                                        char* out, size_t capacity) {
  if (out == nullptr || capacity == 0) return 0;
  out[0] = '\0';
  if (!layout.valid) return 0;

  // SDL's GUID: bus, vendor, product and version, each byte swapped and
  // padded, exactly as MiSTer and SDL compose it for a USB device.
  const uint16_t bus = 0x0003;
  char head[80];
  int written = snprintf(head, sizeof(head),
                         "%04x0000%04x0000%04x0000%04x0000,%s,",
                         (unsigned)((bus << 8 | bus >> 8) & 0xFFFF),
                         (unsigned)((key.vid << 8 | key.vid >> 8) & 0xFFFF),
                         (unsigned)((key.pid << 8 | key.pid >> 8) & 0xFFFF),
                         (unsigned)((key.bcd_device << 8 | key.bcd_device >> 8) & 0xFFFF),
                         name != nullptr && name[0] != '\0' ? name : "Reflex Adapt stick");
  if (written <= 0 || (size_t)written >= sizeof(head) ||
      (size_t)written >= capacity) return 0;
  memcpy(out, head, (size_t)written);
  size_t length = (size_t)written;

  for (uint8_t destination = 0; destination < HID_MAPPING_BUTTON_COUNT;
       ++destination) {
    const uint8_t source = profile.button_source[destination];
    if (source == HID_MAPPING_SOURCE_NONE) continue;
    const uint8_t index = linuxIndexForButtonSource(layout, key.report_id, source);
    if (index == HID_MAPPING_SOURCE_NONE) return 0;
    if (!appendField(out, capacity, length, kButtonNames[destination], 'b', index)) {
      return 0;
    }
  }

  for (uint8_t destination = 0; destination < HID_MAPPING_AXIS_COUNT;
       ++destination) {
    const uint8_t source = profile.axis_source[destination];
    if (source == HID_MAPPING_SOURCE_NONE) continue;
    const uint8_t index = linuxIndexForAxisSource(layout, key.report_id, source);
    if (index == HID_MAPPING_SOURCE_NONE) return 0;
    const bool invert = (profile.axis_flags[destination] & HID_MAPPING_AXIS_INVERT) != 0;
    const HidDecodedField& field = layout.axes[source];
    const uint16_t endpoint = static_cast<uint16_t>(invert ? field.logical_max : field.logical_min);
    const bool halfTrigger = destination >= 4 &&
        (profile.axis_flags[destination] & HID_MAPPING_AXIS_TRIGGER) != 0 &&
        profile.axis_center[destination] != endpoint;
    if (!appendField(out, capacity, length, kAxisNames[destination], 'a', index,
                     0, halfTrigger ? (invert ? '-' : '+') : '\0',
                     invert && !halfTrigger)) {
      return 0;
    }
  }

  // Preserve taught sources even when the descriptor also declares an idle hat.
  if (profile.flags & HID_MAPPING_PROFILE_BUTTON_DPAD) {
    for (uint8_t direction = 0; direction < 4; ++direction) {
      const uint8_t source =
          hidMappingProfileButtonDpadSource(profile, direction);
      if (source == HID_MAPPING_SOURCE_NONE) continue;
      const uint8_t index =
          linuxIndexForButtonSource(layout, key.report_id, source);
      if (index == HID_MAPPING_SOURCE_NONE) return 0;
      if (!appendField(out, capacity, length, kDpadNames[direction], 'b', index)) {
        return 0;
      }
    }
  } else if (profile.flags & HID_MAPPING_PROFILE_AXIS_DPAD) {
    for (uint8_t direction = 0; direction < 4; ++direction) {
      const uint8_t source = hidMappingProfileAxisDpadSource(profile, direction);
      if (source == HID_MAPPING_SOURCE_NONE) continue;
      const uint8_t index = linuxIndexForAxisSource(layout, key.report_id, source);
      if (index == HID_MAPPING_SOURCE_NONE ||
          !appendField(out, capacity, length, kDpadNames[direction], 'a', index,
                       0, hidMappingProfileAxisDpadPositive(profile, direction) ? '+' : '-')) {
        return 0;
      }
    }
  } else if (profile.hat_source != HID_MAPPING_SOURCE_NONE && layout.has_hat &&
             layout.hat.report_id == key.report_id) {
    static const uint8_t kHatBits[4] = {1, 4, 2, 8};  // up, down, right, left
    for (uint8_t direction = 0; direction < 4; ++direction) {
      if (!appendField(out, capacity, length, kDpadNames[direction], 'h', 0,
                       kHatBits[direction])) {
        return 0;
      }
    }
  }

  // Discrete HID direction usages have no portable raw SDL selector.
  // Refuse a partial line; the contribution still retains the exact profile.
  if (!(profile.flags & (HID_MAPPING_PROFILE_BUTTON_DPAD | HID_MAPPING_PROFILE_AXIS_DPAD)) &&
      profile.hat_source == HID_MAPPING_SOURCE_NONE && layout.dpad_mask != 0) return 0;
  const char* tail = "platform:Linux,";
  const size_t tailLength = strlen(tail);
  if (length + tailLength >= capacity) return 0;
  memcpy(out + length, tail, tailLength);
  length += tailLength;
  out[length] = '\0';
  return length;
}
SdlGameControllerDbStats sdlGameControllerDbStats() {
  const TableView& rows = table();
  return {
      rows.source_records,
      rows.compatible_records,
      rows.identity_count,
      rows.mapping_count,
      rows.blocked_identities,
      rows.deduplicated_payloads,
      rows.name_identity_count,
      rows.unique_name_count,
  };
}

const char* sdlGameControllerDbSourceSha256() {
  // No table (MODERN2USB before its flash copy is accepted) reads as "".
  const char* sha = table().source_sha256;
  return sha != nullptr ? sha : "";
}
