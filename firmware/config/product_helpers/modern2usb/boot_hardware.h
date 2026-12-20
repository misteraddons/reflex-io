#pragma once
#define ADAPT_PRODUCT_HAS_EARLY_VARIANT_INIT 1
#include <Arduino.h>
#include <hardware/watchdog.h>
#include <pico/stdlib.h>
#include "../../../core/rp2040_update_rollback.h"
#include "../../../firmware_platform_config.h"
#include "../../../output/bluetooth/modern2usb_bt_output.h"
#include "../../../platform/rgb_led.h"
#include "../../../platform/runtime/rp2040_crash_telemetry.h"
inline void productEarlyVariantInit() {
  rp2040CrashTelemetryEarlyBootArm();
#if defined(ENABLE_ESP32_RP2040_UPDATE)
  rp2040UpdateRollbackEarlyBoot();
#endif
#if defined(USE_WS2812)
  // The LED data line idles high through its BSS138 shifter (R149/R150
  // pull-ups) whenever GPIO3 is undriven, at power-on and after every reset,
  // so the first low edges can clock stray bits into the chain. begin() holds
  // the line low for a WS2812 reset and latches black at once, instead of
  // leaving a stray colour lit until setup's begin().
  rgbLed.begin();
#endif
}
inline void productPrepareHardwareForBoot() {
#if defined(ENABLE_ESP32_RP2040_UPDATE) && defined(ARDUINO_ARCH_RP2040) && \
    !defined(ARDUINO_ARCH_MBED)
  const bool firmwareUpdateBootHold =
      watchdog_hw->scratch[MODERN2USB_FW_UPDATE_BOOT_HOLD_SCRATCH_MAGIC] ==
          MODERN2USB_FW_UPDATE_BOOT_HOLD_MAGIC &&
      watchdog_hw->scratch[MODERN2USB_FW_UPDATE_BOOT_HOLD_SCRATCH_COMPLEMENT] ==
          ~MODERN2USB_FW_UPDATE_BOOT_HOLD_MAGIC;
  if (firmwareUpdateBootHold) {
    watchdog_hw->scratch[MODERN2USB_FW_UPDATE_BOOT_HOLD_SCRATCH_MAGIC] = 0;
    watchdog_hw->scratch[MODERN2USB_FW_UPDATE_BOOT_HOLD_SCRATCH_COMPLEMENT] = 0;
    modern2usbBtOutputSetFirmwareUpdateHold(true);
  }
#endif
#ifdef USE_WS2812
  rgbLed.begin();
#endif
}
