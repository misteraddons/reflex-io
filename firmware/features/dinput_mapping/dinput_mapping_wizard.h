#pragma once

#include "../../platform/button_handler.h"

extern bool hidMappingWizardActive;
bool hidMappingWizardPending();
bool restartHidMappingWizard(uint8_t device_index);
#if ADAPT_ARCADE_PLAYER_COUNT > 1
// The player whose pad is being taught or waits for it, 0xFF for none.
uint8_t hidMappingWizardPlayer();
#endif

// Returns true while the automatic generic-HID prompt/wizard owns the OLED and
// physical menu buttons.
bool handleHidMappingWizard(ButtonEvent modeEvent, ButtonEvent resetEvent);
void cancelHidMappingWizard();
