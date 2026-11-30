#pragma once

#include "../product_config.h"
#include "../firmware_platform_config.h"

#if ADAPT_POLICY_FIXED_HOTKEY_ASSIGNMENTS && defined(USE_I2C_DISPLAY)
#include "menu_input.h"
#include "../core/start_shortcuts.h"

bool handleStartShortcutsPage(const MenuControllerInput& ctrl, bool select,
                              uint8_t selected, uint8_t scroll, bool bottomRight);
void openStartShortcutsPage();
void drawStartShortcutArrow(start_shortcuts::Gesture gesture, uint8_t col, uint8_t row);
#endif
