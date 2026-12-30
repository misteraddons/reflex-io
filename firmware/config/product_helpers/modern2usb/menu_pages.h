#pragma once

#include "../../../menu/menu_modern2usb.h"

inline bool productMenuPageActive() { return modern2UsbMenuPageActive(); }
inline void closeProductMenuPage() { closeModern2UsbMenuPage(); }
inline bool finishProductMenuPageForHold(bool save, bool& rebootRequired) {
  return finishModern2UsbMenuPageForHold(save, rebootRequired);
}
inline bool handleProductMenuPage(const MenuControllerInput& ctrl,
                                  bool navigate, bool change,
                                  uint8_t selected, uint8_t scroll,
                                  bool bottomRight) {
  return handleModern2UsbMenuPage(ctrl, navigate, change, selected, scroll,
                               bottomRight);
}
inline void openProductMenuPage(uint8_t pageOffset) {
  const Modern2UsbMenuPage page = static_cast<Modern2UsbMenuPage>(
      MODERN2USB_PAGE_PLAYERS + pageOffset);
  openModern2UsbMenuPage(page);
}
inline void openProductControllerSettingsPage() {
  openModern2UsbMenuPage(MODERN2USB_PAGE_CONTROLLER_LEDS);
}
inline void openProductControllerSelectorPage() {
  openModern2UsbControllerSelectorPage();
}
