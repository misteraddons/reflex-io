#include "../../product_config.h"

#include "input_boot_runtime.h"

#include <Arduino.h>

#if defined(ARDUINO_ARCH_RP2040) && !defined(ARDUINO_ARCH_MBED)
  #include "hardware/watchdog.h"
#endif

#include "../../core/device_runtime_state.h"
#include "../../core/firmware_support.h"
#include "../../core/settings_store.h"
#include "../../firmware_platform_config.h"
#include "../../platform/display_runtime_state.h"
#include "../../platform/boot/boot_ui_runtime.h"
#include "../autodetect/input_autodetect_benchmark.h"
#include "../../output/auth/auth_status.h"
#include "../../output/output_capabilities.h"
#include "../../output/output_runtime_state.h"
#include "../../platform/runtime/platform_input_boot_runtime.h"
#include "../factory/input_adapter_factory.h"
#include "input_adapter_runtime.h"
#include "input_frame_runtime.h"
#include "input_runtime_bridge.h"
#include "../autodetect/input_autodetect_runtime.h"
#include "../autodetect/input_autodetect_support.h"
#if ADAPT_POLICY_MIXED_RETRO_INPUT
#include "../../core/firmware_build_stamp.h"
#include "../../core/mixed_port_settings.h"
#include "../mixed/input_mixed_runtime_state.h"
#endif

namespace {

constexpr uint8_t kAutoInputResolveSourcePreUsbNso = 7;

bool isFastSetupInputMode() {
  #if defined(ENABLE_INPUT_PSX)
  if (deviceMode == RZORD_PSX) {
    return true;
  }
  if (deviceMode == RZORD_PSX_JOG ||
      deviceMode == RZORD_PSX_DANCE) {
    return true;
  }
  #endif
  return false;
}

uint32_t getPostSetupInputSettleMs() {
  if (isFastSetupInputMode()) {
    return 5;
  }
  return 50;
}

void updateBootModuleDescriptionDisplay() {
  #ifdef USE_I2C_DISPLAY
    if (!hasActiveInputAdapter()) {
      ADAPT_DISPLAY_WIRE.setSDA(OLED_I2C_SDA);
      ADAPT_DISPLAY_WIRE.setSCL(OLED_I2C_SCL);
      ADAPT_DISPLAY_WIRE.begin();
      display.clear();
      display.print(F("Input module is null"));
      panic("current input module is null");
    }
    if (isBootSplashScreenVisible()) {
      return;
    }

    ADAPT_DISPLAY_WIRE.setSDA(OLED_I2C_SDA);
    ADAPT_DISPLAY_WIRE.setSCL(OLED_I2C_SCL);
    ADAPT_DISPLAY_WIRE.begin();

    const char* desc = activeInputAdapterDescriptionOr("ERROR");
    uint8_t str_pixel_count = strlen(desc) * 6;
    uint8_t margin = (str_pixel_count < 128) ? ((128 - str_pixel_count) / 2) : 0;
    bool keepBootStatusLine = false;
    #ifdef ENABLE_INPUT_AUTODETECT
    keepBootStatusLine = (deviceMode == RZORD_AUTODETECT);
    #endif
    bool descLooksInvalid = (strcmp(desc, "ERROR") == 0) || (strcmp(desc, "MODE ERROR") == 0);
    if (!keepBootStatusLine && !descLooksInvalid) {
      display.clear(0, 127, 2, 2);
      display.setCol(margin);
      display.setRow(2);
      display.println(desc);
    }
    ADAPT_DISPLAY_WIRE.end();
  #endif
}

uint32_t getInitialPollingDuration() {
  uint32_t initialPolling = 200;
  #if defined(ENABLE_INPUT_PSX)
  if (deviceMode == RZORD_PSX) {
    initialPolling = 25;
  } else if (deviceMode == RZORD_PSX_JOG ||
             deviceMode == RZORD_PSX_DANCE) {
    initialPolling = 25;
  }
  #endif
  #if defined(ENABLE_INPUT_USB)
  if (deviceMode == RZORD_USB) {
    initialPolling = 3000;
  }
  #endif
  #if defined(ENABLE_INPUT_GBA)
    if (deviceMode == RZORD_GBA)
      initialPolling = 3000;
  #endif
  return platformAdjustInitialInputPollingDuration(initialPolling);
}

void runInitialModulePolling() {
  resetInputPollSchedule();
  uint32_t pollingStartedAt = millis();
  uint32_t initialPolling = getInitialPollingDuration();
  while (millis() - pollingStartedAt < initialPolling) {
    pollInputModuleIfDue();
  }
}

void applyReservedInputPortCountForDescriptorReenum() {
  const uint8_t reservedPortCount = inputReenumReservedPortCount();
  if (reservedPortCount != 0 && reservedPortCount > inputPortCount()) {
    setInputPortCount(reservedPortCount);
  }
  clearInputReenumReservedPortCount();
}

void clearPassiveModeScratchRegisters() {
  watchdog_hw->scratch[PASSIVE_MODE_SCRATCH_MAGIC] = 0;
  watchdog_hw->scratch[PASSIVE_MODE_SCRATCH_MODE] = 0;
}

void restorePassiveInputModeFromScratchRegisters() {
  if (watchdog_hw->scratch[PASSIVE_MODE_SCRATCH_MAGIC] != PASSIVE_MODE_MAGIC) {
    return;
  }

  DeviceEnum passiveMode = (DeviceEnum)watchdog_hw->scratch[PASSIVE_MODE_SCRATCH_MODE];
  if (passiveMode > RZORD_NONE && passiveMode < RZORD_LAST) {
    deviceMode = passiveMode;
    savedDeviceMode = deviceMode;
  }

  clearPassiveModeScratchRegisters();
}

#ifdef ENABLE_INPUT_AUTODETECT
void clearAutoInputScratchRegisters() {
  // Leave the SDK's watchdog marker that shares scratch[4] alone.
  if (watchdog_hw->scratch[AUTO_INPUT_MODE_SCRATCH_MAGIC] == AUTO_INPUT_MODE_MAGIC) {
    watchdog_hw->scratch[AUTO_INPUT_MODE_SCRATCH_MAGIC] = 0;
  }
  watchdog_hw->scratch[AUTO_INPUT_MODE_SCRATCH_MODE] = 0;
}

void restoreChainedAutoInputModeFromScratchRegisters() {
  if (watchdog_hw->scratch[AUTO_INPUT_MODE_SCRATCH_MAGIC] != AUTO_INPUT_MODE_MAGIC) {
    return;
  }

  const uint32_t scratchValue = watchdog_hw->scratch[AUTO_INPUT_MODE_SCRATCH_MODE];
  DeviceEnum chainedMode = (DeviceEnum)(scratchValue & 0xFFu);
  const uint8_t scratchSource = (uint8_t)((scratchValue >> 8u) & 0xFFu);
  const uint8_t scratchPortCount = min(
      (uint8_t)((scratchValue >> 16u) & 0x0Fu),
      (uint8_t)MAX_USB_OUT);
  const uint8_t scratchConnectedCount = min(
      (uint8_t)((scratchValue >> 20u) & 0x0Fu),
      (uint8_t)MAX_USB_OUT);
  const uint8_t packedDetectedPort = (uint8_t)((scratchValue >> 24u) & 0xFFu);
  const uint8_t detectedPort =
      (packedDetectedPort >= 1u && packedDetectedPort <= 2u)
          ? (uint8_t)(packedDetectedPort - 1u)
          : 0xFF;
  setInputReenumReservedPortCount(scratchPortCount);
  setInputReenumReservedConnectedCount(scratchConnectedCount);
#if ADAPT_POLICY_MIXED_RETRO_INPUT
  if (chainedMode == RZORD_AUTODETECT &&
      scratchSource == kAutoInputResolveSourceMixedBootContinuation) {
    beginMixedBootDiscovery(true);
    clearAutoInputScratchRegisters();
    return;
  }
#endif
  if (chainedMode == RZORD_AUTODETECT &&
      scratchSource == kAutoInputResolveSourceAutoHomeReenum) {
    deviceMode = RZORD_AUTODETECT;
    savedDeviceMode = RZORD_AUTODETECT;
    setInputAutoDetectModeActive(true);
    clearInputAutoDetectBootPending();
    markInputHotSwapRevertedToAutoWhileDisconnected();
    recordInputAutoResolve((uint8_t)chainedMode, scratchSource, detectedPort);
    if (detectedPort != 0xFF) {
      input_autodetect_last_port = detectedPort;
    }
    autoDetectBenchmarkMark(ADBENCH_BOOT_AUTO_HOME_RESTORE, scratchSource);
    suppressBootAutoDetectSplashOnce();
    suppressBootUsbDebugInfoOnce();
  } else if (chainedMode > RZORD_NONE &&
      chainedMode < RZORD_LAST &&
      chainedMode != RZORD_AUTODETECT) {
    deviceMode = chainedMode;
    setInputAutoDetectModeActive(
        savedDeviceMode == RZORD_AUTODETECT &&
        scratchSource != kAutoInputResolveSourceAssistedHotSwap);
    recordInputAutoResolve((uint8_t)chainedMode, 3, detectedPort);
    if (detectedPort != 0xFF) {
      input_autodetect_last_port = detectedPort;
    }
    autoDetectBenchmarkMark(ADBENCH_BOOT_INPUT_RESTORE, scratchSource, chainedMode);
    setAutoInputResolvedGraceUntil(millis() + autoInputResolvedGraceMs(chainedMode));
    suppressBootUsbDebugInfoOnce();
  }

  clearAutoInputScratchRegisters();
}
#endif

}  // namespace

void restoreInputModeFromScratchRegisters() {
#if ADAPT_POLICY_MIXED_RETRO_INPUT
  // The bootloader can start a newly flashed image without a power-on reset.
  beginMixedBootDiscovery(firmwareBuildChangedThisBoot());
#endif
  restorePassiveInputModeFromScratchRegisters();
  #ifdef ENABLE_INPUT_AUTODETECT
  restoreChainedAutoInputModeFromScratchRegisters();
  #endif
}

#if ADAPT_POLICY_MIXED_RETRO_INPUT
bool resolveSavedMixedInputAtBoot(bool autoOutputResolvedBoot) {
  if (!mixedBootDiscoveryAllowed() || deviceMode != RZORD_AUTODETECT ||
      (is_auto_output_mode_selected() && !autoOutputResolvedBoot) ||
      !output_supports_mixed_retro_input(get_effective_output_mode())) {
    return false;
  }

  MixedPortSettings settings = readMixedPortSettings();
  auto& modes = settings.port;
  if (!inputMixedPortChoicesCompatible(modes[0], modes[1]) ||
      (modes[0] == RZORD_AUTODETECT && modes[1] == RZORD_AUTODETECT)) {
    return false;
  }

  const uint8_t fixedPort = modes[0] == RZORD_AUTODETECT ? 1 : 0;
  const uint8_t peerPort = 1 - fixedPort;
  if (modes[peerPort] == RZORD_AUTODETECT) {
    delayWithButtonPolling(inputAutoDetectBootSettleMs());
    auto detected = detectMixedBootPeer(peerPort, modes[fixedPort], true);
    const uint32_t now = millis();
    if (detected == AUTODETECT_NONE && now < kMixedBootDreamcastRetryAtMs &&
        inputMixedPortChoicesCompatible(modes[fixedPort], RZORD_DREAMCAST)) {
      // A VMU can keep the Dreamcast from answering the first request.
      delayWithButtonPolling(kMixedBootDreamcastRetryAtMs - now);
      resetAutoDetectPins();
      detected = detectAutoInputPortDreamcastOnly(peerPort, true);
      resetAutoDetectPins();
    }
    modes[peerPort] = autoDetectResultToDeviceMode(detected);
  }

  const bool sameProtocol = modes[0] == modes[1];
  if (sameProtocol) {
    // Same-protocol pads already share a native driver and its settings.
    finishMixedBootDiscovery();
  } else if (!configureSavedInputMixedModes(modes[0], modes[1])) {
    return false;
  }
  deviceMode = modes[fixedPort];
  setInputAutoDetectModeActive(!sameProtocol);
  constexpr uint8_t kAutoInputResolveSourceSavedMixedPorts = 9;
  recordInputAutoResolve((uint8_t)deviceMode, kAutoInputResolveSourceSavedMixedPorts, fixedPort);
  return true;
}
#endif

void resolveAutomaticSwitchProfileInputAtBoot(bool autoOutputResolvedBoot) {
#if defined(ENABLE_INPUT_AUTODETECT) && \
    (defined(ENABLE_INPUT_N64) || defined(ENABLE_INPUT_GAMECUBE) || defined(ENABLE_INPUT_GBA))
#if ADAPT_POLICY_MIXED_RETRO_INPUT
  // The pre-USB Joybus-only scan would commit a single mode before a
  // non-Joybus peer can be discovered.
  if (mixedBootDiscoveryAllowed() &&
      output_supports_mixed_retro_input(get_effective_output_mode())) return;
#endif
  if (!platformShouldResolveAutomaticInputBeforeUsb(autoOutputResolvedBoot) ||
      savedDeviceMode != RZORD_AUTODETECT ||
      deviceMode != RZORD_AUTODETECT) {
    return;
  }

  // USB is still disconnected here. Resolve only the narrow Joybus family so
  // products that expose input-specific USB identity can enumerate correctly.
  const DeviceEnum detectedMode = runAutoDetectionJoybusOnly(true);
  if (!platformAcceptAutomaticInputBeforeUsb(detectedMode)) {
    clearAutoDetectResult();
    resetAutoDetectPins();
    return;
  }

  deviceMode = detectedMode;
  setInputAutoDetectModeActive(true);
  recordInputAutoResolve(
      (uint8_t)detectedMode,
      kAutoInputResolveSourcePreUsbNso, input_autodetect_last_port);
  setAutoInputResolvedGraceUntil(millis() + autoInputResolvedGraceMs(detectedMode));
  markInputHotSwapConnected();
#else
  (void)autoOutputResolvedBoot;
#endif
}

void initializeInputModuleForBoot() {
  createActiveInputAdapter();
  loadPerModeSettings();
  updateBootModuleDescriptionDisplay();
  setupActiveInputAdapter();
  delay(getPostSetupInputSettleMs());
  runInitialModulePolling();
  applyReservedInputPortCountForDescriptorReenum();
  setupActiveInputAdapterStage2();
}

void initializeInputModuleForRuntimeModeChange() {
  createActiveInputAdapter();
  loadPerModeSettings();
  setupActiveInputAdapter();
  delay(getPostSetupInputSettleMs());
  runInitialModulePolling();
  applyReservedInputPortCountForDescriptorReenum();
  setupActiveInputAdapterStage2();
}

void maybeSetupInputUsbBridge(bool outputUsbReady) {
  platformSetupInputUsbBridgeForBoot(outputUsbReady);
}
