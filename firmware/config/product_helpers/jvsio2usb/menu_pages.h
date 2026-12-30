#pragma once

#include "../../../menu/menu_jvs_output_status.h"
inline bool productMenuPageActive() { return jvsOutputStatusActive(); }
inline void closeProductMenuPage() { closeJvsOutputStatus(); }
inline bool finishProductMenuPageForHold(bool, bool&) { return true; }
inline bool handleProductMenuPage(const MenuControllerInput& ctrl, bool nav, bool change,
                                  uint8_t selected, uint8_t scroll, bool bottom) {
  return handleJvsOutputStatus(ctrl, nav, change, selected, scroll, bottom);
}
inline void openProductMenuPage(uint8_t) { openJvsOutputStatus(); }
inline void openProductControllerSettingsPage() {}
inline void openProductControllerSelectorPage() {}
