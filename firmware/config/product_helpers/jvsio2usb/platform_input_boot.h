#pragma once
#include "../../../core/device_runtime_state.h"
#include "../../../input/usb_host/input_usb_host_service.h"
#include "../../../output/auth/auth_status.h"
#include "../../../output/output_capabilities.h"
#include "../../../output/output_runtime_state.h"
inline uint32_t productAdjustInitialInputPollingDuration(uint32_t durationMs) { return durationMs; }
inline void productSetupInputUsbBridgeForBoot(bool outputUsbReady) {
#if defined(ENABLE_USB_AUTH_SIDECAR) && !defined(ENABLE_INPUT_USB)
  bool shouldStart = false;
#if defined(PRODUCT_JVSIO2USB_PS5DIAG) && !defined(PS5_DIAG_USE_PERSISTED_SETTINGS)
  shouldStart = true;
#elif defined(PRODUCT_JVSIO2USB_PS5DIAG) && defined(PS5_DIAG_USE_PERSISTED_SETTINGS)
  shouldStart = canonicalizeOutputMode(get_effective_output_mode()) == OUTPUT_PS5;
#else
  const outputMode_t mode = get_effective_output_mode();
  if (!output_allows_management_usb_endpoints(mode)) {
    if (canonicalizeOutputMode(mode) == OUTPUT_PS5 || canonicalizeOutputMode(mode) == OUTPUT_XBOXONE) {
      shouldStart = outputUsbReady;
    } else if (is_auto_output_mode_selected() && autoDetectState == AUTO_STATE_PLAYSTATION &&
               canonicalizeOutputMode(mode) == OUTPUT_PS4) {
      shouldStart = outputUsbReady;
    } else if (canonicalizeOutputMode(mode) == OUTPUT_PS4 && !authOutputModeHasProvider(OUTPUT_PS4)) {
      shouldStart = outputUsbReady;
    }
  }
#endif
  if (!shouldStart) return;
#ifdef ENABLE_INPUT_DREAMCAST
  if (deviceMode == RZORD_DREAMCAST) return;
#endif
  usb_host_service_request_start();
#else
  (void)outputUsbReady;
#endif
}
