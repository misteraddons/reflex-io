#include "menu_start_shortcuts.h"

#if ADAPT_POLICY_FIXED_HOTKEY_ASSIGNMENTS && defined(USE_I2C_DISPLAY)
#include <cstdio>
#include <cstring>

#include "../core/controller_frame_state.h"
#include "../core/device_runtime_state.h"
#include "../output/output_capabilities.h"
#include "../platform/display_runtime_state.h"
#include "menu_helpers.h"
#include "menu_mode_labels.h"
#include "menu_runtime_state.h"
#include "menu_ui_state.h"

namespace {
using start_shortcuts::Gesture;
constexpr Gesture kRows[] = {Gesture::Up, Gesture::Left, Gesture::Right,
                             Gesture::Down, Gesture::Hold};
constexpr uint8_t kCols = 21;
bool redraw = true;

bool connected(uint8_t port) {
  return port < max_devices && port < MAX_USB_OUT && controllerFrameConst(port).connected;
}

const char* outputName() {
  const auto output = get_effective_output_mode();
  if (output == OUTPUT_SWITCHPRO && is_nso_special_active()) {
    if (output_uses_switch_nes_profile()) return "NES NSO";
    if (output_uses_switch_snes_profile()) return "SNES NSO";
    if (output_uses_switch_genesis_profile()) return "Genesis NSO";
    if (output_uses_switch_n64_profile()) return "N64 NSO";
  }
  return output == OUTPUT_MISTER ? "MiSTer" : getOutputCompactName(output);
}

void render(uint8_t port) {
  static char previousContext[kCols + 1]{};
  static const char* previousLabels[5]{};
  static const char* previousMessage = nullptr;
  static uint16_t previousHoldMs = 0;
  const uint16_t holdMs = start_shortcuts::holdMs();
  const bool hasController = connected(port);
  char context[kCols + 1]{};
  if (hasController) {
    const auto& frame = controllerFrameConst(port);
    const char* input = frame.controller_type_name[0] ? frame.controller_type_name : getInputCompactName(deviceMode);
    if (std::strcmp(input, "Pad") == 0) input = getInputCompactName(deviceMode);
    const char* output = outputName();
    const int inputBudget = kCols - 4 - int(std::strlen(output));
    std::snprintf(context, sizeof(context), "P%u %.*s>%s",
                  unsigned(port + 1), inputBudget > 0 ? inputBudget : 0, input, output);
  }

  const char* message = !menu_home_hotkey ? "Hotkeys Off" : !hasController ? "Connect controller" : nullptr;
  const char* labels[5]{};
  bool any = false;
  for (uint8_t i = 0; i < 5; ++i) {
    labels[i] = start_shortcuts::assignedLabel(port, kRows[i]);
    any |= labels[i] != nullptr;
  }
  if (!message && !any) message = "No start shortcuts";
  if (!redraw && std::strcmp(previousContext, context) == 0 &&
      std::memcmp(previousLabels, labels, sizeof(labels)) == 0 && previousMessage == message &&
      previousHoldMs == holdMs) return;
  redraw = false;
  std::memcpy(previousContext, context, sizeof(context));
  std::memcpy(previousLabels, labels, sizeof(labels));
  previousMessage = message;
  previousHoldMs = holdMs;

  display.clear();
  display.setFont(System5x7);
  display.set1X();
  printCenteredMenuTitle(display, "Start Shortcuts");
  display.setCursor((128 - 6 * std::strlen(context)) / 2, 1);
  display.print(context);
  if (message) {
    display.setCursor(4, 3);
    display.print(message);
  } else {
    uint8_t row = 2;
    for (uint8_t i = 0; i < 5; ++i) {
      if (!labels[i]) continue;
      if (kRows[i] == Gesture::Hold) {
        display.setCursor(4, row);
        display.print("Hold ");
        display.print(holdMs / 1000);
        display.print('.');
        display.print(holdMs % 1000 / 100);
        display.print('s');
      } else {
        drawStartShortcutArrow(kRows[i], 4, row);
      }
      display.setCursor(126 - 6 * std::strlen(labels[i]), row++);
      display.print(labels[i]);
    }
  }
  display.setCursor(0, 7);
  printMenuButton(display, "Back", true);
}
}  // namespace

void openStartShortcutsPage() {
  hotkeys_submenu_active = true;
  hotkeys_submenu_cursor = 0;
  redraw = true;
}

void drawStartShortcutArrow(start_shortcuts::Gesture gesture, uint8_t col, uint8_t row) {
  constexpr uint8_t arrows[][5] = {
    {8, 28, 42, 8, 8}, {8, 8, 42, 28, 8}, {4, 2, 127, 2, 4}, {16, 32, 127, 32, 16},
  };
  if (gesture == Gesture::Hold) return;
  display.setCursor(col, row);
  for (const auto column : arrows[static_cast<uint8_t>(gesture)]) display.ssd1306WriteRamBuf(column);
}

bool handleStartShortcutsPage(const MenuControllerInput& ctrl, bool select,
                              uint8_t selected, uint8_t scroll, bool bottomRight) {
  if (!hotkeys_submenu_active) return false;
  if (select || ctrl.aJust || ctrl.bJust) {
    hotkeys_submenu_active = false;
    renderMenu(selected, scroll, bottomRight);
    return true;
  }
  uint8_t& port = hotkeys_submenu_cursor;
  if (ctrl.leftJust || ctrl.rightJust || !connected(port)) {
    for (uint8_t offset = 1; offset < MAX_USB_OUT; ++offset) {
      const uint8_t step = ctrl.leftJust ? MAX_USB_OUT - offset : offset;
      const uint8_t candidate = (port + step) % MAX_USB_OUT;
      if (connected(candidate)) {
        port = candidate;
        break;
      }
    }
  }
  render(port);
  return true;
}
#endif
