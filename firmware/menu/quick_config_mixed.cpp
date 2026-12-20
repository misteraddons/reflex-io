#include "../product_config.h"

#if ADAPT_POLICY_MIXED_RETRO_INPUT
#include "quick_config.h"
#include "../core/remap_pairs.h"
#include "../input/mixed/input_mixed_runtime_state.h"
#include "../input/mixed/mixed_controller_settings.h"

void QuickConfigMenu::openMixedMenu() {
  mixed_menu_session = inputMixedModeActive();
  mixed_menu_port = kNoMixedPort;
  for (auto& draft : mixed_port_drafts) draft = {};
  if (mixed_menu_session) refreshMixedMenuPorts();
}

void QuickConfigMenu::refreshMixedMenuPorts() {
  if (!mixed_menu_session) return;
  for (uint8_t port = 0; port < INPUT_MIXED_PORT_COUNT; ++port) {
    auto& draft = mixed_port_drafts[port];
    const DeviceEnum mode = inputMixedModeActive() ? inputMixedPortMode(port) : RZORD_NONE;
    const controller_state_t& frame = controllerFrameConst(port);
    const bool connected = mode != RZORD_NONE && frame.connected;
    const char* type = connected ? frame.controller_type_name : "";
    if (draft.mode == mode && draft.connected == connected &&
        strncmp(draft.controllerType, type, sizeof(draft.controllerType)) == 0) continue;

    // The row stays in place, but pending changes belong to its original pad.
    draft = {};
    draft.mode = mode;
    draft.connected = connected;
    memcpy(draft.controllerType, type,
           connected ? sizeof(draft.controllerType) : 1);
    if (mixed_menu_port == port && state != QC_CLOSED) {
      returnToMixedMenu(port);
    }
    needs_redraw = true;
  }
}

const char* QuickConfigMenu::mixedPortLabel(uint8_t port) const {
  const auto& draft = mixed_port_drafts[port];
  if (!draft.connected) return "Empty";
  if (draft.controllerType[0]) return draft.controllerType;
  return getInputModeName(draft.mode);
}

void QuickConfigMenu::buildMixedMenuItems() {
  visible_count = 0;
  if (mixed_menu_port == kNoMixedPort) {
    addVisibleItem(QCI_OUTPUT_MODE);
    addVisibleItem(QCI_MIXED_PORT_1);
    addVisibleItem(QCI_MIXED_PORT_2);
    return;
  }
  const auto& frame = controllerFrameConst(mixed_menu_port);
  addVisibleItem(QCI_REMAP);
  addVisibleItem(QCI_TURBO);
  if (frame.HAS_ANALOG_TRIGGERS && hasAnalogTriggers(temp_input_mode) &&
      !tempOutputIsSwitchPro() && !mousePageActive()) {
    addVisibleItem(QCI_TRIGGERS);
  }
  if (frame.HAS_ANALOG_STICK_MAIN) addVisibleItem(QCI_RANGE_TEST);
#if defined(ADAPT_BRIDGE_CLASSIC_TO_USB)
  if (mousePageActive() && rotaryMouseNativeFrame(frame)) addVisibleItem(QCI_MOUSE_GAIN);
#endif
  addVisibleItem(QCI_MIXED_BACK);
}

void QuickConfigMenu::openMixedPort(uint8_t port) {
  refreshMixedMenuPorts();
  auto& draft = mixed_port_drafts[port];
  if (!draft.connected) return;

  mixed_menu_port = port;
  temp_input_mode = draft.mode;
  loadTempQuickSettingsForMode(draft.mode);
  if (!draft.loaded) {
    getTempRates(draft.turboRates);
    draft.triggers = stored_triggers.saved(temp_triggers);
    memcpy(draft.remaps, transaction.remaps(), sizeof(draft.remaps));
#if defined(ADAPT_BRIDGE_CLASSIC_TO_USB)
    draft.mouse = temp_mouse;
#endif
    draft.loaded = true;
  } else {
    for (uint8_t i = 0; i < TURBO_BTN_COUNT; ++i) {
      temp_rates[i] = static_cast<TurboRate>(draft.turboRates[i]);
    }
    if (draft.triggers != stored_triggers.stored) temp_triggers = draft.triggers;
    transaction.resetRemaps(draft.remaps);
#if defined(ADAPT_BRIDGE_CLASSIC_TO_USB)
    temp_mouse = draft.mouse;
#endif
  }
  on_bottom_row = false;
  selected_index = 0;
  buildMixedMenuItems();
}

void QuickConfigMenu::stageMixedPort() {
  refreshMixedMenuPorts();
  if (mixed_menu_port == kNoMixedPort) return;
  auto& draft = mixed_port_drafts[mixed_menu_port];
  uint8_t rates[TURBO_BTN_COUNT];
  getTempRates(rates);
  const uint8_t triggers = stored_triggers.saved(temp_triggers);
  draft.settingsChanged |= triggers != draft.triggers ||
      memcmp(draft.turboRates, rates, sizeof(rates)) != 0;
  draft.remapsChanged |=
      memcmp(draft.remaps, transaction.remaps(), sizeof(draft.remaps)) != 0;
#if defined(ADAPT_BRIDGE_CLASSIC_TO_USB)
  draft.mouseChanged |= memcmp(&draft.mouse, &temp_mouse, sizeof(temp_mouse)) != 0;
  draft.mouse = temp_mouse;
#endif
  draft.triggers = triggers;
  memcpy(draft.turboRates, rates, sizeof(rates));
  memcpy(draft.remaps, transaction.remaps(), sizeof(draft.remaps));
}

void QuickConfigMenu::leaveMixedPort() {
  const uint8_t port = mixed_menu_port;
  stageMixedPort();
  returnToMixedMenu(port);
}

void QuickConfigMenu::returnToMixedMenu(uint8_t port) {
  mixed_menu_port = kNoMixedPort;
  temp_input_mode = deviceMode;
  state = QC_MAIN_MENU;
  on_bottom_row = false;
  bottom_right = false;
  selected_index = port + 1;  // Output precedes the two physical ports.
  buildMixedMenuItems();
}

void QuickConfigMenu::restageMixedRemapsForOutput() {
  for (auto& draft : mixed_port_drafts) {
    if (!draft.loaded) continue;
    readRemapsForPair(draft.mode, temp_output_mode, draft.remaps);
    draft.remapsChanged = false;
  }
}

bool QuickConfigMenu::saveMixedStagedSettings() {
  refreshMixedMenuPorts();
  bool saved = true;
  for (uint8_t port = 0; port < INPUT_MIXED_PORT_COUNT; ++port) {
    const auto& draft = mixed_port_drafts[port];
    if (!draft.connected || !draft.loaded) continue;
    if (draft.settingsChanged) {
      PerModeQuickSettings settings{};
      readPerModeQuickSettings(draft.mode, settings);
      memcpy(settings.turbo_rates, draft.turboRates, sizeof(draft.turboRates));
      settings.trigger_mode = draft.triggers;
      writePerModeQuickSettings(draft.mode, settings);
      PerModeQuickSettings readback{};
      readPerModeQuickSettings(draft.mode, readback);
      saved &= readback.trigger_mode == draft.triggers &&
          memcmp(readback.turbo_rates, draft.turboRates, sizeof(draft.turboRates)) == 0;
    }
    if (draft.remapsChanged) {
      saved &= writeRemapsForPair(draft.mode, temp_output_mode, draft.remaps);
    }
#if defined(ADAPT_BRIDGE_CLASSIC_TO_USB)
    if (draft.mouseChanged) saved &= rotaryMouseSettingsWrite(draft.mode, draft.mouse);
#endif
  }
  refreshMixedControllerSettings();
  return saved;
}
#endif
