#pragma once
#include "../../../core/device_runtime_state.h"
#include "../../../output/output_runtime_state.h"
inline uint32_t productAdjustInitialInputPollingDuration(uint32_t durationMs) {
#if ADAPT_POLICY_AUTO_OUTPUT_PROBE_SKIP_INPUT_WARMUP
  if (configuredOutputMode == OUTPUT_AUTO && autoDetectState == AUTO_STATE_IDLE) return 0;
#endif
#ifdef ENABLE_INPUT_USB_BT
  if (deviceMode == RZORD_ESP32_SPI) return 3000;
#endif
  return durationMs;
}
inline void productSetupInputUsbBridgeForBoot(bool) {}
