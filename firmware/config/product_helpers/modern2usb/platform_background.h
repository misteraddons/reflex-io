#pragma once
#include <Arduino.h>
#include "../../../firmware_platform_config.h"
#include "../../../output/auth/auth_status.h"
#include "../../../output/output_runtime_state.h"
#include "../../../platform/rgb_led.h"
#include "../../../platform/runtime/platform_modern2usb_led_runtime.h"
namespace product_platform_background_detail {
#if ADAPT_POLICY_USB_HOST_STATUS_LED_RUNTIME && defined(USE_WS2812)
inline bool ps5MissingAuthLedWasActive = false;
inline uint32_t ps5MissingAuthLedUpdatedAtMs = 0;
#endif
}
inline void productRunTimingQuietBackgroundTasks() {
#if ADAPT_POLICY_USB_HOST_STATUS_LED_RUNTIME && defined(USE_WS2812)
  using namespace product_platform_background_detail;
  const uint32_t nowMs = millis();
  if (!authOutputModeHasProvider(OUTPUT_PS5)) {
    if (ps5MissingAuthLedUpdatedAtMs == 0 || nowMs - ps5MissingAuthLedUpdatedAtMs >= 33) {
      updateModern2UsbLedRuntime();
      rgbLed.update();
      ps5MissingAuthLedUpdatedAtMs = nowMs;
    }
    ps5MissingAuthLedWasActive = true;
  } else if (ps5MissingAuthLedWasActive) {
    latchModern2UsbHostLedBeforeTimingQuietUsb();
    ps5MissingAuthLedWasActive = false;
    ps5MissingAuthLedUpdatedAtMs = 0;
  }
#endif
}
inline void productResetBackgroundAfterTimingQuiet() {
#if ADAPT_POLICY_USB_HOST_STATUS_LED_RUNTIME && defined(USE_WS2812)
  product_platform_background_detail::ps5MissingAuthLedWasActive = false;
  product_platform_background_detail::ps5MissingAuthLedUpdatedAtMs = 0;
#endif
}
inline void productUpdateBackgroundTasks() {
#if ADAPT_POLICY_USB_HOST_STATUS_LED_RUNTIME && defined(USE_WS2812)
  updateModern2UsbLedRuntime();
#endif
}
