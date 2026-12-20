#pragma once

#include "../../../input/jvs/jvs_analog_config.h"
#include "../../../input/jvs/jvs_panel_map.h"

inline void productAdjustBootConfiguration(
    DeviceEnum&, DeviceEnum&, outputMode_t&) {}

inline void productInitializeOutputTransport(uint8_t, uint8_t) {}

inline uint16_t productStorageRequiredEnd(uint16_t currentEnd) {
  // The Learn Panel record follows the JVS Analog record.
  return max(currentEnd, max(jvsAnalogStorageRequiredEnd(),
                             jvsPanelStorageRequiredEnd()));
}

inline void productPreparePersistentStorage() {}

inline bool productClearPersistentStorage() { return true; }
