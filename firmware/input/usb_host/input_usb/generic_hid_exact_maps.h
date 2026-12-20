#pragma once

#include "hid_descriptor_decoder.h"

// Builds a curated profile captured with hid_compat_dev.py or converted from a
// USB2DB15 teach export (usb2db15_exact_map_contribution.py), keyed by the
// complete raw HID identity. Lookup is non-mutating when no entry matches.
bool hidBuildGenericHidExactMapProfile(
    const HidMappingProfileKey& key, HidMappingProfile& profile);

