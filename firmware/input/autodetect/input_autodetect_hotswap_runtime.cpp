#include "../../product_config.h"
#include "../../firmware_platform_config.h"

#include <Arduino.h>
#include "hardware/watchdog.h"

#include "../../core/device_runtime_state.h"
#include "../../core/classic_mouse_source.h"
#include "../../core/controller_frame_state.h"
#include "../../core/firmware_support.h"
#include "../../core/runtime/runtime_debug_cdc_state.h"
#include "../../menu/menu_bridge.h"
#include "../../menu/menu_idle_runtime.h"
#include "../../platform/buzzer.h"
#include "../../output/output_capabilities.h"
#include "../../platform/display_runtime_state.h"
#include "../../output/output_runtime_state.h"
#include "../../output/runtime/output_boot_bridge.h"
#include "../../output/runtime/output_boot_runtime.h"
#include "../../output/runtime/input_runtime_output_bridge.h"
#include "../../output/runtime/input_usb_identity_runtime.h"
#include "input_autodetect_runtime_internal.h"
#include "input_autodetect_benchmark.h"
#include "input_autodetect_runtime_state.h"
#include "../../features/psx_capture/psx_capture.h"
#include "../../features/genesis_capture/genesis_capture.h"
#include "../mixed/input_mixed_runtime_state.h"
#include "../runtime/input_adapter_runtime.h"
#include "../runtime/input_boot_runtime.h"
#include "../runtime/input_frame_runtime.h"

#ifdef ENABLE_INPUT_AUTODETECT
namespace {

constexpr uint8_t kAutoInputResolveSourceLiveHotSwap = 4;
constexpr uint8_t kHotSwapTraceThrottleSlots = 64;
constexpr uint32_t kHotSwapBlockTraceIntervalMs = 250;

uint8_t disconnectedNoInputQuickMisses = 0;
uint32_t disconnectedNoInputQuickStartedMs = 0;
uint32_t lastHotSwapBlockTraceMs[kHotSwapTraceThrottleSlots] = {};
uint32_t hotSwapTimingBaseMs = 0;
uint32_t hotSwapScanStartMs = 0;
uint32_t hotSwapDetectEndMs = 0;
const char* hotSwapTimingSource = "idle";

void resetDisconnectedNoInputQuickMisses() {
  disconnectedNoInputQuickMisses = 0;
  disconnectedNoInputQuickStartedMs = 0;
}

void markHotSwapTimingBase(const char* source) {
  hotSwapTimingBaseMs = millis();
  hotSwapTimingSource = source;
  hotSwapScanStartMs = 0;
  hotSwapDetectEndMs = 0;
}

void markHotSwapScanStart(const char* source) {
  hotSwapScanStartMs = millis();
  if (hotSwapTimingBaseMs == 0) {
    hotSwapTimingBaseMs = hotSwapScanStartMs;
    hotSwapTimingSource = source;
  }
}

void markHotSwapDetectEnd() {
  hotSwapDetectEndMs = millis();
}

void resetHotSwapTiming() {
  hotSwapTimingBaseMs = 0;
  hotSwapScanStartMs = 0;
  hotSwapDetectEndMs = 0;
  hotSwapTimingSource = "idle";
}

void printHotSwapTimingLine(DeviceEnum newMode, bool assistedMode) {
  #if defined(ENABLE_RUNTIME_SERIAL_DEBUG_CDC) && defined(ENABLE_INPUT_AUTODETECT_HOTSWAP_CDC_TRACE)
  if (!runtimeDebugCdcEnabled) {
    resetHotSwapTiming();
    return;
  }
  const uint32_t now = millis();
  const uint32_t scanStartMs = hotSwapScanStartMs != 0 ? hotSwapScanStartMs : now;
  const uint32_t baseMs = hotSwapTimingBaseMs != 0 ? hotSwapTimingBaseMs : scanStartMs;
  const uint32_t detectEndMs = hotSwapDetectEndMs != 0 ? hotSwapDetectEndMs : now;
  runtimeDebugCdc.print(F("ADHOTPLUG MODE="));
  runtimeDebugCdc.print((int)newMode);
  runtimeDebugCdc.print(F(" RESULT="));
  runtimeDebugCdc.print(autoDetectResultName(autoDetectResult));
  runtimeDebugCdc.print(F(" SOURCE="));
  runtimeDebugCdc.print(hotSwapTimingSource);
  runtimeDebugCdc.print(F(" PORT="));
  runtimeDebugCdc.print((int)input_autodetect_last_port);
  runtimeDebugCdc.print(F(" ASSIST="));
  runtimeDebugCdc.print(assistedMode ? 1 : 0);
  runtimeDebugCdc.print(F(" TOTAL_MS="));
  runtimeDebugCdc.print((uint32_t)(now - scanStartMs));
  runtimeDebugCdc.print(F(" EDGE_TO_SCAN_MS="));
  runtimeDebugCdc.print((uint32_t)(scanStartMs - baseMs));
  runtimeDebugCdc.print(F(" SCAN_MS="));
  runtimeDebugCdc.print((uint32_t)(detectEndMs - scanStartMs));
  runtimeDebugCdc.print(F(" INIT_MS="));
  runtimeDebugCdc.print((uint32_t)(now - detectEndMs));
  runtimeDebugCdc.println();
  resetHotSwapTiming();
  #else
  (void)newMode;
  (void)assistedMode;
  #endif
}

void printHotSwapDisconnectLine(DeviceEnum disconnectedMode, bool restoredToAuto) {
  #if defined(ENABLE_RUNTIME_SERIAL_DEBUG_CDC) && defined(ENABLE_INPUT_AUTODETECT_HOTSWAP_CDC_TRACE)
  if (!runtimeDebugCdcEnabled) {
    return;
  }
  runtimeDebugCdc.print(F("ADHOTUNPLUG MODE="));
  runtimeDebugCdc.print((int)disconnectedMode);
  runtimeDebugCdc.print(F(" AUTO_HOME="));
  runtimeDebugCdc.print(restoredToAuto ? 1 : 0);
  runtimeDebugCdc.println();
  #else
  (void)disconnectedMode;
  (void)restoredToAuto;
  #endif
}

void markHotSwapBlockTrace(AutoDetectBenchmarkEvent event,
                           uint8_t aux = 0,
                           uint16_t value = 0) {
  const uint8_t slot = (uint8_t)event;
  if (slot >= kHotSwapTraceThrottleSlots) {
    autoDetectBenchmarkMark(event, aux, value);
    return;
  }

  const uint32_t now = millis();
  if (lastHotSwapBlockTraceMs[slot] != 0 &&
      (uint32_t)(now - lastHotSwapBlockTraceMs[slot]) < kHotSwapBlockTraceIntervalMs) {
    return;
  }
  lastHotSwapBlockTraceMs[slot] = now;
  autoDetectBenchmarkMark(event, aux, value);
}

void showHotSwapTransitionMessage(const char* modeName) {
  #ifdef USE_I2C_DISPLAY
  Wire.setSDA(OLED_I2C_SDA);
  Wire.setSCL(OLED_I2C_SCL);
  Wire.begin();
  display.clear();
  display.set2X();
  display.println(F("Detected:"));
  display.println(modeName);
  display.set1X();
  display.println();
  display.println(F("Switching..."));
  Wire.end();
  #else
  (void)modeName;
  #endif
}

void clearAutoDetectDisconnectedFrames() {
  resetClassicMouseInputs();
  for (uint8_t i = 0; i < MAX_USB_OUT; ++i) {
    inputFrame(i) = controller_state_t{};
    clearInputFrameTypeName(i);
    setInputFrameConnected(i, false);
  }
  markInputPollUpdated();
}

bool inputHotSwapNeedsUsbDescriptorReenumeration() {
#if defined(ADAPT_BRIDGE_CLASSIC_TO_USB)
  if (output_mouse_player_count_changed()) return true;
#endif
  const uint8_t connectedPlayers = connectedInputFrameCount(inputPortCount());
  const uint8_t expectedUsbSlots = bootUsbSlotCountForModeAndInput(
      get_effective_output_mode(), deviceMode, inputPortCount(), connectedPlayers);
  const bool automaticN64NsoProfileChanged =
      canonicalizeOutputMode(get_effective_output_mode()) == OUTPUT_SWITCHPRO &&
      input_mode_has_automatic_nso_profile(deviceMode) && nso_special &&
      expectedUsbSlots != max_devices;
  if (automaticN64NsoProfileChanged) return true;

  if (connectedPlayers <= max_devices &&
      activeInputAdapterHasPhysicalConnectionForHotSwap()) {
    return false;
  }
  return expectedUsbSlots > max_devices;
}

bool psxPeripheralHotSwapChangedUsbDescriptor(outputMode_t previousMode) {
  return output_is_specialized_mister_psx_mode(outputMode) &&
         canonicalizeOutputMode(previousMode) != canonicalizeOutputMode(outputMode);
}

bool switchProfileHotSwapChangedUsbDescriptor(switchpro_mode_enum previousProfile) {
  return output_runtime_is_switchpro_mode() &&
         previousProfile != SwitchCommon::switchpro_mode;
}

bool restoreGenericMisterOutputAfterPsxPeripheralDisconnect(DeviceEnum disconnectedMode) {
  if (disconnectedMode != RZORD_PSX ||
      !is_auto_output_mode_selected() ||
      !output_is_specialized_mister_psx_mode(outputMode)) {
    return false;
  }
  outputMode = OUTPUT_MISTER;
  return true;
}

bool autoHomeNeedsUsbDescriptorReenumeration() {
#if defined(ADAPT_FEATURE_PSX_IDENTIFICATION_CAPTURE) || defined(ADAPT_FEATURE_GENESIS_IDENTIFICATION_CAPTURE)
  return false;
#endif
  const uint8_t expectedUsbSlots = bootUsbSlotCountForModeAndInput(
      get_effective_output_mode(), RZORD_AUTODETECT, inputPortCount(),
      connectedInputFrameCount(inputPortCount()));
  return expectedUsbSlots != max_devices;
}

void reenumerateUsbForHotSwapPlayerCountChange(bool assistedMode) {
#if defined(ADAPT_FEATURE_PSX_IDENTIFICATION_CAPTURE) || defined(ADAPT_FEATURE_GENESIS_IDENTIFICATION_CAPTURE)
  (void)assistedMode;
  psxCaptureReenum(1);
  genesisCaptureEvent(genesis_capture::Kind::Reenum, 0, uint8_t(deviceMode), 1);
  return; // Keep the RAM trace; diagnostic USB remains the generic 2P identity.
#endif
  const bool outputPreserved = auto_detect_preserve_known_runtime_mode_for_input_reboot();
  if (is_auto_output_mode_selected() && !outputPreserved) {
    return;
  }

  autoDetectBenchmarkMark(ADBENCH_DESCRIPTOR_REENUM_REQUEST, assistedMode ? 1 : 0, deviceMode);
  (void)assistedMode;
  preserveInputModeForPlayerCountReboot(
      deviceMode, inputPortCount(), connectedInputFrameCount(inputPortCount()));
  reboot();
}

void reenumerateUsbForAutoHomePlayerCountChange() {
#if defined(ADAPT_FEATURE_PSX_IDENTIFICATION_CAPTURE) || defined(ADAPT_FEATURE_GENESIS_IDENTIFICATION_CAPTURE)
  psxCaptureReenum(2);
  genesisCaptureEvent(genesis_capture::Kind::Reenum, 0, uint8_t(deviceMode), 2);
  return;
#endif
  const bool outputPreserved = auto_detect_preserve_known_runtime_mode_for_input_reboot();
  if (is_auto_output_mode_selected() && !outputPreserved) {
    return;
  }

  autoDetectBenchmarkMark(ADBENCH_DESCRIPTOR_REENUM_REQUEST, 2, RZORD_AUTODETECT);
  preserveAutoDetectHomeForReboot();
  reboot();
}

bool autoInputNeedsUsbIdentityReenumeration(DeviceEnum newMode) {
#if defined(ADAPT_FEATURE_PSX_IDENTIFICATION_CAPTURE) || defined(ADAPT_FEATURE_GENESIS_IDENTIFICATION_CAPTURE)
  (void)newMode;
  return false;
#endif
#if !ADAPT_POLICY_DYNAMIC_MISTER_INPUT_IDENTITY
  (void)newMode;
  return false;
#else
  if (savedDeviceMode != RZORD_AUTODETECT ||
      !output_is_generic_mister_hid_mode(get_effective_output_mode())) {
    return false;
  }
  return inputModeNeedsBcdDeviceReenumeration(newMode);
#endif
}

bool disconnectUsbForAutoInputIdentityChange(DeviceEnum newMode) {
#ifdef ADAPT_OUTPUT_USB_DEVICE
  autoDetectBenchmarkMark(ADBENCH_DESCRIPTOR_REENUM_REQUEST, 3, newMode);
  if (!applyInputModeBcdDeviceVersion(newMode)) {
    return false;
  }
  TinyUSBDevice.setDeviceVersion(current_bcd_device_version());
  TinyUSBDevice.setSerialDescriptor(get_reflex_input_usb_serial_descriptor());
  if (!tud_connected()) {
    return false;
  }
  tud_disconnect();
  return true;
#else
  (void)newMode;
  return false;
#endif
}

void reconnectUsbAfterAutoInputIdentityChange(bool disconnectedForIdentityChange) {
#ifdef ADAPT_OUTPUT_USB_DEVICE
  if (!disconnectedForIdentityChange) {
    return;
  }
  delay(20);
  tud_connect();
#else
  (void)disconnectedForIdentityChange;
#endif
}

bool detectedSaturnFamilyModeRequiresRuntimeConfirmation(DeviceEnum mode) {
  return mode == RZORD_SATURN || mode == RZORD_MEGADRIVE;
}

bool detectedModeStillPresentAfterRuntimeSetup(DeviceEnum mode) {
  if (!detectedSaturnFamilyModeRequiresRuntimeConfirmation(mode)) {
    return true;
  }
  return anyInputFrameConnected(inputPortCount()) ||
         activeInputAdapterHasPhysicalConnectionForHotSwap();
}

void restoreAutoDetectHomeAfterDisconnect(DeviceEnum disconnectedMode) {
  autoDetectBenchmarkMark(ADBENCH_AUTO_HOME_RESTORE);
#if ADAPT_POLICY_MIXED_RETRO_INPUT
  const bool mixedDescriptor = bcd_device_version.platform == BCD_PLAT_NES &&
      bcd_device_version.platform_sub == BCD_MIXED_NES_DREAMCAST_PLATFORM_SUB;
#endif
  const bool psxOutputDescriptorReset =
      restoreGenericMisterOutputAfterPsxPeripheralDisconnect(disconnectedMode);
  const switchpro_mode_enum switchProfileBeforeInputSetup = SwitchCommon::switchpro_mode;
  resetDisconnectedNoInputQuickMisses();
  clearAutoDetectDisconnectedFrames();
  initializeInputModuleForRuntimeModeChange();
  output_reset_switch_profile_to_default();
  const bool switchProfileDescriptorReset =
      switchProfileHotSwapChangedUsbDescriptor(switchProfileBeforeInputSetup);
  clearAutoDetectDisconnectedFrames();
  resetIdleTimer(IdleWakeSource::AutoDetect);
  forceMainDisplayRefresh();
  autoDetectBenchmarkMark(ADBENCH_MAIN_REFRESH);
  if (psxOutputDescriptorReset ||
#if ADAPT_POLICY_MIXED_RETRO_INPUT
      mixedDescriptor ||
#endif
      switchProfileDescriptorReset ||
      autoHomeNeedsUsbDescriptorReenumeration()) {
    reenumerateUsbForAutoHomePlayerCountChange();
  }
}

void rejectUnconfirmedDetectedInputMode(DeviceEnum rejectedMode) {
  autoDetectBenchmarkMark(ADBENCH_MODE_REJECT, (uint8_t)rejectedMode, inputPortCount());
  deviceMode = RZORD_AUTODETECT;
  savedDeviceMode = RZORD_AUTODETECT;
  setInputAutoDetectModeActive(true);
  clearAutoDetectResult();
  clearAutoInputResolvedGrace();
  clearAutoDetectDisconnectedFrames();
  markInputHotSwapDisconnected(millis());
  // Setup already started the rejected driver and loaded its settings.
  restoreAutoDetectHomeAfterDisconnect(rejectedMode);
  scheduleInputHotSwapDetectAfter(millis(), inputAutoDetectNoInputRetryIntervalMs());
}

void applyDetectedInputModeLive(DeviceEnum newMode, bool assistedMode) {
  autoDetectBenchmarkMark(ADBENCH_MODE_APPLY_START, assistedMode ? 1 : 0, newMode);
  const bool needsIdentityReenumeration =
      autoInputNeedsUsbIdentityReenumeration(newMode);
#if ADAPT_POLICY_MIXED_RETRO_INPUT
  finishMixedBootDiscovery();
#endif
  deviceMode = newMode;
  // A controller found by a held button stays until a restart, because its
  // removal cannot be seen. Auto is still the choice a save stores.
  savedDeviceMode = RZORD_AUTODETECT;
  setInputAutoDetectModeActive(!assistedMode);
  recordInputAutoResolve(
      (uint8_t)newMode,
      assistedMode ? kAutoInputResolveSourceAssistedHotSwap
                   : kAutoInputResolveSourceLiveHotSwap,
      input_autodetect_last_port);
  resetDisconnectedNoInputQuickMisses();
  setAutoInputResolvedGraceUntil(millis() + autoInputResolvedGraceMs(newMode));
  clearInputHotSwapNextDetectAllowedAt();
  clearAutoDetectDisconnectedFrames();
  const outputMode_t outputModeBeforeInputSetup = get_effective_output_mode();
  const switchpro_mode_enum switchProfileBeforeInputSetup = SwitchCommon::switchpro_mode;
  const bool nsoLatchBeforeInputSetup = nso_special_connected_player_latch();
  initializeInputModuleForRuntimeModeChange();
  latch_nso_special_connected_players(
      deviceMode, connectedInputFrameCount(inputPortCount()));
  // Keep profile selection in the transition owner as well as the individual
  // input modules. A newly resolved N64 input changes the USB VID/PID and must
  // take the descriptor-reenumeration path below.
  output_apply_automatic_switch_profile_for_input_mode(deviceMode);
  autoDetectBenchmarkMark(ADBENCH_MODE_INIT_DONE, assistedMode ? 1 : 0, newMode);
  if (!detectedModeStillPresentAfterRuntimeSetup(newMode)) {
    // The profile and latch were applied for a mode that did not survive
    // confirmation. Put both back so the discarded mode cannot leave the
    // wrong NSO identity on a descriptor nothing will re-enumerate.
    restore_nso_special_connected_player_latch(nsoLatchBeforeInputSetup);
    output_set_switch_profile(switchProfileBeforeInputSetup);
    rejectUnconfirmedDetectedInputMode(newMode);
    return;
  }
  psxCaptureSelection(input_autodetect_last_port, uint8_t(newMode), assistedMode);
#if defined(ADAPT_FEATURE_GENESIS_IDENTIFICATION_CAPTURE)
  genesisCaptureEvent(genesis_capture::Kind::Selection, input_autodetect_last_port, uint8_t(newMode), assistedMode ? 1 : 0);
#endif
  buzzer.playModeChange();
  autoDetectBenchmarkMark(ADBENCH_MODE_BEEP_QUEUED, assistedMode ? 1 : 0, newMode);
  printHotSwapTimingLine(newMode, assistedMode);
  if (psxPeripheralHotSwapChangedUsbDescriptor(outputModeBeforeInputSetup) ||
      switchProfileHotSwapChangedUsbDescriptor(switchProfileBeforeInputSetup) ||
      inputHotSwapNeedsUsbDescriptorReenumeration()) {
    reenumerateUsbForHotSwapPlayerCountChange(assistedMode);
    return;
  }
  const bool disconnectedForIdentityChange =
      needsIdentityReenumeration &&
      disconnectUsbForAutoInputIdentityChange(newMode);
  webhid_update_device_mode(deviceMode);
  reconnectUsbAfterAutoInputIdentityChange(disconnectedForIdentityChange);
  resetIdleTimer(IdleWakeSource::AutoDetect);
  forceMainDisplayRefresh();
  autoDetectBenchmarkMark(ADBENCH_MODE_APPLY_END, assistedMode ? 1 : 0, newMode);
}

void hotSwapToPassiveMode(DeviceEnum newMode, const char* modeName) {
  showHotSwapTransitionMessage(modeName);
  applyDetectedInputModeLive(newMode, true);
}

void hotSwapToMode(DeviceEnum newMode, const char* modeName) {
  (void)modeName;
  applyDetectedInputModeLive(newMode, false);
}

bool shouldHotSwapToDetectedMode(DeviceEnum newMode) {
  return newMode != RZORD_NONE && (newMode != deviceMode || inputMixedModeActive());
}

void hotSwapToDetectedMode(DeviceEnum newMode, const char* modeName) {
  #ifdef ENABLE_INPUT_NEOGEO
  if (newMode == RZORD_NEOGEO && !inputMixedModeActive()) {
    hotSwapToPassiveMode(newMode, modeName);
    return;
  }
  #endif
  hotSwapToMode(newMode, modeName);
}

bool tryHotSwapToDetectedMode(DeviceEnum newMode) {
  if (!shouldHotSwapToDetectedMode(newMode)) {
    return false;
  }
  hotSwapToDetectedMode(newMode, inputMixedModeActive() ? "Mixed" : autoDetectResultName(autoDetectResult));
  return true;
}

#if ADAPT_POLICY_MIXED_RETRO_INPUT
bool deferMixedBootDreamcastRetry(DeviceEnum newMode) {
  static bool deferred = false;
  if (deferred || !mixedBootDiscoveryAllowed() ||
      millis() >= kMixedBootDreamcastRetryAtMs || inputMixedModeActive() ||
      (inputMixedPortMode(0) != RZORD_NONE && inputMixedPortMode(1) != RZORD_NONE) ||
      !inputMixedModesNeedSupervisor(newMode, RZORD_DREAMCAST) ||
      !output_supports_mixed_retro_input(get_effective_output_mode())) {
    return false;
  }

  // A VMU can keep the Dreamcast from answering the first cold probe.
  deferred = true;
  initializeInputModuleForRuntimeModeChange();
  scheduleInputHotSwapDetectAt(kMixedBootDreamcastRetryAtMs);
  return true;
}
#endif

bool tryFastDisconnectedNoInputCommonHotSwap() {
  if (disconnectedNoInputQuickMisses == 0) {
    disconnectedNoInputQuickStartedMs = millis();
  }
  autoDetectBenchmarkMark(
      ADBENCH_HOTSWAP_QUICK_SCAN_START,
      disconnectedNoInputQuickMisses,
      inputAutoDetectNoInputFullScanEveryQuickMisses());
  markHotSwapScanStart("quick");
  DeviceEnum newMode = runAutoDetectionFastCommonOnly(true);
  markHotSwapDetectEnd();
#if ADAPT_POLICY_MIXED_RETRO_INPUT
  if (newMode == RZORD_NONE && mixedBootDiscoveryAllowed() &&
      output_supports_mixed_retro_input(get_effective_output_mode())) {
    // Joybus and the less common GPIO protocols are outside the quick pass.
    // Give them one full scan while the cold-start gate is still open.
    newMode = runAutoDetection(true);
  }
  if (newMode == RZORD_NONE) finishMixedBootDiscovery();
  if (deferMixedBootDreamcastRetry(newMode)) return true;
#endif
  autoDetectBenchmarkMark(
      ADBENCH_HOTSWAP_QUICK_SCAN_END,
      (uint8_t)newMode,
      (uint16_t)autoDetectResult);
  if (tryHotSwapToDetectedMode(newMode)) {
    resetDisconnectedNoInputQuickMisses();
    return true;
  }
  if (disconnectedNoInputQuickMisses < 0xFF) {
    ++disconnectedNoInputQuickMisses;
  }
  return false;
}

bool disconnectedNoInputFullScanDue() {
  return inputAutoDetectNoInputFullScanDue(
      disconnectedNoInputQuickMisses,
      (uint32_t)(millis() - disconnectedNoInputQuickStartedMs));
}

  #if AUTODETECT_ENABLE_PASSIVE_ASSIST
bool tryPassiveHotSwapToDetectedMode(DeviceEnum newMode) {
  if (!shouldHotSwapToDetectedMode(newMode)) {
    return false;
  }
  const char* modeName = autoDetectResultName(autoDetectResult);
  hotSwapToPassiveMode(newMode, modeName);
  return true;
}

bool tryPassiveHotSwapToCandidate(
    const PassiveAssistScanResult& candidate, uint32_t elapsedMs) {
  const DeviceEnum mode = applyPassiveAutoDetectResult(
      candidate.result, elapsedMs, candidate.port, INPUT_AUTODETECT_TIMING_HOTSWAP);
  resetIdleTimer(IdleWakeSource::AutoDetect);
  return tryPassiveHotSwapToDetectedMode(mode);
}

bool handlePassiveAssistedHotSwapQuick() {
  PassiveAssistScanResult passiveQuick = runPassiveAssistedAutoDetectScan();
  if (passiveQuick.result != AUTODETECT_NONE) {
    return tryPassiveHotSwapToCandidate(passiveQuick, 0);
  }
  if (inputAutoDetectAssistCandidatePending(passiveQuick, true)) {
    return false;
  }

  return false;
}

bool handlePassiveAssistedHotSwapFallback() {
  resetAutoDetectPins();
  delayWithButtonPolling(8);

  uint32_t passive_started = millis();
  PassiveAssistScanResult passiveResult = runPassiveOnlyAutoDetectScan();
  if (passiveResult.result != AUTODETECT_NONE) {
    return tryPassiveHotSwapToCandidate(passiveResult, millis() - passive_started);
  }

  return false;
}
  #else
bool handlePassiveAssistedHotSwapQuick() { return false; }
bool handlePassiveAssistedHotSwapFallback() { return false; }
  #endif

}  // namespace

bool handleConnectedAutoDetectHotSwap(bool waitingForInitialResolve) {
  bool justConnected = !inputHotSwapWasConnected();
  if (justConnected) {
    autoDetectBenchmarkMark(ADBENCH_HOTSWAP_CONNECTED_EDGE, waitingForInitialResolve ? 1 : 0);
    markHotSwapTimingBase("edge");
  }
  resetDisconnectedNoInputQuickMisses();
  markInputHotSwapConnected();
  clearAutoInputResolvedGrace();

  if (!waitingForInitialResolve) {
    if (inputHotSwapNeedsUsbDescriptorReenumeration()) {
      reenumerateUsbForHotSwapPlayerCountChange(false);
      return true;
    }
    clearInputHotSwapNextDetectAllowedAt();
    return false;
  }

  if (!waitingForInitialResolve && inputAutoDetectSuspendedForIdleUi()) {
    markHotSwapBlockTrace(ADBENCH_HOTSWAP_SKIP_IDLE_UI, 0, 0);
    return false;
  }

  if (justConnected || inputHotSwapDetectDue(millis())) {
    autoDetectBenchmarkMark(
        ADBENCH_HOTSWAP_CONNECTED_SCAN_START,
        justConnected ? 1 : 0,
        waitingForInitialResolve ? 1 : 0);
    markHotSwapScanStart(justConnected ? "edge" : "connected");
    DeviceEnum newMode = runAutoDetection(true);
    markHotSwapDetectEnd();
    autoDetectBenchmarkMark(
        ADBENCH_HOTSWAP_CONNECTED_SCAN_END,
        (uint8_t)newMode,
        (uint16_t)autoDetectResult);
#if ADAPT_POLICY_MIXED_RETRO_INPUT
    if (newMode == RZORD_NONE) finishMixedBootDiscovery();
    if (deferMixedBootDreamcastRetry(newMode)) return false;
#endif
    scheduleUnresolvedAutoDetectRetry(millis());
    return tryHotSwapToDetectedMode(newMode);
  }

  markHotSwapBlockTrace(
      ADBENCH_HOTSWAP_WAIT_DUE,
      waitingForInitialResolve ? 1 : 0,
      1);

  return false;
}

bool handleDisconnectedAutoDetectHotSwap(bool waitingForInitialResolve) {
  if (!inputHotSwapInitialized()) {
    initializeInputHotSwapDisconnected(millis());
  }

  if (inputHotSwapWasConnected()) {
    autoDetectBenchmarkMark(ADBENCH_HOTSWAP_DISCONNECTED_EDGE, waitingForInitialResolve ? 1 : 0);
    const DeviceEnum disconnectedMode = deviceMode;
    markInputHotSwapDisconnected(millis());
    clearAutoDetectResult();
    clearAutoInputResolvedGrace();
    if (savedDeviceMode == RZORD_AUTODETECT) {
      const bool restoredToAuto = restoreAutoDetectModeForDisconnect();
      printHotSwapDisconnectLine(disconnectedMode, restoredToAuto);
      resetHotSwapTiming();
      if (restoredToAuto) {
        restoreAutoDetectHomeAfterDisconnect(disconnectedMode);
        return true;
      }
    }
    return false;
  }

  // If the first disconnected edge was missed, return resolved AUTO sessions to
  // the idle AUTO home screen without a full probe. Active drivers own their
  // own presence debounce, so held button states cannot re-enter arbitration.
  const DeviceEnum disconnectedMode = deviceMode;
  bool skipDisconnectDelay = false;
  if (waitingForInitialResolve && inputHotSwapRevertedToAutoWhileDisconnected()) {
    const uint32_t now = millis();
    if (!inputHotSwapDetectDue(now)) {
      markHotSwapBlockTrace(ADBENCH_HOTSWAP_WAIT_AUTO_REVERTED, 1, 0);
      return false;
    }
    autoDetectBenchmarkMark(ADBENCH_HOTSWAP_CLEAR_AUTO_REVERTED, 1, 0);
    markInputHotSwapRevertedToAutoWhileDisconnected(false);
    skipDisconnectDelay = true;
  }

  const uint32_t disconnectDelayMs = inputAutoDetectDisconnectDelayMs();
  if (!skipDisconnectDelay &&
      shouldDeferAutoDetectHotSwap(millis(), waitingForInitialResolve,
                                   disconnectDelayMs)) {
    markHotSwapBlockTrace(
        ADBENCH_HOTSWAP_WAIT_DISCONNECT_DELAY,
        waitingForInitialResolve ? 1 : 0,
        disconnectDelayMs > 65535u ? 65535u : (uint16_t)disconnectDelayMs);
    return false;
  }

  const bool restoredToAuto = restoreAutoDetectModeForDisconnect();
  printHotSwapDisconnectLine(disconnectedMode, restoredToAuto);
  resetHotSwapTiming();
  if (restoredToAuto && savedDeviceMode == RZORD_AUTODETECT) {
    restoreAutoDetectHomeAfterDisconnect(disconnectedMode);
    return true;
  }

  if (handlePassiveAssistedHotSwapQuick()) {
    return true;
  }

  if (!waitingForInitialResolve && inputAutoDetectSuspendedForIdleUi()) {
    markHotSwapBlockTrace(ADBENCH_HOTSWAP_SKIP_IDLE_UI, 1, 0);
    return false;
  }

  if (!inputHotSwapDetectDue(millis())) {
    markHotSwapBlockTrace(
        ADBENCH_HOTSWAP_WAIT_DUE,
        waitingForInitialResolve ? 1 : 0,
        2);
    return false;
  }

  if (waitingForInitialResolve) {
    if (tryFastDisconnectedNoInputCommonHotSwap()) {
      return true;
    }

    if (!disconnectedNoInputFullScanDue()) {
      scheduleInputHotSwapDetectAfter(
          millis(), inputAutoDetectFastNoInputRetryIntervalMs());
      restoreAutoDetectSharedInputLines(disconnectedMode);
      return false;
    }

    resetDisconnectedNoInputQuickMisses();
  }

  autoDetectBenchmarkMark(
      ADBENCH_HOTSWAP_FULL_SCAN_START,
      waitingForInitialResolve ? 1 : 0,
      disconnectedNoInputQuickMisses);
  markHotSwapScanStart("full");
  DeviceEnum newMode = runAutoDetection(true);
  markHotSwapDetectEnd();
  autoDetectBenchmarkMark(
      ADBENCH_HOTSWAP_FULL_SCAN_END,
      (uint8_t)newMode,
      (uint16_t)autoDetectResult);

  if (tryHotSwapToDetectedMode(newMode)) {
    resetDisconnectedNoInputQuickMisses();
    return true;
  }

  if (handlePassiveAssistedHotSwapFallback()) {
    return true;
  }

  scheduleInputHotSwapDetectAfter(
      millis(),
      waitingForInitialResolve ? inputAutoDetectFastNoInputRetryIntervalMs()
                               : inputAutoDetectNoInputRetryIntervalMs());
  restoreAutoDetectSharedInputLines(disconnectedMode);

  return false;
}
#endif
