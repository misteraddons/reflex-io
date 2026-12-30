#pragma once

#include <stdint.h>

#include "menu_input.h"

enum Modern2UsbMenuPage : uint8_t {
  MODERN2USB_PAGE_NONE = 0,
  MODERN2USB_PAGE_PLAYERS,
  MODERN2USB_PAGE_CONTROLLER_LEDS,
  MODERN2USB_PAGE_BLUETOOTH,
  MODERN2USB_PAGE_WEB_CONFIG,
  MODERN2USB_PAGE_MAPPING_PROFILES,
  MODERN2USB_PAGE_AUTH,
  MODERN2USB_PAGE_DEVICE_LEDS,
  MODERN2USB_PAGE_DIAGNOSTICS,
  MODERN2USB_PAGE_OUTPUT_TRANSPORT,
};

void openModern2UsbMenuPage(Modern2UsbMenuPage page);
void openModern2UsbControllerSelectorPage();
void closeModern2UsbMenuPage();
bool modern2UsbMenuPageActive();
// Holding Mode (save) or Left (discard) closes the whole menu from any page.
// Does what the page's own Save or Cancel row does. False when a save did not
// stick; rebootRequired is set when the saved page needs a restart.
bool finishModern2UsbMenuPageForHold(bool save, bool& rebootRequired);
bool handleModern2UsbMenuPage(
    const MenuControllerInput& ctrl,
    bool btnNavigateJustPressed,
    bool btnChangeJustPressed,
    uint8_t selectedVisible,
    uint8_t scrollOffset,
    bool bottomRight);
