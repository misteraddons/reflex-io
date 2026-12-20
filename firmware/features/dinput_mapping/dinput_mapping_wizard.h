#pragma once

#include "../../platform/button_handler.h"

extern bool hidMappingWizardActive;
bool hidMappingWizardPending();
bool restartHidMappingWizard(uint8_t device_index);

// Returns true while the automatic generic-HID prompt/wizard owns the OLED and
// physical menu buttons.
bool handleHidMappingWizard(ButtonEvent modeEvent, ButtonEvent resetEvent);
void cancelHidMappingWizard();
