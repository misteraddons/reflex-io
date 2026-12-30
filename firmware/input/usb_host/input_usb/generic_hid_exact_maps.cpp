// The generated table and the kept flags below depend on capabilities. Without
// this include the guarded entries and flag would drop out silently. It comes
// first so input_usb.h sees the same capabilities as in input_usb.cpp.
#include "../../../product_config.h"
#include "generic_hid_exact_maps.h"

#include <stddef.h>
#include <string.h>

namespace {

struct __attribute__((packed)) GenericHidExactMapEntry {
  uint32_t descriptor_crc32;
  uint16_t vid;
  uint16_t pid;
  uint16_t bcd_device;
  uint8_t interface_number;
  uint8_t report_id;
  uint8_t profile_payload[sizeof(HidMappingProfile) -
                          sizeof(HidMappingProfileKey)];
};

#if defined(GENERIC_HID_EXACT_MAPS_TABLE_HEADER)
// Host tests compile a table generated from fixture exact_maps.json files.
#include GENERIC_HID_EXACT_MAPS_TABLE_HEADER
#elif defined(GENERIC_HID_EXACT_MAPS_HOST_TEST)
constexpr GenericHidExactMapEntry kGenericHidExactMaps[] = {
    {
        0xA1B2C3D4u, 0x0079, 0x0006, 0x0100, 2, 7,
        {
            0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
            0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15,
            16, 17, 18,
            0, 1, 2, 3, 4, 5,
            0, 0, 0, 0, 0, 0,
            0, HID_MAPPING_LAYOUT_FOUR_FACE, HID_MAPPING_PROFILE_VALID, 0,
        },
    },
};
constexpr size_t kGenericHidExactMapCount = 1;
#else
#include "generic_hid_exact_maps_generated.inc"
#endif

bool keyMatches(const GenericHidExactMapEntry& entry,
                const HidMappingProfileKey& key) {
  // interface_number is left out on purpose. TinyUSB counts HID instances over
  // all devices, so it is 0 only for the first pad plugged in. The descriptor
  // CRC and report ID identify the pad, as in stablePersonalityMatches().
  return entry.descriptor_crc32 == key.descriptor_crc32 &&
         entry.vid == key.vid && entry.pid == key.pid &&
         entry.bcd_device == key.bcd_device &&
         entry.report_id == key.report_id;
}

}  // namespace

bool hidBuildGenericHidExactMapProfile(
    const HidMappingProfileKey& key, HidMappingProfile& profile) {
  for (size_t index = 0; index < kGenericHidExactMapCount; ++index) {
    const GenericHidExactMapEntry& entry = kGenericHidExactMaps[index];
    if (!keyMatches(entry, key)) continue;

    hidMappingProfileInitialize(profile, key);
    memcpy(reinterpret_cast<uint8_t*>(&profile) +
               sizeof(HidMappingProfileKey),
           entry.profile_payload, sizeof(entry.profile_payload));
    profile.key = key;
    profile.flags &= static_cast<uint8_t>(
        HID_MAPPING_PROFILE_VALID | HID_MAPPING_PROFILE_BUTTON_DPAD |
        HID_MAPPING_PROFILE_AXIS_DPAD |
        HID_MAPPING_PROFILE_LAYOUT_CLASSIFIED
#if defined(ADAPT_CAP_ARCADE_MAPPING_SESSION)
        // The arcade session takes movement from a teach's directions only
        // when this flag is set, so a map promoted from a teach keeps it.
        | HID_MAPPING_PROFILE_DIRECTIONS_TAUGHT
#endif
        );
    profile.flags |= static_cast<uint8_t>(
        HID_MAPPING_PROFILE_VALID | HID_MAPPING_PROFILE_LAYOUT_CLASSIFIED);
    profile.order = 0;
    return true;
  }
  return false;
}

