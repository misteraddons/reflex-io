#include "Input_Snes.h"
#include "../../core/classic_mouse_motion.h"
#include "../../core/controller_frame_state.h"
#include "../../core/device_runtime_state.h"
#include "../../menu/menu_ui_state.h"
#include "../../output/output_runtime_state.h"
#include "../../output/runtime/output_boot_runtime.h"
#include "../autodetect/input_autodetect_runtime.h"
#include "../runtime/input_frame_runtime.h"
#include "../shared/input_button_bits.h"

RZInputSnes::RZInputSnes() : RZInputModule() { }

RZInputSnes::~RZInputSnes() {
  releaseFamicomKeyboardPorts();
  releaseHyperShotPorts();
  if (usesSinglePhysicalPort()) {
    for (uint8_t port = 0; port < input_ports; ++port) {
      if (!snes[port]) continue;
      const auto& pins = input_snes_config[port];
      pinMode(pins.clk, INPUT);
      pinMode(pins.lat, INPUT);
      pinMode(pins.dat0, INPUT);
    }
  }
  releaseInputPortObjects(snes);
}

bool RZInputSnes::usesSinglePhysicalPort() const {
  return physical_port_enabled(0) != physical_port_enabled(1);
}

bool RZInputSnes::confirmDisconnect(uint8_t index) {
  if (index >= MAX_USB_OUT)
    return false;
  if (disconnect_confirm_frames[index] < DISCONNECT_CONFIRM_FRAMES) {
    disconnect_confirm_frames[index]++;
    return false;
  }
  return true;
}

bool RZInputSnes::recentControllerSlotPresent() const {
  const uint32_t now = millis();
  for (uint8_t i = 0; i < MAX_USB_OUT; ++i) {
    if (dtype[i] == SNES_DEVICE_NONE ||
        dtype[i] == SNES_DEVICE_NOTSUPPORTED ||
        slotLastSeenMs[i] == 0) {
      continue;
    }
    if ((uint32_t)(now - slotLastSeenMs[i]) <= HOTSWAP_RECENT_SLOT_GRACE_MS) {
      return true;
    }
  }
  return false;
}

bool RZInputSnes::is_port_connected(const uint8_t index) {
  if (index >= input_ports) {
    return false;
  }

  for (uint8_t slot = 0; slot < MAX_USB_OUT; ++slot) {
    if (slot_physical_port[slot] == index &&
        dtype[slot] != SNES_DEVICE_NONE &&
        dtype[slot] != SNES_DEVICE_NOTSUPPORTED) {
      return true;
    }
  }

  return false;
}

bool RZInputSnes::hasPhysicalConnectionForHotSwap() const {
  for (uint8_t i = 0; i < MAX_USB_OUT; ++i) {
    if (dtype[i] != SNES_DEVICE_NONE &&
        dtype[i] != SNES_DEVICE_NOTSUPPORTED &&
        inputFrameConst(i).connected) {
      return true;
    }
  }
  return false;
}

const char* RZInputSnes::physicalConnectionDisplayName() const {
  if (!recentControllerSlotPresent()) {
    return nullptr;
  }
  switch (deviceMode) {
    #if defined(ENABLE_INPUT_NES)
    case RZORD_NES:
      return menu_powerpad_mode == NES_DEVICE_FAMICOM_KEYBOARD ? "FC Keyboard" : "NES Pad";
    #endif
    #if defined(ENABLE_INPUT_VBOY)
    case RZORD_VBOY: return "VB Pad";
    #endif
    default: return "SNES Pad";
  }
}

void RZInputSnes::applySnesFrameIdentity(uint8_t port, uint8_t index, controller_state_t& frame) {
  frame.HAS_BTN_HOME = 0;

  bool this_port_has_fourscore = (port == 0 && snes_debug_fourscore0)
                              || (port == 1 && snes_debug_fourscore1);
  bool this_port_has_multitap = (port == 0 && snes_debug_mtap_enabled0 && snes_debug_tap0 > 0)
                             || (port == 1 && snes_debug_mtap_enabled1 && snes_debug_tap1 > 0);
  if (this_port_has_fourscore) {
    setInputFrameTypeName(frame, "Four Score");
    return;
  }
  if (this_port_has_multitap) {
    setInputFrameTypeName(frame, "Multitap");
    if (index < MAX_USB_OUT && dtype[index] == SNES_DEVICE_NTT) {
      frame.HAS_BTN_HOME = 1;
    }
    return;
  }

  SnesDeviceType_Enum type = (index < MAX_USB_OUT) ? dtype[index] : SNES_DEVICE_NONE;
  if (type == SNES_DEVICE_NTT && port < input_ports && fcnet_active[port]) {
    setInputFrameTypeName(frame, "FC Network");
    frame.HAS_BTN_HOME = 1;
    return;
  }
  if (type == SNES_DEVICE_NES && port < input_ports && hori_active[port]) {
    setInputFrameTypeName(frame, "Hori Track");
    return;
  }
  switch (getInternalMode()) {
    case 1:
      if (type == SNES_DEVICE_NES_POWERPAD) {
        setInputFrameTypeName(frame, "Power Pad");
      } else if (type == SNES_DEVICE_NES_ZAPPER) {
        setInputFrameTypeName(frame, "Zapper");
      } else if (type == SNES_DEVICE_MOUSE) {
        setInputFrameTypeName(frame, "SNES Mouse");
      } else if (type == SNES_DEVICE_NES) {
        setInputFrameTypeName(frame, "NES Pad");
      } else if (type == SNES_DEVICE_NTT) {
        setInputFrameTypeName(frame, "NTT Data");
        frame.HAS_BTN_HOME = 1;
      } else if (type == SNES_DEVICE_VB) {
        setInputFrameTypeName(frame, "VB Pad");
      } else if (type == SNES_DEVICE_PAD) {
        setInputFrameTypeName(frame, "SNES Pad");
      } else {
        setInputFrameTypeName(frame, "NES Pad");
      }
      break;
    case 2:
      if (type == SNES_DEVICE_MOUSE) {
        setInputFrameTypeName(frame, "SNES Mouse");
      } else if (type == SNES_DEVICE_NTT) {
        setInputFrameTypeName(frame, "NTT Data");
        frame.HAS_BTN_HOME = 1;
      } else if (type == SNES_DEVICE_NES) {
        setInputFrameTypeName(frame, "NES Pad");
      } else if (type == SNES_DEVICE_VB) {
        setInputFrameTypeName(frame, "VB Pad");
      } else {
        setInputFrameTypeName(frame, "SNES Pad");
      }
      break;
    case 3:
      if (type == SNES_DEVICE_VB) {
        setInputFrameTypeName(frame, "VB Pad");
      } else if (type == SNES_DEVICE_MOUSE) {
        setInputFrameTypeName(frame, "SNES Mouse");
      } else if (type == SNES_DEVICE_NTT) {
        setInputFrameTypeName(frame, "NTT Data");
        frame.HAS_BTN_HOME = 1;
      } else if (type == SNES_DEVICE_NES) {
        setInputFrameTypeName(frame, "NES Pad");
      } else if (type == SNES_DEVICE_PAD) {
        setInputFrameTypeName(frame, "SNES Pad");
      } else {
        setInputFrameTypeName(frame, "VB Pad");
      }
      break;
    default:
      clearInputFrameTypeName(frame);
      break;
  }
}

void RZInputSnes::clearDisconnectConfirm(uint8_t index) {
  if (index < MAX_USB_OUT) {
    disconnect_confirm_frames[index] = 0;
  }
}

void RZInputSnes::clearTypeCandidate(uint8_t index) {
  if (index < MAX_USB_OUT) {
    candidate_type[index] = SNES_DEVICE_NONE;
    candidate_type_frames[index] = 0;
  }
}

void RZInputSnes::noteGlitchFrame(uint8_t index) {
  if (index < MAX_USB_OUT && glitch_frames[index] < 0xFFFF) {
    glitch_frames[index]++;
  }
}

bool RZInputSnes::snesRumbleTechEnabled() const {
  // RumbleTech presents as a normal SNES pad. Support is automatic in SNES
  // mode; the old persisted opt-in bit is ignored for runtime behavior.
  return deviceMode == RZORD_SNES;
}

void RZInputSnes::requestSafeSnesPoll(uint8_t port, uint32_t now_ms) {
  if (port >= input_ports) {
    return;
  }
  safe_poll_until_ms[port] = now_ms + SNES_SAFE_POLL_HOLD_MS;
}

bool RZInputSnes::snesSafePollActive(uint32_t now_ms) const {
  for (uint8_t port = 0; port < input_ports; ++port) {
    if (safe_poll_until_ms[port] != 0 &&
        static_cast<uint32_t>(safe_poll_until_ms[port] - now_ms - 1u) < SNES_SAFE_POLL_HOLD_MS) {
      return true;
    }
  }
  return false;
}

SnesDeviceType_Enum RZInputSnes::confirmStableType(uint8_t index, SnesDeviceType_Enum observedType) {
  if (index >= MAX_USB_OUT) {
    return observedType;
  }

  if (dtype[index] == SNES_DEVICE_NONE ||
      dtype[index] == SNES_DEVICE_NOTSUPPORTED ||
      observedType == dtype[index]) {
    clearTypeCandidate(index);
    return observedType;
  }

  if (candidate_type[index] != observedType) {
    candidate_type[index] = observedType;
    candidate_type_frames[index] = 1;
  } else if (candidate_type_frames[index] < TYPE_CHANGE_CONFIRM_FRAMES) {
    candidate_type_frames[index]++;
  }

  if (candidate_type_frames[index] >= TYPE_CHANGE_CONFIRM_FRAMES) {
    clearTypeCandidate(index);
    return observedType;
  }

  return dtype[index];
}

bool RZInputSnes::rejectUnstableNesFrame(uint8_t index, const SnesController& sc, uint32_t nowMs) {
  if (index >= MAX_USB_OUT) {
    return false;
  }
  const auto observed = sc.deviceType();
  if (observed == SNES_DEVICE_NES_POWERPAD || observed == SNES_DEVICE_NES_ZAPPER ||
      observed == SNES_DEVICE_NES_FOURSCORE) {
    return false;
  }
  // A Famicom Network Controller is a Famicom device read by its own reader,
  // which only hands on a frame that carries its signature.
  if (slot_physical_port[index] < input_ports && fcnet_active[slot_physical_port[index]]) {
    return false;
  }
  // An explicitly selected/resolved NES session must not start publishing VB
  // after the old slot times out. Only the outer Auto scan may select a new
  // input family; manual NES remains NES. Accessories retain their own path.
  if (dtype[index] != SNES_DEVICE_NES && getInternalMode() != 1) {
    return false;
  }
  if (sc.deviceType() == SNES_DEVICE_NES &&
      (sc.currentState.digital & 0xFF00) == 0xFF00 &&
      sc.currentState.digital != 0xFFFF) {
    return false;
  }

  // NES buttons cannot alter its trailing signature. SnesLib may normalize a
  // damaged tail into VB's button-bearing ID; the fast reader instead supplies
  // ID 0xF, so also validate all eight tail bits in digital. Reject the frame before
  // mapping it or allowing it to renew presence/change the established identity.
  clearTypeCandidate(index);
  noteGlitchFrame(index);
  noteSnesPadInvalidId(index);
  setSnesPadDebugFiltered(index, stable_digital[index]);
  if (uint32_t(nowMs - slotLastSeenMs[index]) >= SLOT_DISCONNECT_DEBOUNCE_MS) {
    // Bound held-state recovery. A broken connection must release all inputs;
    // a real controller swap can acquire a fresh identity after this loss.
    resetState(index);
    setDisconnected(index);
  }
  return true;
}

void RZInputSnes::setDisconnected(uint8_t index, SnesDeviceType_Enum newType) {
  if (index >= MAX_USB_OUT)
    return;
  controller_state_t& frame = inputFrame(index);
  dtype[index] = newType;
  slotLastSeenMs[index] = 0;
  slot_physical_port[index] = 0xFF;
  stable_digital[index] = 0;
  setSnesPadDebugRaw(index, 0xFF, 0, 0);
  setSnesPadDebugFiltered(index, 0);
  pending_non_dpad_press[index] = 0;
  pending_non_dpad_press_frames[index] = 0;
  digital_filter_initialized[index] = false;
  clearTypeCandidate(index);
  setInputFrameConnected(frame, false);
  clearInputFrameTypeName(frame);
  clearDisconnectConfirm(index);
  setUpdated(index);
}

SnesDeviceType_Enum RZInputSnes::effectiveDeviceType(const SnesController& sc) {
  return sc.deviceType();
}

bool RZInputSnes::isStableSnesPadTransientType(uint8_t index, SnesDeviceType_Enum observedType) {
  return getInternalMode() == 2 &&
         index < MAX_USB_OUT &&
         dtype[index] == SNES_DEVICE_PAD &&
         (observedType == SNES_DEVICE_NES || observedType == SNES_DEVICE_NTT);
}

uint16_t RZInputSnes::stabilizeSnesPadDigital(uint8_t index, uint16_t rawDigital, SnesDeviceType_Enum type) {
  if (index >= MAX_USB_OUT) {
    return rawDigital;
  }

  uint16_t rawDpad = rawDigital & SNES_DPAD_DIGITAL_MASK;
  const bool impossibleDpad =
    ((rawDpad & (SNES_UP | SNES_DOWN)) == (SNES_UP | SNES_DOWN)) ||
    ((rawDpad & (SNES_LEFT | SNES_RIGHT)) == (SNES_LEFT | SNES_RIGHT));
  if (impossibleDpad) {
    rawDigital &= ~SNES_DPAD_DIGITAL_MASK;
    rawDpad = 0;
    noteSnesPadFilterDrop(index);
  }

  // SNES Pad digital reads are passed through without held-button confirmation.
  // The stable copy is only kept so obvious skipped glitch frames can reuse the
  // last valid value for debug/output fallback.
  (void)type;
  stable_digital[index] = rawDigital;
  setSnesPadDebugFiltered(index, rawDigital);
  pending_non_dpad_press[index] = 0;
  pending_non_dpad_press_frames[index] = 0;
  digital_filter_initialized[index] = true;
  return rawDigital;
}

SnesDeviceType_Enum RZInputSnes::normalizeVirtualBoyObservedType(uint8_t index, const SnesController& sc, SnesDeviceType_Enum observedType) {
  const bool stableVirtualBoy = index < MAX_USB_OUT && dtype[index] == SNES_DEVICE_VB;
  const bool virtualBoyMode = getInternalMode() == 3;
  const bool snesFamilyAlias =
      observedType == SNES_DEVICE_PAD ||
      observedType == SNES_DEVICE_NTT ||
      observedType == SNES_DEVICE_MOUSE ||
      observedType == SNES_DEVICE_NOTSUPPORTED;

  // Virtual Boy A/B share the ID nibble. In VB mode, do not let active-button
  // frames reclassify the controller as another SNES-family device.
  if ((stableVirtualBoy || virtualBoyMode) && snesFamilyAlias) {
    return SNES_DEVICE_VB;
  }

  return observedType;
}

uint8_t RZInputSnes::virtualBoyABBits(const SnesController& sc) {
  uint8_t source = (sc.currentState.id == 0x4)
    ? static_cast<uint8_t>(sc.currentState.extended)
    : sc.currentState.id;
  return source & 0x03;
}

bool RZInputSnes::isRumbleTechDetected(uint8_t port) {
  if (port >= input_ports || getInternalMode() != 2)
    return false;
  if (snes[port]->getMultitapPorts() || snes[port]->isPowerPadMode() ||
      snes[port]->isZapperMode() || snes[port]->isFourScoreDetected()) {
    return false;
  }
  if (snes[port]->getControllerCount() == 0)
    return false;

  const SnesController& sc = snes[port]->getSnesController(0);
  // RumbleTech presents as a normal SNES pad on input reads; there is no unique ID.
  return (sc.deviceType() == SNES_DEVICE_PAD);
}

bool RZInputSnes::isRumbleTechLatched(uint8_t port) const {
  return (port < input_ports && rumble_detect_confidence[port] >= RUMBLE_DETECT_THRESHOLD);
}

void RZInputSnes::updateRumbleTechDetection(uint8_t port, bool detected_now) {
  if (port >= input_ports)
    return;

  uint8_t& confidence = rumble_detect_confidence[port];
  if (detected_now) {
    if (confidence < RUMBLE_DETECT_MAX)
      confidence++;
  } else if (confidence > 0) {
    confidence--;
  }

  bool detected = (confidence >= RUMBLE_DETECT_THRESHOLD);
  if (port == 0) {
    snes_rumbletech_detected0 = detected;
  } else if (port == 1) {
    snes_rumbletech_detected1 = detected;
  }
}

void RZInputSnes::clearRumbleTechDetection() {
  for (uint8_t port = 0; port < input_ports; ++port) {
    rumble_detect_confidence[port] = 0;
  }
  snes_rumbletech_detected0 = false;
  snes_rumbletech_detected1 = false;
}

bool __not_in_flash_func(RZInputSnes::standardPadFastPathEligible)(uint8_t port, uint8_t index, const SnesController& sc,
                                                                    uint8_t portControllerCount, bool safePollActive) {
  if (port >= input_ports || index >= MAX_USB_OUT || safePollActive) {
    return false;
  }
  if (portControllerCount != 1 || snes[port]->getMultitapPorts() ||
      snes[port]->isPowerPadMode() || snes[port]->isZapperMode()) {
    return false;
  }

  const SnesDeviceType_Enum observedType = sc.deviceType();
  switch (getInternalMode()) {
    case 1:
      return dtype[index] == SNES_DEVICE_NES && observedType == SNES_DEVICE_NES;
    case 2:
      return dtype[index] == SNES_DEVICE_PAD && observedType == SNES_DEVICE_PAD;
    default:
      return false;
  }
}

void __not_in_flash_func(RZInputSnes::applyStandardPadFastPathIdentity)(controller_state_t& frame, bool nesMode) {
  frame.HAS_BTN_HOME = 0;

  const char* name = nesMode ? "NES Pad" : "SNES Pad";
  uint8_t i = 0;
  bool matches = true;
  for (; i < sizeof(frame.controller_type_name) - 1 && name[i] != '\0'; ++i) {
    if (frame.controller_type_name[i] != name[i]) {
      matches = false;
      break;
    }
  }
  if (matches && name[i] == '\0' && frame.controller_type_name[i] == '\0') {
    return;
  }

  for (i = 0; i < sizeof(frame.controller_type_name) - 1 && name[i] != '\0'; ++i) {
    frame.controller_type_name[i] = name[i];
  }
  frame.controller_type_name[i] = '\0';
}

static uint32_t __not_in_flash_func(mapStandardSnesDigitalToButtons)(uint16_t digital, bool nesMode) {
  uint32_t buttons = 0;
  buttons |= (digital & SNES_UP)     ? INPUT_PAD_U  : 0;
  buttons |= (digital & SNES_DOWN)   ? INPUT_PAD_D  : 0;
  buttons |= (digital & SNES_LEFT)   ? INPUT_PAD_L  : 0;
  buttons |= (digital & SNES_RIGHT)  ? INPUT_PAD_R  : 0;
  buttons |= (digital & SNES_SELECT) ? INPUT_SELECT : 0;
  buttons |= (digital & SNES_START)  ? INPUT_START  : 0;

  if (nesMode) {
    buttons |= (digital & SNES_B) ? INPUT_A : 0;
    buttons |= (digital & SNES_Y) ? INPUT_B : 0;
  } else {
    buttons |= (digital & SNES_A) ? INPUT_A  : 0;
    buttons |= (digital & SNES_B) ? INPUT_B  : 0;
    buttons |= (digital & SNES_X) ? INPUT_X  : 0;
    buttons |= (digital & SNES_Y) ? INPUT_Y  : 0;
    buttons |= (digital & SNES_L) ? INPUT_L1 : 0;
    buttons |= (digital & SNES_R) ? INPUT_R1 : 0;
  }

  return buttons;
}

void __not_in_flash_func(RZInputSnes::mapStandardPadFastPath)(uint8_t port, uint8_t index, const SnesController& sc, uint32_t nowMs) {
  controller_state_t& frame = inputFrame(index);
  const uint16_t digital = sc.currentState.digital;
  stable_digital[index] = digital;
  digital_filter_initialized[index] = true;
  setSnesPadDebugFiltered(index, digital);
  slotLastSeenMs[index] = nowMs;
  clearDisconnectConfirm(index);
  clearTypeCandidate(index);

  if (!sc.stateChanged() && frame.connected && frame.controller_type_name[0] != '\0') {
    return;
  }

  const bool nesMode = dtype[index] == SNES_DEVICE_NES;
  frame.digital_buttons = mapStandardSnesDigitalToButtons(digital, nesMode);
  frame.connected = true;
  applyStandardPadFastPathIdentity(frame, nesMode);
  setUpdated(index);
}

bool __not_in_flash_func(RZInputSnes::tryFastPollStandardNes)(uint8_t port, uint8_t index) {
  if (getInternalMode() != 1 || port >= input_ports || index >= MAX_USB_OUT) {
    return false;
  }
  if (snesSafePollActive(millis())) {
    return false;
  }
  if (dtype[index] != SNES_DEVICE_NES || snes[port]->getMultitapPorts() ||
      snes[port]->isFourScoreDetected() || snes[port]->isPowerPadMode() ||
      snes[port]->isZapperMode()) {
    nes_fast_validate_count[port] = 0;
    return false;
  }

  uint8_t& validateCount = nes_fast_validate_count[port];
  validateCount++;
  if (validateCount >= NES_FAST_FULL_VALIDATE_POLLS) {
    validateCount = 0;
    return false;
  }

  if (!snes[port]->fastPollStandardNes()) {
    validateCount = 0;
    return false;
  }
  return true;
}

uint8_t RZInputSnes::toSnesRumbleNibble(uint8_t value) const {
  if (value == 0)
    return 0;

  uint16_t scaled = (uint16_t(value) * 15u + 127u) / 255u;
  if (scaled == 0)
    scaled = 1;
  if (scaled > 15)
    scaled = 15;
  return (uint8_t)scaled;
}

void RZInputSnes::detectFourScoreDual() {
  // Four Score support disabled
}

// A Multitap was plugged in or pulled out while running.
void RZInputSnes::multitapChanged(uint8_t port) {
  const uint8_t tap = snes[port]->getMultitapPorts();
  (port == 0 ? snes_debug_tap0 : snes_debug_tap1) = tap;
  if (tap <= portSlotCapacity[port]) return;

  portSlotCapacity[port] = tap;
  setInputPortCount(min(uint8_t(portSlotCapacity[0] + portSlotCapacity[1]), uint8_t(MAX_USB_OUT)));
  // The places behind this port's first now belong to someone else.
  for (uint8_t slot = port == 0 ? 1 : portSlotCapacity[0] + 1; slot < MAX_USB_OUT; ++slot) {
    if (dtype[slot] == SNES_DEVICE_NONE) continue;
    resetClassicMouseMotion(slot);
    setDisconnected(slot);
  }
  // One that start-up should have found must not cause a restart.
  multitap_added = millis() - setup_done_ms >= MULTITAP_ADDED_AFTER_MS;
}

// USB offers the players there were at start-up. When a Multitap added later has
// a pad beyond them, the adapter restarts to offer more, as Auto does for a third.
void RZInputSnes::offerMultitapPlayers() {
  const uint8_t ports = inputPortCount();
  bool unheard = false;
  for (uint8_t i = max_devices; i < ports; ++i) unheard |= inputFrameConst(i).connected;
  if (!unheard || isMenuOpen || isQuickConfigOpen) return;

  const uint8_t connected = connectedInputFrameCount(ports);
  if (bootUsbSlotCountForModeAndInput(get_effective_output_mode(), deviceMode, ports, connected) <= max_devices) return;
  if (!auto_detect_preserve_known_runtime_mode_for_input_reboot() && is_auto_output_mode_selected()) return;
  multitap_added = false;
  preserveInputModeForPlayerCountReboot(deviceMode, ports, connected);
  reboot();
}

uint8_t RZInputSnes::getInternalMode() {
  switch (deviceMode) {
    #if defined(ENABLE_INPUT_NES)
      case RZORD_NES:
        return 1;
    #endif
    #if defined(ENABLE_INPUT_SNES)
      case RZORD_SNES:
        return 2;
    #endif
    #if defined(ENABLE_INPUT_VBOY)
      case RZORD_VBOY:
        return 3;
    #endif
    default:
      return 0;
  }
}

const char* RZInputSnes::getUsbId() {
  switch (getInternalMode()) {
    case 1:
      return "RZRNes";
    case 2:
      return "RZRSnes";
    case 3:
      return "RZRVB";
  }
  return "";
}

void RZInputSnes::configureBcdDeviceVersion() {
  //todo also use max_devices
  switch (getInternalMode()) {
    case 1:
      bcd_device_version.platform = BCD_PLAT_NES;
      bcd_device_version.platform_sub = 0;
      break;
    case 2:
      bcd_device_version.platform = BCD_PLAT_SNES;
      bcd_device_version.platform_sub = 0;
      break;
    case 3:
      bcd_device_version.platform = BCD_PLAT_VBOY;
      bcd_device_version.platform_sub = 0;
      break;
  }
}

const char* RZInputSnes::getDescription() {
  switch (getInternalMode()) {
    case 1:
      return "NES";
    case 2:
      return "SNES";
    case 3:
      return "VBOY";
  }
  return "NES/SNES/VB";
}

bool RZInputSnes::vausModeActive() {
  return getInternalMode() == 1 &&
         (menu_powerpad_mode == NES_DEVICE_VAUS_NES ||
          menu_powerpad_mode == NES_DEVICE_VAUS_FAMICOM);
}

bool RZInputSnes::vausFamicomMode() {
  return menu_powerpad_mode == NES_DEVICE_VAUS_FAMICOM;
}

void RZInputSnes::setupVausPort(uint8_t port) {
  if (port >= input_ports) {
    return;
  }
  const input_snes_config_t& c = input_snes_config[port];
  const bool famicom = vausFamicomMode();
  const uint8_t clock = famicom ? (port == 0 ? HDMI_1_04 : HDMI_2_04) : c.clk;
  const uint8_t fire = famicom ? c.dat0 : c.dat1;
  const uint8_t knob = famicom ? (port == 0 ? HDMI_1_07 : HDMI_2_07) : c.sel;

  // Release the previous NES/SNES selector and either Vaus clock before
  // assigning this variant. Unused Famicom data pins must never stay driven.
  pinMode(c.clk, INPUT);
  pinMode(c.dat0, INPUT);
  pinMode(c.dat1, INPUT);
  pinMode(c.sel, INPUT);
  releaseVausExclusivePins(port);
  pinMode(clock, OUTPUT);
  digitalWrite(clock, HIGH);
  pinMode(c.lat, OUTPUT);
  digitalWrite(c.lat, LOW);
  // NESdev's Expansion port reference places the inversion after these raw
  // controller lines. Keep Vaus fire/data pins as inputs; fire remains
  // active-low on this adapter.
  pinMode(fire, INPUT_PULLUP);
  pinMode(knob, INPUT_PULLUP);
  vaus[port].reset();
}

void RZInputSnes::releaseVausExclusivePins(uint8_t port) {
  if (port >= input_ports) {
    return;
  }
  // Famicom Vaus uses HDMI 4 as Clock 2 and HDMI 7 as D1-2. Neither belongs
  // to normal NES polling, so explicitly release them before SnesLib returns.
  pinMode(port == 0 ? HDMI_1_04 : HDMI_2_04, INPUT);
  pinMode(port == 0 ? HDMI_1_07 : HDMI_2_07, INPUT);
}

void RZInputSnes::setup() {
  const uint8_t internalMode = getInternalMode();
  const bool singlePort = usesSinglePhysicalPort();
  releaseInputPortObjects(snes);
  releaseFamicomKeyboardPorts();
  releaseHyperShotPorts();

  // NES, SNES, and Virtual Boy are all shift-register inputs. Keep the normal
  // read cadence fast; SNES RumbleTech temporarily moves to the slower safe
  // cadence only while a motor command is active.
  pollInterval = (internalMode == 1) ? NES_IDLE_POLL_INTERVAL_US : SNES_IDLE_POLL_INTERVAL_US;
  empty_port_behaviour = EMPTY_PORT_USE_INTERVAL;
  polling_empty_interval_ms = SNES_EMPTY_PORT_SCAN_INTERVAL_MS;

  setInputPortCount(input_ports);
  for (uint8_t& places : portSlotCapacity) places = 1;
  multitap_added = false;

  for (uint8_t i = 0; i < MAX_USB_OUT; ++i) {
    if (singlePort && (i >= input_ports || !physical_port_enabled(i))) continue;
    controller_state_t& frame = inputFrame(i);
    dtype[i] = SNES_DEVICE_NONE;
    disconnect_confirm_frames[i] = 0;
    clearTypeCandidate(i);
    glitch_frames[i] = 0;
    slotLastSeenMs[i] = 0;
    stable_digital[i] = 0;
    slot_physical_port[i] = 0xFF;
    pending_non_dpad_press[i] = 0;
    pending_non_dpad_press_frames[i] = 0;
    digital_filter_initialized[i] = false;
    setInputFrameConnected(frame, false);
    clearInputFrameTypeName(frame);
  }

  if (!singlePort && vausModeActive()) {
    // Vaus reuses NES electrical pins differently from SnesLib. Do not create
    // SnesPort objects: it would drive the knob input and perform unsupported
    // accessory probing. There is exactly one Vaus controller per port.
    for (uint8_t port = 0; port < input_ports; ++port) {
      setupVausPort(port);
    }
    setInputPortCount(input_ports);
    configured_nes_device_mode = sanitizeNesDeviceMode(menu_powerpad_mode);
    return;
  }

  if (!singlePort) {
    for (uint8_t port = 0; port < input_ports; ++port) {
      releaseVausExclusivePins(port);
    }
  }

  if (!singlePort && famicomKeyboardModeActive()) {
    for (uint8_t port = 0; port < input_ports; ++port) {
      setupFamicomKeyboardPort(port);
    }
    configured_nes_device_mode = NES_DEVICE_FAMICOM_KEYBOARD;
    return;
  }

  if (!singlePort && hyperShotModeActive()) {
    setupHyperShotPorts();
    configured_nes_device_mode = NES_DEVICE_HYPER_SHOT;
    return;
  }

  for (uint8_t i = 0; i < input_ports; ++i) {
    if (!physical_port_enabled(i)) continue;
    input_snes_config_t c = input_snes_config[i];
    // Keep dat1 available in SNES mode so multitap detection/polling still works.
    // Rumble transmission is gated off when multitap is actually active.
    snes[i] = new SnesPort(c.clk, c.lat, c.dat0,
                          singlePort ? 255 : c.dat1, singlePort ? 255 : c.sel);
    snes[i]->begin();
    snes_mouse[i].reset(true, true);
    snes_mouse_active[i] = false;
    last_rumble_data[i] = 0;
    rumble_detect_confidence[i] = 0;
    safe_poll_until_ms[i] = (internalMode == 2) ? millis() + SNES_SAFE_POLL_HOLD_MS : 0;
    nes_fast_validate_count[i] = 0;
    if (i < MAX_USB_OUT) {
      controller_state_t& frame = inputFrame(i);
      frame.HAS_BTN_SELECT = 1;
      frame.HAS_BTN_START = 1;
    }
  }
  resetFamicomNetworkPorts();
  clearRumbleTechDetection();

  if (singlePort) {
    // A mixed child owns one ordinary pad, at its physical slot. Extra
    // controller and accessory probes belong to the full-family driver.
    fourScoreDetected = false;
    fourScorePortsSwapped = false;
    if (physical_port_enabled(0)) {
      snes_debug_fourscore0 = false;
      snes_debug_tap0 = 0;
      snes_debug_mtap_enabled0 = false;
    }
    if (physical_port_enabled(1)) {
      snes_debug_fourscore1 = false;
      snes_debug_tap1 = 0;
      snes_debug_mtap_enabled1 = false;
    }
    configured_nes_device_mode = NES_DEVICE_PAD;
    return;
  }

  bool found_mtap = false;
  bool found_fourscore = false;
  delay(100); // Allow multitap/fourscore to stabilize before detection

  // NES mode: detect Four Score adapter and handle Power Pad mode
  if (internalMode == 1) {
    // Check if Power Pad mode is enabled
    if (menu_powerpad_mode == NES_DEVICE_POWERPAD) {
      for (uint8_t i = 0; i < input_ports; ++i) {
        snes[i]->setPowerPadMode(true);
      }
    } else {
      // Detect Four Score (only when not in Power Pad mode)
      // Four Score detection needs both ports - reads D0 from each
      detectFourScoreDual();
      found_fourscore = fourScoreDetected;
      // Save Four Score debug info
      snes_debug_fourscore0 = fourScoreDetected;
      snes_debug_fourscore1 = fourScoreDetected;
    }
  }

  // SNES mode: detect multitap (skip if Four Score found in NES mode)
  if (!found_fourscore) {
    // Re-detect multitap after delay (initial detection in begin() may be too early)
    for (uint8_t i = 0; i < input_ports; ++i) {
      snes[i]->detectMultiTap();
    }
    // Save debug info
    if (input_ports > 0) {
      snes_debug_mtap_enabled0 = snes[0]->isMultitapEnabled();
      snes_debug_tap0 = snes[0]->getMultitapPorts();
    }
    if (input_ports > 1) {
      snes_debug_mtap_enabled1 = snes[1]->isMultitapEnabled();
      snes_debug_tap1 = snes[1]->getMultitapPorts();
    }
  }

  // Calculate total controller ports
  uint8_t total_controller_ports = 0;
  for (uint8_t i = 0; i < input_ports; ++i) {
    if (snes[i]->isFourScoreDetected()) {
      // Four Score provides 4 controllers on one port
      total_controller_ports += 4;
      found_mtap = true;  // Reuse flag for poll interval
    } else {
      uint8_t tap = snes[i]->getMultitapPorts();
      if (tap) {
        portSlotCapacity[i] = tap;
        total_controller_ports += tap;
        found_mtap = true;
      } else {
        total_controller_ports += 1;
      }
    }
    snes[i]->watchForMultitap(internalMode == 2);
  }
  setup_done_ms = millis();
  setInputPortCount(min(total_controller_ports, MAX_USB_OUT));
  if (found_mtap || found_fourscore) {
    delay(50);
    pollInterval = (internalMode == 1) ? NES_IDLE_POLL_INTERVAL_US : SNES_IDLE_POLL_INTERVAL_US;
  }
  configured_nes_device_mode =
      internalMode == 1 ? sanitizeNesDeviceMode(menu_powerpad_mode) : NES_DEVICE_PAD;
}

void RZInputSnes::setup2() {
  for (uint8_t i = 0; i < input_ports; ++i) {
    if (physical_port_enabled(i)) setPortLed(i, HIGH);
  }

  if (!usesSinglePhysicalPort()) {
    output_apply_automatic_switch_profile_for_input_mode(deviceMode);
  }
}
