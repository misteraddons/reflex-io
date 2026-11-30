#include "../product_config.h"
#include "menu_mode_lists.h"

#if defined(ADAPT_FEATURE_MANUAL_MODE_LISTS)
#include "../core/settings_store.h"
#include "../output/output_runtime_state.h"
#include "../platform/buzzer.h"
#include "../platform/display_runtime_state.h"
#include "menu_helpers.h"
#include "menu_list_navigation.h"
#include "menu_input_mode.h"
#include "menu_mode_state.h"
#if ADAPT_POLICY_MIXED_RETRO_INPUT
#include "../core/mixed_port_settings.h"
#include "../input/mixed/input_mixed_runtime_state.h"
#endif

namespace {
enum Page : uint8_t { Closed, Root, Inputs, Outputs, PickInput, PickOutput, MixedPorts, PickMixedPort };
Page page = Closed;
uint8_t cursor = 0;
bool redraw = true;
MenuModeVisibilityRecord working{};

#if ADAPT_POLICY_MIXED_RETRO_INPUT
MixedPortSettings mixedPorts{};
uint8_t mixedPort = 0;
const char* mixedStatus = nullptr;

uint8_t mixedChoiceCount() {
  uint8_t count = 0;
  for (uint8_t ordinal = 0; ordinal < RZORD_LAST; ++ordinal) {
    if (inputMixedPortChoiceSupported(static_cast<DeviceEnum>(ordinal))) ++count;
  }
  return count;
}

DeviceEnum mixedChoiceAt(uint8_t index) {
  for (uint8_t ordinal = 0; ordinal < RZORD_LAST; ++ordinal) {
    const auto mode = static_cast<DeviceEnum>(ordinal);
    if (inputMixedPortChoiceSupported(mode) && index-- == 0) return mode;
  }
  return RZORD_AUTODETECT;
}

void renderMixedPorts(uint8_t count) {
  display.clear();
  display.setFont(System5x7);
  display.set1X();
  printCenteredMenuTitle(display, page == MixedPorts ? "Mixed Ports" :
      mixedPort == 0 ? "Port 1 protocol" : "Port 2 protocol");
  if (page == MixedPorts) {
    for (uint8_t port = 0; port < 2; ++port) {
      display.setCursor(0, port + 1);
      beginMenuCursorRow(display, cursor == port);
      display.print(port == 0 ? "Port 1 " : "Port 2 ");
      display.print(getInputModeName(mixedPorts.port[port]));
      finishMenuListRow(display);
    }
    display.setCursor(0, 3);
    beginMenuCursorRow(display, cursor == 2);
    display.print("Save");
    finishMenuListRow(display);
    display.setCursor(0, 5);
    display.print("Input Auto + DInput");
    display.setCursor(0, 6);
    display.print(mixedStatus ? mixedStatus : "Apply at power-on");
  } else {
    const uint8_t first = menu_list_navigation::firstVisible(cursor, count);
    for (uint8_t row = 0; row < menu_list_navigation::kVisibleRows && first + row < count; ++row) {
      const auto mode = mixedChoiceAt(first + row);
      printMenuChoiceRow(display, row + 1, cursor == first + row,
                         mode == mixedPorts.port[mixedPort], getInputModeName(mode));
    }
  }
  display.setCursor(0, 7);
  printMenuButton(display, "Back", cursor == count);
  redraw = false;
}

void saveMixedPorts() {
  if (!inputMixedPortChoicesCompatible(mixedPorts.port[0], mixedPorts.port[1])) {
    mixedStatus = "Incompatible pair";
    buzzer.playError();
  } else if (!saveMixedPortSettings(mixedPorts)) {
    mixedStatus = "Save failed";
    buzzer.playError();
  } else {
    mixedStatus = "Saved: reboot";
    buzzer.playSave();
  }
}

void handleMixedPorts(const MenuControllerInput& ctrl, bool navigate, bool select,
                      uint8_t selected, uint8_t scroll, bool bottomRight) {
  const uint8_t count = page == MixedPorts ? 3 : mixedChoiceCount();
  if (redraw) renderMixedPorts(count);
  if (navigate || ctrl.downJust) {
    cursor = menu_list_navigation::step(cursor, count + 1, 1);
  } else if (ctrl.upJust) {
    cursor = menu_list_navigation::step(cursor, count + 1, -1);
  } else if (ctrl.bJust || ((select || ctrl.aJust) && cursor == count)) {
    if (page == MixedPorts) {
      page = Closed;
      renderMenu(selected, scroll, bottomRight);
      return;
    }
    page = MixedPorts;
    cursor = mixedPort;
  } else if (select || ctrl.aJust) {
    if (page == PickMixedPort) {
      mixedPorts.port[mixedPort] = mixedChoiceAt(cursor);
      mixedStatus = nullptr;
      page = MixedPorts;
      cursor = mixedPort;
    } else if (cursor == 2) {
      saveMixedPorts();
      redraw = true;
      return;
    } else {
      mixedPort = cursor;
      page = PickMixedPort;
      const uint8_t choices = mixedChoiceCount();
      cursor = 0;
      for (uint8_t i = 0; i < choices; ++i) {
        if (mixedChoiceAt(i) == mixedPorts.port[mixedPort]) {
          cursor = i;
          break;
        }
      }
    }
  } else {
    return;
  }
  redraw = true;
  buzzer.playMenuNav();
}
#endif

uint8_t count() {
  return page == Root ? 3 :
         page == Inputs || page == PickInput ? menuInputChoiceCount(page == Inputs) :
         menuOutputChoiceCount(page == Outputs);
}

void render() {
  display.clear();
  display.setFont(System5x7);
  display.set1X();
  printCenteredMenuTitle(display, page == Root ? "Manual mode lists" :
      page == Inputs ? "Show inputs" : page == Outputs ? "Show outputs" :
      page == PickInput ? "Input mode" : "Output mode");
  const uint8_t n = count();
  const uint8_t first = menu_list_navigation::firstVisible(cursor, n, 5);
  for (uint8_t row = 0; row < 5 && first + row < n; ++row) {
    const uint8_t i = first + row;
    display.setCursor(0, row + 1);
    beginMenuCursorRow(display, cursor == i);
    const char* name;
    if (page == Root) {
      name = i == 0 ? "Inputs >" : i == 1 ? "Outputs >" : "Show all";
    } else {
      const bool input = page == Inputs || page == PickInput;
      const uint8_t mode = input ? (uint8_t)menuInputChoiceAt(i, page == Inputs) :
                                  (uint8_t)menuOutputChoiceAt(i, page == Outputs);
      name = input ? getInputModeName((DeviceEnum)mode) : get_mode_name((outputMode_t)mode);
      if (page == Inputs || page == Outputs) {
        const bool hidden = ((input ? working.hidden_input_modes : working.hidden_output_modes) >> mode) & 1u;
        display.print(hidden ? "[ ]" : "[x]");
      } else {
        display.print(mode == (input ? (uint8_t)menu_input : (uint8_t)menu_output) ? '*' : ' ');
      }
    }
    const uint8_t limit = page == Inputs || page == Outputs ? 17 : 19;
    for (uint8_t c = 0; name[c] && c < limit; ++c) display.print(name[c]);
    finishMenuListRow(display);
  }
  display.setCursor(0, 6);
  display.print(page == Inputs || page == Outputs ? "Auto stays available" : "Changes need Save");
  display.setCursor(0, 7);
  printMenuButton(display, "Back", cursor == n);
  redraw = false;
}
}  // namespace

bool handleMenuModeListsItem(menu_item_enum item, menu_item_action action) {
#if ADAPT_POLICY_MIXED_RETRO_INPUT
  if (item == menu_item_mixed_ports) {
    if (action == item_action_display) {
      display.print(">");
    } else if (action == item_action_change || action == item_action_change_prev) {
      mixedPorts = readMixedPortSettings();
      mixedStatus = nullptr;
      page = MixedPorts;
      cursor = 0;
      redraw = true;
    }
    return true;
  }
#endif
  if (item != menu_item_mode_lists && item != menu_item_input_mode && item != menu_item_output_mode) return false;
  if (item == menu_item_mode_lists && action == item_action_reset) {
    (void)readMenuModeVisibility(working);
  } else if (action == item_action_change) {
    page = item == menu_item_mode_lists ? Root : item == menu_item_input_mode ? PickInput : PickOutput;
    cursor = 0;
    if (page == PickInput || page == PickOutput) {
      for (uint8_t i = 0; i < count(); ++i) {
        if (page == PickInput ? menuInputChoiceAt(i) == menu_input : menuOutputChoiceAt(i) == menu_output) cursor = i;
      }
    }
    redraw = true;
  } else {
    return item == menu_item_mode_lists;
  }
  return true;
}

bool handleMenuModeLists(const MenuControllerInput& ctrl, bool navigate, bool select,
                         uint8_t selected, uint8_t scroll, bool bottomRight) {
  if (page == Closed) return false;
#if ADAPT_POLICY_MIXED_RETRO_INPUT
  if (page == MixedPorts || page == PickMixedPort) {
    handleMixedPorts(ctrl, navigate, select, selected, scroll, bottomRight);
    return true;
  }
#endif
  const uint8_t n = count();
  if (redraw) render();
  if (navigate || ctrl.downJust) {
    cursor = (cursor + 1) % (n + 1);
  } else if (ctrl.upJust) {
    cursor = cursor == 0 ? n : cursor - 1;
  } else if (ctrl.bJust || ((select || ctrl.aJust) && cursor == n)) {
    if (page == Inputs || page == Outputs) { cursor = page == Inputs ? 0 : 1; page = Root; }
    else { page = Closed; renderMenu(selected, scroll, bottomRight); return true; }
  } else if (select || ctrl.aJust) {
    if (page == Root) {
      if (cursor == 2) working = MenuModeVisibilityRecord{};
      else { page = cursor == 0 ? Inputs : Outputs; cursor = 0; }
    } else if (page == Inputs || page == Outputs) {
      const bool input = page == Inputs;
      const uint8_t mode = input ? (uint8_t)menuInputChoiceAt(cursor, true) : (uint8_t)menuOutputChoiceAt(cursor, true);
      const bool autoMode = input ? mode == (uint8_t)RZORD_AUTODETECT : mode == (uint8_t)OUTPUT_AUTO;
      if (!autoMode) (input ? working.hidden_input_modes : working.hidden_output_modes) ^= uint32_t(1) << mode;
    } else {
      if (page == PickInput) menu_input = menuInputChoiceAt(cursor);
      else menu_output = menuOutputChoiceAt(cursor);
      page = Closed;
      renderMenu(selected, scroll, bottomRight);
      return true;
    }
  } else return true;
  redraw = true;
  buzzer.playMenuNav();
  return true;
}

bool menuModeListsActive() { return page != Closed; }
void finishMenuModePickerForHold(bool save) {
  if (save && (page == PickInput || page == PickOutput) && cursor < count()) {
    if (page == PickInput) menu_input = menuInputChoiceAt(cursor);
    else menu_output = menuOutputChoiceAt(cursor);
  }
  page = Closed;
}
void closeMenuModeLists() { page = Closed; }
bool saveMenuModeListsPreferences() { return saveMenuModeVisibility(working); }
#else
bool handleMenuModeListsItem(menu_item_enum, menu_item_action) { return false; }
bool handleMenuModeLists(const MenuControllerInput&, bool, bool, uint8_t, uint8_t, bool) { return false; }
bool menuModeListsActive() { return false; }
void finishMenuModePickerForHold(bool) {}
void closeMenuModeLists() {}
bool saveMenuModeListsPreferences() { return true; }
#endif
