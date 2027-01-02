#include "../product_config.h"
#include "../firmware_platform_config.h"

#include "menu_modern2usb.h"
#include "menu_helpers.h"

#if ADAPT_POLICY_SYSTEM_MENU_USB_INPUT && defined(USE_I2C_DISPLAY)

#include <Arduino.h>
#include <stdio.h>
#include <string.h>

#include "../core/bluetooth_pairing_runtime.h"
#include "../core/controller_feedback_config.h"
#include "../core/controller_selection_state.h"
#include "../core/controller_settings_state.h"
#include "../core/hid_mapping_profiles.h"
#include "../core/settings_store.h"
#include "../input/esp32_spi/Input_Esp32Spi.h"
#include "../input/esp32_spi/esp32_spi_protocol.h"
#include "../input/usb_bt_composite/Input_UsbBt.h"
#include "../output/auth/auth_status.h"
#include "../output/auth/ps_auth_dongle_runtime.h"
#include "../output/auth/xbone_auth_passthrough.h"
#include "../output/bluetooth/modern2usb_bt_output.h"
#include "../output/output_runtime_state.h"
#include "../platform/buzzer.h"
#include "../platform/display_runtime_state.h"
#include "../platform/rgb_led.h"
#include "../platform/runtime/platform_menu_runtime.h"
#include "menu.h"
#include "menu_auth_status.h"
#include "menu_bridge.h"
#include "menu_mode_labels.h"

namespace {

Modern2UsbMenuPage activePage = MODERN2USB_PAGE_NONE;
uint8_t cursor = 0;
uint8_t profileIndex = 0;
bool initialized = false;
bool controllerSelectorRoot = false;
uint8_t transportPreferenceSnapshot = MODERN2USB_OUTPUT_TRANSPORT_AUTO;
uint8_t transportPreferenceWorking = MODERN2USB_OUTPUT_TRANSPORT_AUTO;
uint8_t outputPersonaSnapshot = ESP32_SPI_BT_OUTPUT_PERSONA_REFLEX;
uint8_t outputPersonaWorking = ESP32_SPI_BT_OUTPUT_PERSONA_REFLEX;
#if defined(ADAPT_FEATURE_BT_AUTO_SLEEP)
constexpr uint8_t kBluetoothBack = 6;
uint8_t sleepSnapshot = BT_AUTO_SLEEP_DEFAULT;
uint8_t sleepWorking = BT_AUTO_SLEEP_DEFAULT;

void cycleSleepMinutes(bool previous) {
  constexpr size_t count = sizeof(BT_AUTO_SLEEP_OPTIONS) / sizeof(BT_AUTO_SLEEP_OPTIONS[0]);
  for (size_t i = 0; i < count; ++i) {
    if (BT_AUTO_SLEEP_OPTIONS[i] != sleepWorking) continue;
    sleepWorking = BT_AUTO_SLEEP_OPTIONS[(i + (previous ? count - 1 : 1)) % count];
    return;
  }
  sleepWorking = BT_AUTO_SLEEP_DEFAULT;
}
#else
constexpr uint8_t kBluetoothBack = 5;
#endif

enum class DestructiveConfirmation : uint8_t {
  None = 0,
  ForgetAllBonds,
  ForgetOutputBond,
  ForgetWifi,
  ClearAllProfiles,
};

enum class WebConfigAction : uint8_t {
  ConnectWifi = 0,
  OpenWebUi,
  ChangeNetwork,
  CloseWebUi,
  CancelSetup,
  ForgetNetwork,
  Back,
};
DestructiveConfirmation pendingConfirmation = DestructiveConfirmation::None;
uint8_t confirmationCursor = 0;
uint8_t confirmationReturnCursor = 0;

constexpr ControllerFeedbackColor kColorPresets[] = {
    {0, 64, 255}, {255, 0, 0}, {0, 255, 32}, {255, 32, 128},
    {255, 255, 255}, {255, 128, 0}, {0, 255, 255}, {128, 0, 255}};
constexpr const char* kColorPresetNames[] = {
    "Blue", "Red", "Green", "Pink", "White", "Orange", "Cyan", "Purple"};

struct ControllerFeedbackSnapshot {
  ControllerLedMode mode;
  uint8_t brightness;
  ControllerFeedbackColor color;
};

struct DeviceLedSnapshot {
  uint8_t mode;
  uint8_t brightness;
  uint8_t colorPreset;
};

ControllerFeedbackSnapshot controllerFeedbackSnapshot{};
DeviceLedSnapshot deviceLedSnapshot{};

constexpr uint8_t kMenuDisplayRows = 8;
constexpr size_t kMenuRenderKeySize = 64;

struct MenuRenderRowCache {
  bool valid;
  char key[kMenuRenderKeySize];
};

MenuRenderRowCache menuRenderRows[kMenuDisplayRows]{};
uint8_t menuRenderTouchedMask = 0;

void invalidateMenuRenderCache() {
  memset(menuRenderRows, 0, sizeof(menuRenderRows));
  menuRenderTouchedMask = 0;
}

void clearMenuDisplay() {
  display.clear();
  invalidateMenuRenderCache();
}

void beginMenuRenderPass() { menuRenderTouchedMask = 0; }

bool menuRowNeedsRender(uint8_t row, const char* key) {
  if (row >= kMenuDisplayRows) return true;
  menuRenderTouchedMask |= static_cast<uint8_t>(1u << row);
  MenuRenderRowCache& cached = menuRenderRows[row];
  if (cached.valid && strcmp(cached.key, key) == 0) return false;
  snprintf(cached.key, sizeof(cached.key), "%s", key);
  cached.valid = true;
  return true;
}

void finishMenuRenderPass() {
  for (uint8_t row = 0; row < kMenuDisplayRows; ++row) {
    if ((menuRenderTouchedMask & static_cast<uint8_t>(1u << row)) != 0 ||
        !menuRenderRows[row].valid) {
      continue;
    }
    display.setCursor(0, row);
    display.clearToEOL();
    menuRenderRows[row].valid = false;
    menuRenderRows[row].key[0] = '\0';
  }
}

void line(uint8_t row, const char* label, const char* value = nullptr,
          bool selected = false) {
  char key[kMenuRenderKeySize];
  snprintf(key, sizeof(key), "L|%u|%s|%u|%s", selected ? 1u : 0u,
           label ? label : "", value ? 1u : 0u, value ? value : "");
  if (!menuRowNeedsRender(row, key)) return;
  display.setCursor(0, row);
  beginMenuListRow(display, label ? label : "", selected);
  if (value != nullptr) {
    const size_t length = strlen(value);
    const uint8_t col = length >= 20 ? 8 : static_cast<uint8_t>(126 - length * 6);
    while (display.col() < col) display.ssd1306WriteRamBuf(0);
    if (display.col() > col) display.setCursor(col, row);
    display.print(value);
  }
  finishMenuListRow(display);
}

// A Back/Cancel/Save-style button: inverted fill when selected, no brackets.
void buttonLine(uint8_t row, const char* label, bool selected) {
  char key[kMenuRenderKeySize];
  snprintf(key, sizeof(key), "B|%u|%s", selected ? 1u : 0u, label);
  if (!menuRowNeedsRender(row, key)) return;
  display.clear(0, 127, row, row);
  display.setCursor(0, row);
  printMenuButton(display, label, selected);
}

void rawLine(uint8_t row, const char* value) {
  char key[kMenuRenderKeySize];
  snprintf(key, sizeof(key), "R|%s", value ? value : "");
  if (!menuRowNeedsRender(row, key)) return;
  display.setCursor(0, row);
  display.print(value ? value : "");
  display.clearToEOL();
}

void title(const char* value) {
  display.setFont(System5x7);
  display.set1X();
  char key[kMenuRenderKeySize];
  snprintf(key, sizeof(key), "T|%s", value ? value : "");
  if (!menuRowNeedsRender(0, key)) return;
  printCenteredMenuTitle(display, value);
}

void startDestructiveConfirmation(DestructiveConfirmation action,
                                  uint8_t returnCursor) {
  pendingConfirmation = action;
  confirmationCursor = 0;
  confirmationReturnCursor = returnCursor;
}

void cancelDestructiveConfirmation() {
  pendingConfirmation = DestructiveConfirmation::None;
  cursor = confirmationReturnCursor;
  buzzer.playError();
}

void executeDestructiveConfirmation() {
  switch (pendingConfirmation) {
    case DestructiveConfirmation::ForgetAllBonds:
      esp32SpiRequestForgetBonds();
      break;
    case DestructiveConfirmation::ForgetOutputBond:
      esp32SpiRequestForgetBtOutputBond();
      break;
    case DestructiveConfirmation::ForgetWifi:
      esp32SpiRequestForgetWifi();
      break;
    case DestructiveConfirmation::ClearAllProfiles:
      if (hidMappingProfileClear()) reboot();
      profileIndex = 0;
      break;
    default:
      return;
  }
  pendingConfirmation = DestructiveConfirmation::None;
  cursor = confirmationReturnCursor;
  buzzer.playSave();
}

void renderDestructiveConfirmation() {
  title("Confirm Delete");
  switch (pendingConfirmation) {
    case DestructiveConfirmation::ForgetAllBonds:
      line(2, "Forget all BT bonds?");
      break;
    case DestructiveConfirmation::ForgetOutputBond:
      line(2, "Forget BT output host?");
      break;
    case DestructiveConfirmation::ForgetWifi:
      line(2, "Forget home Wi-Fi?");
      break;
    case DestructiveConfirmation::ClearAllProfiles:
      line(2, "Clear all HID maps?");
      break;
    default:
      break;
  }
  line(3, "Cannot be undone");
  static const char* const kButtons[] = {"Cancel", "Confirm"};
  char key[8];
  snprintf(key, sizeof(key), "C|%u", confirmationCursor);
  if (menuRowNeedsRender(7, key)) renderMenuButtonRow(7, kButtons, 2, confirmationCursor);
}

void leave(uint8_t selectedVisible, uint8_t scrollOffset, bool bottomRight) {
  const bool closeControllerMenu =
      activePage == MODERN2USB_PAGE_PLAYERS && controllerSelectorRoot;
  closeModern2UsbMenuPage();
  clearMenuDisplay();
  if (closeControllerMenu) {
    isMenuOpen = false;
    forceMainDisplayRefresh();
    return;
  }
  renderMenu(selectedVisible, scrollOffset, bottomRight);
}

bool activate(const MenuControllerInput& ctrl, bool physicalChange) {
  return ctrl.aJust || ctrl.rightJust || physicalChange;
}

void moveCursor(uint8_t maxCursor, const MenuControllerInput& ctrl,
                bool physicalNavigate) {
  if (ctrl.downJust || physicalNavigate) {
    cursor = cursor < maxCursor ? cursor + 1 : 0;
    buzzer.playMenuNav();
  } else if (ctrl.upJust) {
    cursor = cursor > 0 ? cursor - 1 : maxCursor;
    buzzer.playMenuNav();
  }
}

void renderPlayers() {
  title("Quick Menu");
  line(1, "Output", get_mode_name(canonicalizeOutputMode(configuredOutputMode)),
       cursor == 0);
  const bool showRoles = usbBtSinglePlayerOutput();
  const uint8_t activePlayer = usbBtActivePlayer();
  for (uint8_t player = 0; player < 4; ++player) {
    UsbBtPlayerInfo info{};
    usbBtGetPlayerInfo(player, &info);
    char slotLabel[5];
    char value[17];
    snprintf(slotLabel, sizeof(slotLabel), "P%u", player + 1);
    const char* label = slotLabel;
    if (!info.connected) {
      snprintf(value, sizeof(value), "Empty");
    } else {
      const char* source = info.source == USB_BT_INPUT_BLUETOOTH ? "BT" : "USB";
      int nameLimit = 11;
      if (showRoles) {
        label = player == activePlayer ? "Active" : "Waiting";
        // Leave one blank character between the role and the right-aligned name.
        nameLimit = 18 - static_cast<int>(strlen(label) + strlen(source));
      }
      snprintf(value, sizeof(value), "%s %.*s", source, nameLimit,
               info.type_name[0] ? info.type_name : "Pad");
    }
    line(player + 2, label, value, cursor == player + 1);
  }
  rawLine(6, "Left=Next  Right=OK");
  buttonLine(7, "Back", cursor == 5);
}

const char* controllerLedModeName(ControllerLedMode mode) {
  switch (mode) {
    case CONTROLLER_LED_OFF: return "Off";
    case CONTROLLER_LED_CUSTOM: return "Custom";
    default: return "Player";
  }
}

const char* controllerLedBrightnessName(uint8_t value) {
  static const char* const names[] = {"Low", "Medium", "High"};
  return names[value < 3 ? value : 2];
}

uint8_t currentColorPreset() {
  const ControllerFeedbackColor color = controllerLedCustomColor();
  for (uint8_t i = 0; i < sizeof(kColorPresets) / sizeof(kColorPresets[0]); ++i) {
    if (memcmp(&color, &kColorPresets[i], sizeof(color)) == 0) return i;
  }
  return 0;
}

void selectControllerPlayer(int8_t direction = 1) {
  const uint8_t current = selectedControllerPlayer();
  setSelectedControllerPlayer(static_cast<uint8_t>(
      (current + 4 + direction) % 4));
}

void selectFirstConnectedControllerPlayer() {
  UsbBtPlayerInfo info{};
  if (usbBtGetPlayerInfo(selectedControllerPlayer(), &info) && info.connected) {
    return;
  }
  for (uint8_t player = 0; player < 4; ++player) {
    if (usbBtGetPlayerInfo(player, &info) && info.connected) {
      setSelectedControllerPlayer(player);
      return;
    }
  }
}

void renderBottomActions(uint8_t cancelIndex = 6, uint8_t saveIndex = 7) {
  const int8_t selected = cursor == cancelIndex ? 0 : cursor == saveIndex ? 1 : -1;
  char key[kMenuRenderKeySize];
  snprintf(key, sizeof(key), "A|%d", selected);
  if (!menuRowNeedsRender(7, key)) return;
  static const char* const kLabels[] = { "Cancel", "Save" };
  renderMenuButtonRow(7, kLabels, 2, selected);
}

void renderOutputTransportActions(bool dirty) {
  const int8_t selected = cursor == 3 ? 0 : cursor == 4 ? 1 : -1;
  const char* const rightLabel = dirty ? "Save+Boot" : "Back";
  char key[kMenuRenderKeySize];
  snprintf(key, sizeof(key), "T|%d|%s", selected, rightLabel);
  if (!menuRowNeedsRender(7, key)) return;
  const char* const labels[] = { "Cancel", rightLabel };
  renderMenuButtonRow(7, labels, 2, selected);
}

const char* btOutputLinkStateLabel(const Esp32SpiRuntimeStatus& status) {
  if (status.bt_output_connected) return "Connected";
  if (status.bt_output_advertising) {
    return status.bt_output_bonded ? "Waiting host" : "Ready to pair";
  }
  return status.bt_output_active ? "Starting" : "Idle";
}

void captureControllerFeedbackSnapshot() {
  controllerFeedbackSnapshot = {
      controllerLedMode(), controllerLedBrightness(), controllerLedCustomColor()};
  selectFirstConnectedControllerPlayer();
}

void restoreControllerFeedbackSnapshot() {
  setControllerLedMode(controllerFeedbackSnapshot.mode);
  setControllerLedBrightness(controllerFeedbackSnapshot.brightness);
  setControllerLedCustomColor(controllerFeedbackSnapshot.color);
}

void applyDeviceLedBaseColor() {
  const ControllerFeedbackColor color = deviceLedColor();
  rgbLed.setBaseColor({color.r, color.g, color.b});
}

void captureDeviceLedSnapshot() {
  deviceLedSnapshot = {led_mode, led_brightness, deviceLedColorPreset()};
}

void restoreDeviceLedSnapshot() {
  led_mode = deviceLedSnapshot.mode;
  led_brightness = deviceLedSnapshot.brightness;
  setDeviceLedColorPreset(deviceLedSnapshot.colorPreset);
  applyDeviceLedBaseColor();
  rgbLed.setBrightness(led_brightness);
  rgbLed.setMode(static_cast<led_mode_t>(led_mode));
  rgbLed.setEnabled(led_mode != LED_MODE_OFF);
}

// What each page's own Save row does. Holding Mode uses the same steps.
void saveDeviceLeds() {
  saveSettingValue(SettingId::LedMode, led_mode, deviceMode);
  saveSettingValue(SettingId::LedBrightness, led_brightness, deviceMode);
  controllerFeedbackConfigSave();
}

#if defined(ADAPT_FEATURE_BT_AUTO_SLEEP)
bool saveAutoSleepChoice() {
  saveSettingValue(SettingId::BtAutoSleep, sleepWorking, RZORD_NONE);
  btAutoSleepMinutes = static_cast<uint8_t>(
      loadSettingValue(SettingId::BtAutoSleep, RZORD_NONE));
  return btAutoSleepMinutes == sleepWorking;
}
#endif

bool outputTransportChanged() {
  return transportPreferenceWorking != transportPreferenceSnapshot ||
         outputPersonaWorking != outputPersonaSnapshot;
}

// Takes effect after a restart.
void saveOutputTransport() {
  saveSettingValue(SettingId::ProductOutputTransport,
                   transportPreferenceWorking, RZORD_NONE);
  saveSettingValue(SettingId::ProductWirelessOutputPersona,
                   outputPersonaWorking, RZORD_NONE);
}

bool deviceLedModeUsesSelectedColor() {
  return led_mode == LED_MODE_STATIC || led_mode == LED_MODE_BREATHING ||
      led_mode == LED_MODE_REACTIVE || led_mode == LED_MODE_RUMBLE;
}

const char* deviceLedColorName() {
  if (deviceLedModeUsesSelectedColor()) {
    return kColorPresetNames[deviceLedColorPreset()];
  }
  switch (led_mode) {
    case LED_MODE_OFF: return "Off";
    case LED_MODE_RAINBOW: return "Automatic";
    case LED_MODE_ANALOG: return "Stick Position";
    case LED_MODE_USB_PORTS: return "Host";
    default: return "Automatic";
  }
}

void renderControllerLeds() {
  title("Controller LEDs");
  const uint8_t player = selectedControllerPlayer();
  UsbBtPlayerInfo info{};
  usbBtGetPlayerInfo(player, &info);
  const bool rgbCapable = usbBtPlayerSupportsRgbLed(player);
  char playerValue[17];
  const char* name = !info.connected ? "Empty" : info.type_name[0] ? info.type_name : "Pad";
  if (info.connected && usbBtSinglePlayerOutput()) {
    const char* role = player == usbBtActivePlayer() ? "Active" : "Waiting";
    snprintf(playerValue, sizeof(playerValue), "%s %.8s", role, name);
    line(1, "Pad", playerValue, cursor == 0);
  } else {
    snprintf(playerValue, sizeof(playerValue), "P%u %s", player + 1, name);
    line(1, "Player", playerValue, cursor == 0);
  }
  if (rgbCapable) {
    char color[18];
    const ControllerFeedbackColor rgb = controllerLedCustomColor();
    snprintf(color, sizeof(color), "%u,%u,%u", rgb.r, rgb.g, rgb.b);
    line(2, "Mode", controllerLedModeName(controllerLedMode()), cursor == 1);
    line(3, "Brightness", controllerLedBrightnessName(controllerLedBrightness()), cursor == 2);
    line(4, "Color", color, cursor == 3);
    line(5, "Identify", nullptr, cursor == 4);
    renderBottomActions(5, 6);
  } else {
    line(2, "Color", "Unsupported");
    line(3, "Identify", nullptr, cursor == 1);
    renderBottomActions(2, 3);
  }
}

bool bluetoothOutputOwnsRadio() {
  const Modern2UsbActiveOutputTransport transport =
      modern2usbBtOutputActiveTransport();
  return transport == MODERN2USB_ACTIVE_OUTPUT_REQUESTING_BLUETOOTH ||
         transport == MODERN2USB_ACTIVE_OUTPUT_BLUETOOTH;
}

void renderBluetooth() {
  const Esp32SpiRuntimeStatus status = esp32SpiRuntimeStatus();
  if (bluetoothOutputOwnsRadio()) {
    title("Bluetooth Output");
    line(1, "Role", modern2usbBtOutputActiveName());
    line(2, "BT Link", btOutputLinkStateLabel(status));
    char source[8];
    const uint8_t sourceSlot = modern2usbBtOutputSourceSlot();
    if (sourceSlot < MAX_USB_OUT) {
      snprintf(source, sizeof(source), "P%u", sourceSlot + 1);
    } else {
      snprintf(source, sizeof(source), "None");
    }
    line(3, "Source", source);
    line(4, "Feedback", "Vendor Rumble");
    line(5, "Security",
         status.bt_output_bonded
             ? (status.bt_output_encrypted ? "Bonded + enc." : "Bond saved")
             : "Not paired");
    line(6, "Forget Output Bond", nullptr, cursor == 0);
    buttonLine(7, "Back", cursor == 1);
    return;
  }
  title(status.pairing ? "Bluetooth: Pairing" : "Bluetooth Devices");
  char selected[20];
  if (status.bond_count) {
    snprintf(selected, sizeof(selected), "%u/%u %02X:%02X:%02X",
             status.selected_bond_index + 1, status.bond_count,
             status.selected_bond_addr[3], status.selected_bond_addr[4],
             status.selected_bond_addr[5]);
  } else {
    snprintf(selected, sizeof(selected), "None");
  }
  line(1, "Pair New", status.scanning ? "Scanning" : nullptr, cursor == 0);
  line(2, "Bond", selected, cursor == 1);
  line(3, "Reconnect", nullptr, cursor == 2);
  line(4, "Forget Selected", nullptr, cursor == 3);
  line(5, "Forget All", nullptr, cursor == 4);
#if defined(ADAPT_FEATURE_BT_AUTO_SLEEP)
  char sleepLabel[10];
  snprintf(sleepLabel, sizeof(sleepLabel), "%u min", sleepWorking);
  line(6, "Auto Sleep", sleepWorking ? sleepLabel : "Off", cursor == 5);
  buttonLine(7, sleepWorking == sleepSnapshot ? "Back" : "Save & Back",
             cursor == kBluetoothBack);
#else
  line(6, "ID = last 3 MAC bytes");
  buttonLine(7, "Back", cursor == kBluetoothBack);
#endif
}

uint8_t webConfigActionCount(const Esp32SpiRuntimeStatus& status) {
  if (!status.portal_supported) return 1;
  if (status.portal_provisioning) return 2;
  if (status.portal_active || status.wifi_configured) return 4;
  return 2;
}

WebConfigAction webConfigActionAt(const Esp32SpiRuntimeStatus& status,
                                  uint8_t index) {
  if (!status.portal_supported) return WebConfigAction::Back;
  if (status.portal_provisioning) {
    return index == 0 ? WebConfigAction::CancelSetup
                      : WebConfigAction::Back;
  }
  if (status.portal_active) {
    constexpr WebConfigAction actions[] = {
        WebConfigAction::CloseWebUi, WebConfigAction::ChangeNetwork,
        WebConfigAction::ForgetNetwork, WebConfigAction::Back};
    return actions[index < 4 ? index : 3];
  }
  if (status.wifi_configured) {
    constexpr WebConfigAction actions[] = {
        WebConfigAction::OpenWebUi, WebConfigAction::ChangeNetwork,
        WebConfigAction::ForgetNetwork, WebConfigAction::Back};
    return actions[index < 4 ? index : 3];
  }
  return index == 0 ? WebConfigAction::ConnectWifi
                    : WebConfigAction::Back;
}

const char* webConfigActionLabel(WebConfigAction action) {
  switch (action) {
    case WebConfigAction::ConnectWifi: return "Connect to Wi-Fi";
    case WebConfigAction::OpenWebUi: return "Open Web Config";
    case WebConfigAction::ChangeNetwork: return "Change Network";
    case WebConfigAction::CloseWebUi: return "Close Web Config";
    case WebConfigAction::CancelSetup: return "Cancel Setup";
    case WebConfigAction::ForgetNetwork: return "Forget Network";
    case WebConfigAction::Back: return "Back";
    default: return "";
  }
}

const char* webConfigBlockedReason(const Esp32SpiRuntimeStatus& status) {
  if (status.connected_mask != 0) return "Disconnect BT Pads";
  if (status.pairing || status.scanning) return "Cancel BT Pairing";
  if (status.ds3_pairing_armed) return "Cancel DS3 Pairing";
  if (status.bt_output_active) return "Stop BT Output";
  return "Try Again";
}

void renderWebConfig() {
  const Esp32SpiRuntimeStatus status = esp32SpiRuntimeStatus();
  title("Web Config");
  const char* state = !status.portal_supported ? "Update ESP32" :
      (status.portal_provisioning ? "Setup active" :
       (status.portal_active
            ? (status.portal_display_token[0] ? "Web UI ready" :
               "Joining Wi-Fi")
            : (status.wifi_configured ? "Wi-Fi saved" :
               (status.portal_blocked ? "Setup blocked" :
                "Not connected"))));
  // Web Config and Wi-Fi setup take the radio from pads that want to connect.
  constexpr const char* kPadsWait = "BT pads can't connect";
  const bool padsWait = status.bt_input_suspended && status.portal_active;
  if (padsWait && !status.portal_provisioning) {
    rawLine(1, kPadsWait);
  } else {
    line(1, "Status", state);
  }
  if (status.portal_provisioning) {
    char ssid[24] = {};
    char password[16] = {};
    snprintf(ssid, sizeof(ssid), "Adapt-Modern2USB-%02X%02X",
             status.portal_display_token[0],
             status.portal_display_token[1]);
    snprintf(password, sizeof(password), "A%02X%02X%02X%02X",
             status.portal_display_token[2],
             status.portal_display_token[3],
             status.portal_display_token[4],
             status.portal_display_token[5]);
    rawLine(2, ssid);
    line(3, "Key", password);
    line(4, "Browser", "10.77.0.1");
    if (padsWait) rawLine(5, kPadsWait);
  } else if (status.portal_active && status.wifi_configured) {
    char ip[16] = {};
    snprintf(ip, sizeof(ip), "%u.%u.%u.%u",
             status.portal_display_token[0],
             status.portal_display_token[1],
             status.portal_display_token[2],
             status.portal_display_token[3]);
    line(2, "IP",
         status.portal_display_token[0] ? ip : "Waiting");
    char code[5] = {};
    snprintf(code, sizeof(code), "%02X%02X",
             status.portal_display_token[4],
             status.portal_display_token[5]);
    line(3, "Access Code", code);
  } else if (!status.portal_supported) {
    line(2, "Flash ESP32 Firmware");
  } else if (status.wifi_configured) {
    line(2, "Web UI", "Closed");
    // A row drawn twice in one pass would flicker.
    if (!status.portal_blocked) line(3, "Wi-Fi Auto-Reconnect");
  } else {
    line(2, "2.4 GHz Wi-Fi only");
  }
  if (status.portal_blocked && !status.portal_active) {
    line(3, webConfigBlockedReason(status));
  }

  const uint8_t actionCount = webConfigActionCount(status);
  const uint8_t firstActionRow = 8 - actionCount;
  for (uint8_t index = 0; index < actionCount; ++index) {
    const WebConfigAction action = webConfigActionAt(status, index);
    if (action == WebConfigAction::Back) {
      buttonLine(firstActionRow + index, "Back", cursor == index);
    } else {
      line(firstActionRow + index, webConfigActionLabel(action), nullptr, cursor == index);
    }
  }
}

bool loadProfileAtOrAfter(HidMappingProfileList& list, uint8_t start,
                          uint8_t& found) {
  for (uint8_t offset = 0; offset < HID_MAPPING_PROFILE_COUNT; ++offset) {
    const uint8_t index = (start + offset) % HID_MAPPING_PROFILE_COUNT;
    if (list.profiles[index].flags & HID_MAPPING_PROFILE_VALID) {
      found = index;
      return true;
    }
  }
  found = 0;
  return false;
}

void selectNextProfile(int8_t direction) {
  HidMappingProfileList list{};
  hidMappingProfileReadList(list);
  for (uint8_t step = 1; step <= HID_MAPPING_PROFILE_COUNT; ++step) {
    const int16_t candidate = static_cast<int16_t>(profileIndex) + direction * step;
    const uint8_t index = static_cast<uint8_t>(
        (candidate + HID_MAPPING_PROFILE_COUNT * 2) % HID_MAPPING_PROFILE_COUNT);
    if (list.profiles[index].flags & HID_MAPPING_PROFILE_VALID) {
      profileIndex = index;
      return;
    }
  }
}

uint8_t profileCount(const HidMappingProfileList& list) {
  uint8_t count = 0;
  for (const HidMappingProfile& profile : list.profiles) {
    if (profile.flags & HID_MAPPING_PROFILE_VALID) ++count;
  }
  return count;
}

void renderProfiles() {
  HidMappingProfileList list{};
  hidMappingProfileReadList(list);
  uint8_t validIndex = profileIndex;
  const bool hasProfile = loadProfileAtOrAfter(list, profileIndex, validIndex);
  if (hasProfile) profileIndex = validIndex;
  title("Map Profiles");
  char profile[20];
  if (hasProfile) {
    const HidMappingProfile& item = list.profiles[profileIndex];
    snprintf(profile, sizeof(profile), "%u %04X:%04X", profileIndex + 1,
             item.key.vid, item.key.pid);
  } else {
    snprintf(profile, sizeof(profile), "None");
  }
  char count[8];
  snprintf(count, sizeof(count), "%u/32", profileCount(list));
  line(1, "Profile", profile, cursor == 0);
  line(2, "Used", count);
  line(3, "Delete Profile", nullptr, cursor == 1);
  line(4, "Clear All", nullptr, cursor == 2);
  line(5, "New pads start setup");
  line(6, "Export: Adapt.html");
  buttonLine(7, "Back", cursor == 3);
}

void renderAuth() {
  title("Auth Status");
  const outputMode_t mode = canonicalizeOutputMode(outputMode);
  line(1, "Output", getOutputShortName(mode));

  if (mode == OUTPUT_XBOXONE && authOutputModeRequiresAuth(mode)) {
    char value[21] = {};
    const XboxOneAuthSidecarStatus status = xbone_auth_passthrough_status();
    line(2, "Ports", status.supported ? "Any USB 1-4" : "Unavailable");
    if (status.mounted) {
      snprintf(value, sizeof(value), "%04X:%04X", status.vid, status.pid);
    } else if (status.auth_completed) {
      snprintf(value, sizeof(value), "Removed (OK)");
    } else {
      snprintf(value, sizeof(value), "Missing");
    }
    line(3, "Donor", value);
    line(4, "State", status.dongle_ready ? "Ready" :
         (status.mounted ? "Starting" :
          (status.auth_completed ? "Not required" : "Not connected")));
    line(5, "Console", status.auth_completed ? "Unlocked" :
         ((status.console_to_dongle_count || status.dongle_to_console_count)
              ? "Signing in" : "Locked"));
    line(6, status.auth_completed ? "Next" : "Connect",
         status.auth_completed
             ? (status.mounted ? "Remove Donor" : "Use any pad")
             : "Xbox One pad");
  } else {
    AuthStatusRow rows[kAuthStatusRowCount];
    authStatusRows(mode, rows);
    for (uint8_t i = 0; i < kAuthStatusRowCount; ++i) {
      if (rows[i].label[0] != '\0') line(i + 2, rows[i].label, rows[i].value);
    }
  }
  buttonLine(7, "Back", true);
}

void renderDeviceLeds() {
  title("Device LEDs");
  char brightness[8];
  snprintf(brightness, sizeof(brightness), "%u", led_brightness);
  line(1, "Mode", getLedModeName(static_cast<led_mode_t>(led_mode)), cursor == 0);
  line(2, "Brightness", brightness, cursor == 1);
  line(3, "Color", deviceLedColorName(), cursor == 2);
  line(4, "Test LED 1", nullptr, cursor == 3);
  line(5, "Test LED 2", nullptr, cursor == 4);
  line(6, "Test Both", nullptr, cursor == 5);
  renderBottomActions();
}

void renderDiagnostics() {
  const Esp32SpiRuntimeStatus status = esp32SpiRuntimeStatus();
  title("Diagnostics");
  char value[21];
  snprintf(value, sizeof(value), "v%u %s", status.protocol_version,
           status.seen ? "Link OK" : "No link");
  line(1, "ESP32 SPI", value);
  snprintf(value, sizeof(value), "%lums", static_cast<unsigned long>(status.packet_age_ms));
  line(2, "Packet Age", value);
  snprintf(value, sizeof(value), "%lu/%lu",
           static_cast<unsigned long>(status.valid_packets),
           static_cast<unsigned long>(status.invalid_packets));
  line(3, "Valid/bad", value);
  snprintf(value, sizeof(value), "0x%X", status.connected_mask);
  line(4, "BT Connected", value);
  snprintf(value, sizeof(value), "%u", status.bond_count);
  line(5, "BT Bonds", value);
  line(6, "XInput PC Slots", "4 live");
  buttonLine(7, "Back", true);
}

void renderOutputTransport() {
  const Esp32SpiRuntimeStatus status = esp32SpiRuntimeStatus();
  const Modern2UsbActiveOutputTransport active =
      modern2usbBtOutputActiveTransport();
  const bool dirty =
      transportPreferenceWorking != transportPreferenceSnapshot ||
      outputPersonaWorking != outputPersonaSnapshot;
  char activeLabel[16] = {};
  if (active == MODERN2USB_ACTIVE_OUTPUT_WAITING) {
    const uint8_t remaining = modern2usbBtOutputStartupGraceRemainingSeconds();
    if (remaining > 0) {
      snprintf(activeLabel, sizeof(activeLabel), "USB (%us)",
               static_cast<unsigned>(remaining));
    } else {
      snprintf(activeLabel, sizeof(activeLabel), "%s",
               modern2usbBtOutputActiveName());
    }
  } else if (active == MODERN2USB_ACTIVE_OUTPUT_REQUESTING_BLUETOOTH &&
             status.bt_output_status_valid && status.bt_output_ready) {
    snprintf(activeLabel, sizeof(activeLabel), "BT Ready");
  } else {
    snprintf(activeLabel, sizeof(activeLabel), "%s",
             modern2usbBtOutputActiveName());
  }
  title("USB/BT Output");
  line(1, "Output",
       modern2usbBtOutputPreferenceName(transportPreferenceWorking),
       cursor == 0);
  line(2, "BT Controller",
       modern2usbBtOutputPersonaName(outputPersonaWorking),
       cursor == 1);
  line(3, "Active", activeLabel);
  line(4, "BT Link", btOutputLinkStateLabel(status));
  line(5, "BT Host",
       status.bt_output_bonded
           ? (status.bt_output_encrypted ? "Bonded + enc." : "Bond saved")
           : "Not paired");
  line(6, "Forget BT Host", nullptr, cursor == 2);
  renderOutputTransportActions(dirty);
}

void renderPage() {
  beginMenuRenderPass();
  if (pendingConfirmation != DestructiveConfirmation::None) {
    renderDestructiveConfirmation();
    finishMenuRenderPass();
    return;
  }
  switch (activePage) {
    case MODERN2USB_PAGE_PLAYERS: renderPlayers(); break;
    case MODERN2USB_PAGE_CONTROLLER_LEDS: renderControllerLeds(); break;
    case MODERN2USB_PAGE_BLUETOOTH: renderBluetooth(); break;
    case MODERN2USB_PAGE_WEB_CONFIG: renderWebConfig(); break;
    case MODERN2USB_PAGE_MAPPING_PROFILES: renderProfiles(); break;
    case MODERN2USB_PAGE_AUTH: renderAuth(); break;
    case MODERN2USB_PAGE_DEVICE_LEDS: renderDeviceLeds(); break;
    case MODERN2USB_PAGE_DIAGNOSTICS: renderDiagnostics(); break;
    case MODERN2USB_PAGE_OUTPUT_TRANSPORT: renderOutputTransport(); break;
    default: break;
  }
  finishMenuRenderPass();
}

}  // namespace

void openModern2UsbMenuPage(Modern2UsbMenuPage page) {
  activePage = page;
  cursor = 0;
  initialized = false;
  controllerSelectorRoot = false;
  pendingConfirmation = DestructiveConfirmation::None;
  confirmationCursor = 0;
  confirmationReturnCursor = 0;
}

void openModern2UsbControllerSelectorPage() {
  openModern2UsbMenuPage(MODERN2USB_PAGE_PLAYERS);
  controllerSelectorRoot = true;
}

void closeModern2UsbMenuPage() {
  activePage = MODERN2USB_PAGE_NONE;
  initialized = false;
  controllerSelectorRoot = false;
  pendingConfirmation = DestructiveConfirmation::None;
  confirmationCursor = 0;
  confirmationReturnCursor = 0;
  invalidateMenuRenderCache();
}

bool modern2UsbMenuPageActive() { return activePage != MODERN2USB_PAGE_NONE; }

bool finishModern2UsbMenuPageForHold(bool save, bool& rebootRequired) {
  // A page opened this instant has nothing staged. A pending delete question
  // is dropped with the page: a hold never confirms it.
  if (!initialized) return true;
  switch (activePage) {
    case MODERN2USB_PAGE_CONTROLLER_LEDS:
      if (save) controllerFeedbackConfigSave();
      else restoreControllerFeedbackSnapshot();
      return true;
    case MODERN2USB_PAGE_DEVICE_LEDS:
      if (save) saveDeviceLeds();
      else restoreDeviceLedSnapshot();
      return true;
#if defined(ADAPT_FEATURE_BT_AUTO_SLEEP)
    case MODERN2USB_PAGE_BLUETOOTH:
      if (!save || sleepWorking == sleepSnapshot || saveAutoSleepChoice()) return true;
      // The page stays open, and the caller clears the display.
      invalidateMenuRenderCache();
      return false;
#endif
    case MODERN2USB_PAGE_OUTPUT_TRANSPORT:
      if (save && outputTransportChanged()) {
        saveOutputTransport();
        rebootRequired = true;
      }
      return true;
    default:
      return true;
  }
}

bool handleModern2UsbMenuPage(
    const MenuControllerInput& ctrl, bool btnNavigateJustPressed,
    bool btnChangeJustPressed, uint8_t selectedVisible, uint8_t scrollOffset,
    bool bottomRight) {
  if (activePage == MODERN2USB_PAGE_NONE) return false;
  if (!initialized) {
    // Quick Settings returns directly to the selector, bypassing Home's
    // acknowledgement. Let it finish before clearing the panel for the list.
    if (controllerSelectorRoot && renderMenuActionFeedback()) return true;
    clearMenuDisplay();
    if (activePage == MODERN2USB_PAGE_CONTROLLER_LEDS) {
      captureControllerFeedbackSnapshot();
    } else if (activePage == MODERN2USB_PAGE_DEVICE_LEDS) {
      captureDeviceLedSnapshot();
#if defined(ADAPT_FEATURE_BT_AUTO_SLEEP)
    } else if (activePage == MODERN2USB_PAGE_BLUETOOTH) {
      sleepSnapshot = sleepWorking = btAutoSleepMinutes;
#endif
    } else if (activePage == MODERN2USB_PAGE_OUTPUT_TRANSPORT) {
      transportPreferenceSnapshot = static_cast<uint8_t>(
          loadSettingValue(SettingId::ProductOutputTransport, RZORD_NONE));
      transportPreferenceWorking = transportPreferenceSnapshot;
      outputPersonaSnapshot = static_cast<uint8_t>(
          loadSettingValue(SettingId::ProductWirelessOutputPersona, RZORD_NONE));
      outputPersonaWorking = outputPersonaSnapshot;
    }
    initialized = true;
  }

  if (pendingConfirmation != DestructiveConfirmation::None) {
    if (ctrl.bJust) {
      cancelDestructiveConfirmation();
    } else if (ctrl.downJust || ctrl.upJust || ctrl.leftJust || ctrl.rightJust ||
               btnNavigateJustPressed) {
      confirmationCursor ^= 1u;
      buzzer.playMenuNav();
    } else if (activate(ctrl, btnChangeJustPressed)) {
      if (confirmationCursor == 0) {
        cancelDestructiveConfirmation();
      } else {
        executeDestructiveConfirmation();
      }
    }
    renderPage();
    return true;
  }

  if (ctrl.bJust) {
    if (activePage == MODERN2USB_PAGE_CONTROLLER_LEDS) {
      restoreControllerFeedbackSnapshot();
    } else if (activePage == MODERN2USB_PAGE_DEVICE_LEDS) {
      restoreDeviceLedSnapshot();
    }
    buzzer.playError();
    leave(selectedVisible, scrollOffset, bottomRight);
    return true;
  }

  switch (activePage) {
    case MODERN2USB_PAGE_PLAYERS:
      moveCursor(5, ctrl, btnNavigateJustPressed);
      if (activate(ctrl, btnChangeJustPressed)) {
        if (cursor == 0) {
          closeModern2UsbMenuPage();
          clearMenuDisplay();
          openCombinedControllerSettingsMenu();
          return true;
        }
        if (cursor <= 4) {
          const uint8_t player = cursor - 1;
          UsbBtPlayerInfo info{};
          if (usbBtGetPlayerInfo(player, &info) && info.connected) {
            setSelectedControllerPlayer(player);
            closeModern2UsbMenuPage();
            clearMenuDisplay();
            openCombinedControllerSettingsMenu();
            return true;
          }
          buzzer.playError();
        } else {
          buzzer.playMenuNav();
          leave(selectedVisible, scrollOffset, bottomRight);
          return true;
        }
      }
      break;

    case MODERN2USB_PAGE_CONTROLLER_LEDS:
      {
      const bool rgbCapable =
          usbBtPlayerSupportsRgbLed(selectedControllerPlayer());
      const uint8_t cancelIndex = rgbCapable ? 5 : 2;
      const uint8_t saveIndex = rgbCapable ? 6 : 3;
      if (cursor > saveIndex) cursor = 0;
      moveCursor(saveIndex, ctrl, btnNavigateJustPressed);
      if (cursor == 0 && (ctrl.leftJust || ctrl.rightJust)) {
        selectControllerPlayer(ctrl.rightJust ? 1 : -1);
        cursor = 0;
        buzzer.playMenuNav();
      } else if (activate(ctrl, btnChangeJustPressed)) {
        if (cursor == 0) {
          selectControllerPlayer();
          cursor = 0;
        } else if (rgbCapable && cursor == 1) {
          setControllerLedMode(static_cast<ControllerLedMode>((controllerLedMode() + 1) % 3));
        } else if (rgbCapable && cursor == 2) {
          setControllerLedBrightness((controllerLedBrightness() + 1) % 3);
        } else if (rgbCapable && cursor == 3) {
          setControllerLedCustomColor(kColorPresets[(currentColorPreset() + 1) %
              (sizeof(kColorPresets) / sizeof(kColorPresets[0]))]);
        } else if ((rgbCapable && cursor == 4) ||
                   (!rgbCapable && cursor == 1)) {
          identifyControllerPlayer(selectedControllerPlayer());
        } else if (cursor == cancelIndex) {
          restoreControllerFeedbackSnapshot();
          buzzer.playError();
          leave(selectedVisible, scrollOffset, bottomRight);
          return true;
        } else if (cursor == saveIndex) {
          controllerFeedbackConfigSave();
          buzzer.playSave();
          leave(selectedVisible, scrollOffset, bottomRight);
          return true;
        }
        buzzer.playMenuNav();
      }
      break;
      }

    case MODERN2USB_PAGE_BLUETOOTH: {
      if (bluetoothOutputOwnsRadio()) {
        moveCursor(1, ctrl, btnNavigateJustPressed);
        if (activate(ctrl, btnChangeJustPressed)) {
          const Esp32SpiRuntimeStatus status = esp32SpiRuntimeStatus();
          if (cursor == 0) {
            if (status.bt_output_bonded) {
              startDestructiveConfirmation(
                  DestructiveConfirmation::ForgetOutputBond, cursor);
            } else {
              buzzer.playError();
            }
          } else {
            buzzer.playMenuNav();
            leave(selectedVisible, scrollOffset, bottomRight);
            return true;
          }
        }
        break;
      }
      moveCursor(kBluetoothBack, ctrl, btnNavigateJustPressed);
      const Esp32SpiRuntimeStatus status = esp32SpiRuntimeStatus();
#if defined(ADAPT_FEATURE_BT_AUTO_SLEEP)
      if (cursor == 5 && (ctrl.leftJust || activate(ctrl, btnChangeJustPressed))) {
        cycleSleepMinutes(ctrl.leftJust);
        buzzer.playMenuNav();
        break;
      }
#endif
      if (cursor == 1 && (ctrl.leftJust || ctrl.rightJust) && status.bond_count) {
        const int8_t direction = ctrl.rightJust ? 1 : -1;
        const uint8_t next = static_cast<uint8_t>(
            (status.selected_bond_index + status.bond_count + direction) % status.bond_count);
        esp32SpiSelectBond(next);
        buzzer.playMenuNav();
      } else if (activate(ctrl, btnChangeJustPressed)) {
        if (cursor == 0) bluetooth_pairing_request(BLUETOOTH_PAIRING_SOURCE_MENU);
        else if (cursor == 2) esp32SpiRequestReconnectBond(status.selected_bond_index);
        else if (cursor == 3) esp32SpiRequestForgetBond(status.selected_bond_index);
        else if (cursor == 4) {
          startDestructiveConfirmation(
              DestructiveConfirmation::ForgetAllBonds, cursor);
        }
        else if (cursor == kBluetoothBack) {
#if defined(ADAPT_FEATURE_BT_AUTO_SLEEP)
          if (sleepWorking != sleepSnapshot) {
            if (!saveAutoSleepChoice()) {
              buzzer.playError();
              break;
            }
            buzzer.playSave();
          } else
#endif
          {
            buzzer.playMenuNav();
          }
          leave(selectedVisible, scrollOffset, bottomRight);
          return true;
        }
        buzzer.playMenuNav();
      }
      break;
    }

    case MODERN2USB_PAGE_WEB_CONFIG: {
      const Esp32SpiRuntimeStatus status = esp32SpiRuntimeStatus();
      const uint8_t actionCount = webConfigActionCount(status);
      if (cursor >= actionCount) cursor = 0;
      moveCursor(actionCount - 1, ctrl, btnNavigateJustPressed);
      if (activate(ctrl, btnChangeJustPressed)) {
        const WebConfigAction action = webConfigActionAt(status, cursor);
        switch (action) {
          case WebConfigAction::ConnectWifi:
          case WebConfigAction::ChangeNetwork:
            if (!status.portal_supported ||
                esp32SpiWifiSetupBusy(status)) {
              buzzer.playError();
            } else {
              esp32SpiStartWifiSetup();
              buzzer.playMenuNav();
            }
            break;
          case WebConfigAction::OpenWebUi:
            if (esp32SpiPortalRadioBusy(status)) {
              buzzer.playError();
            } else {
              esp32SpiSetPortalEnabled(true);
              buzzer.playMenuNav();
            }
            break;
          case WebConfigAction::CloseWebUi:
          case WebConfigAction::CancelSetup:
            esp32SpiSetPortalEnabled(false);
            buzzer.playMenuNav();
            break;
          case WebConfigAction::ForgetNetwork:
            startDestructiveConfirmation(
                DestructiveConfirmation::ForgetWifi, cursor);
            break;
          case WebConfigAction::Back:
            buzzer.playMenuNav();
            leave(selectedVisible, scrollOffset, bottomRight);
            return true;
          default:
            buzzer.playError();
            break;
        }
      }
      break;
    }

    case MODERN2USB_PAGE_MAPPING_PROFILES: {
      moveCursor(3, ctrl, btnNavigateJustPressed);
      if (cursor == 0 && (ctrl.leftJust || ctrl.rightJust)) {
        selectNextProfile(ctrl.rightJust ? 1 : -1);
        buzzer.playMenuNav();
      } else if (activate(ctrl, btnChangeJustPressed)) {
        HidMappingProfileList list{};
        hidMappingProfileReadList(list);
        if (cursor == 1 &&
            (list.profiles[profileIndex].flags & HID_MAPPING_PROFILE_VALID)) {
          if (hidMappingProfileRemove(list.profiles[profileIndex].key)) {
            reboot();
          }
        } else if (cursor == 2) {
          startDestructiveConfirmation(
              DestructiveConfirmation::ClearAllProfiles, cursor);
        } else if (cursor == 3) {
          buzzer.playMenuNav();
          leave(selectedVisible, scrollOffset, bottomRight);
          return true;
        }
        buzzer.playMenuNav();
      }
      break;
    }

    case MODERN2USB_PAGE_DEVICE_LEDS:
      moveCursor(7, ctrl, btnNavigateJustPressed);
      if (activate(ctrl, btnChangeJustPressed)) {
        if (cursor == 0) {
          led_mode = (led_mode + 1) % LED_MODE_LAST;
          rgbLed.setMode(static_cast<led_mode_t>(led_mode));
          rgbLed.setEnabled(led_mode != LED_MODE_OFF);
        } else if (cursor == 1) {
          led_brightness = led_brightness >= 224 ? 32 : led_brightness + 32;
          rgbLed.setBrightness(led_brightness);
        } else if (cursor == 2) {
          if (deviceLedModeUsesSelectedColor()) {
            setDeviceLedColorPreset(
                (deviceLedColorPreset() + 1) %
                (sizeof(kColorPresetNames) / sizeof(kColorPresetNames[0])));
            applyDeviceLedBaseColor();
          }
        } else if (cursor >= 3 && cursor <= 5) {
          rgbLed.showDebugPattern(cursor == 3 ? 0x01 : cursor == 4 ? 0x02 : 0x03);
        } else if (cursor == 6) {
          restoreDeviceLedSnapshot();
          buzzer.playError();
          leave(selectedVisible, scrollOffset, bottomRight);
          return true;
        } else if (cursor == 7) {
          saveDeviceLeds();
          buzzer.playSave();
          leave(selectedVisible, scrollOffset, bottomRight);
          return true;
        }
        buzzer.playMenuNav();
      }
      break;

    case MODERN2USB_PAGE_AUTH:
    case MODERN2USB_PAGE_DIAGNOSTICS:
      if (activate(ctrl, btnChangeJustPressed) || btnNavigateJustPressed) {
        buzzer.playMenuNav();
        leave(selectedVisible, scrollOffset, bottomRight);
        return true;
      }
      break;

    case MODERN2USB_PAGE_OUTPUT_TRANSPORT:
      moveCursor(4, ctrl, btnNavigateJustPressed);
      if (cursor <= 1 && (ctrl.leftJust || ctrl.rightJust)) {
        const int8_t direction = ctrl.rightJust ? 1 : -1;
        if (cursor == 0) {
          transportPreferenceWorking = static_cast<uint8_t>(
              (transportPreferenceWorking +
               MODERN2USB_OUTPUT_TRANSPORT_COUNT + direction) %
              MODERN2USB_OUTPUT_TRANSPORT_COUNT);
        } else {
          outputPersonaWorking = static_cast<uint8_t>(
              (outputPersonaWorking +
               ESP32_SPI_BT_OUTPUT_PERSONA_COUNT + direction) %
              ESP32_SPI_BT_OUTPUT_PERSONA_COUNT);
        }
        buzzer.playMenuNav();
      } else if (cursor == 3 && ctrl.rightJust) {
        cursor = 4;
        buzzer.playMenuNav();
      } else if (cursor == 4 && ctrl.leftJust) {
        cursor = 3;
        buzzer.playMenuNav();
      } else if (activate(ctrl, btnChangeJustPressed)) {
        if (cursor == 0) {
          transportPreferenceWorking = static_cast<uint8_t>(
              (transportPreferenceWorking + 1u) %
              MODERN2USB_OUTPUT_TRANSPORT_COUNT);
          buzzer.playMenuNav();
        } else if (cursor == 1) {
          outputPersonaWorking = static_cast<uint8_t>(
              (outputPersonaWorking + 1u) %
              ESP32_SPI_BT_OUTPUT_PERSONA_COUNT);
          buzzer.playMenuNav();
        } else if (cursor == 2) {
          startDestructiveConfirmation(
              DestructiveConfirmation::ForgetOutputBond, cursor);
          buzzer.playMenuNav();
        } else if (cursor == 3) {
          transportPreferenceWorking = transportPreferenceSnapshot;
          outputPersonaWorking = outputPersonaSnapshot;
          buzzer.playError();
          leave(selectedVisible, scrollOffset, bottomRight);
          return true;
        } else {
          if (!outputTransportChanged()) {
            buzzer.playMenuNav();
            leave(selectedVisible, scrollOffset, bottomRight);
            return true;
          }
          saveOutputTransport();
          buzzer.playSave();
          waitWithBuzzerUpdates(250);
          reboot();
          return true;
        }
      }
      break;

    default:
      break;
  }

  renderPage();
  return true;
}

#else

void openModern2UsbMenuPage(Modern2UsbMenuPage) {}
void openModern2UsbControllerSelectorPage() {}
void closeModern2UsbMenuPage() {}
bool modern2UsbMenuPageActive() { return false; }
bool finishModern2UsbMenuPageForHold(bool, bool&) { return true; }
bool handleModern2UsbMenuPage(const MenuControllerInput&, bool, bool, uint8_t,
                           uint8_t, bool) { return false; }

#endif
