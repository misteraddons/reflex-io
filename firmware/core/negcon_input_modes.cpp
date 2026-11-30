#include <Arduino.h>

#include "negcon_input_modes.h"
#if ADAPT_POLICY_MIXED_RETRO_INPUT
#include "../input/mixed/mixed_controller_settings.h"
#include "settings_store.h"
#endif

#ifdef ENABLE_INPUT_PSX
uint8_t __not_in_flash_func(triggerModeForFrame)(const controller_state_t& frame) {
#if ADAPT_POLICY_MIXED_RETRO_INPUT
  if (const auto* settings = mixedControllerFrameSettings(frame)) return settings->trigger_mode;
#endif
  return triggerModeForModeAndFrame(deviceMode, trigger_mode, frame);
}
#endif
