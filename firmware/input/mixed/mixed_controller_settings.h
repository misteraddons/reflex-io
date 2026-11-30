#pragma once

#include "../../product_config.h"

#if ADAPT_POLICY_MIXED_RETRO_INPUT

#include "../../core/controller_state.h"
#include "../../core/device_mode.h"

struct PerModeSettingsRecord;
class TurboController;

// Reuse the settings a family uses in single-input mode. Load once after
// selecting the pair or saving a port, so polling never reads flash records.
void refreshMixedControllerSettings(bool resetRuntime = false);
DeviceEnum mixedControllerMode(uint8_t port);
const PerModeSettingsRecord* mixedControllerSettings(uint8_t port);
const PerModeSettingsRecord* mixedControllerFrameSettings(const controller_state_t& frame);
const uint8_t* mixedControllerRemaps(uint8_t port);
TurboController& mixedControllerTurbo(uint8_t port);
uint8_t mixedControllerTriggerMode(uint8_t port);

#endif
