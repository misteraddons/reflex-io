#pragma once

#include "device_mode.h"

#if ADAPT_POLICY_MIXED_RETRO_INPUT
struct MixedPortSettings {
  DeviceEnum port[2] = {RZORD_AUTODETECT, RZORD_AUTODETECT};
};

MixedPortSettings readMixedPortSettings();
bool saveMixedPortSettings(const MixedPortSettings& settings);
#endif
