#include "../../product_config.h"
#include "../../firmware_platform_config.h"

#include "platform_modern2usb_led_runtime.h"

#if ADAPT_POLICY_USB_HOST_STATUS_LED_RUNTIME && defined(PIN_RGB_LED) && \
    !defined(DISABLE_RGB_LED_PIO) && !defined(USE_WS2812)
  #error "MODERN2USB RGB support must not compile as an empty runtime stub"
#endif

#if ADAPT_POLICY_USB_HOST_STATUS_LED_RUNTIME && defined(USE_WS2812) && \
    defined(ENABLE_INPUT_USB_BT)

#include <Arduino.h>

#include "../../core/bluetooth_pairing_runtime.h"
#include "../../core/controller_settings_state.h"
#include "../../core/modern2usb_led_policy.h"
#include "../../input/esp32_spi/Input_Esp32Spi.h"
#include "../../menu/menu_firmware_update_screen.h"
#include "../../menu/menu_system_screens.h"
#include "../../output/auth/auth_status.h"
#include "../../output/auth/xbone_auth_passthrough.h"
#include "../../output/output_runtime_state.h"
#include "../boot/boot_ui_runtime.h"
#include "../rgb_led.h"

namespace {

constexpr uint32_t kModern2UsbBootLedBlackoutMs = 1600;

rgb_color_t activeUsbHostColor() {
  const Modern2UsbHostFamily family = modern2usbHostFamilyFromOutputMode(
      static_cast<uint8_t>(canonicalizeOutputMode(get_effective_output_mode())));
  const Modern2UsbLedColor color = modern2usbColorForHostFamily(family);
  return {color.r, color.g, color.b};
}

bool bluetoothPairingVisible() {
  const BluetoothPairingStatus pairing = bluetooth_pairing_status();
  const Esp32SpiRuntimeStatus bridge = esp32SpiRuntimeStatus();
  return pairing.pending || pairing.active || bridge.pairing || bridge.scanning;
}

}  // namespace

void updateModern2UsbLedRuntime() {
  if (millis() < kModern2UsbBootLedBlackoutMs || isBootSplashScreenVisible()) {
    const rgb_color_t off{0, 0, 0};
    rgbLed.setStatusPixels(off, off, true);
    return;
  }

  // White is the product-wide maintenance color. Latch it before the raw
  // ESP32 UART bridge takes exclusive runtime ownership so both pixels remain
  // unambiguously white throughout programming. A pulsing blue override stays
  // reserved for Bluetooth pairing rather than the steady Sony host color.
  if (firmwareUpdateScreenActive()) {
    const FirmwareUpdatePhase phase = firmwareUpdateScreenPhase();
    const uint8_t white = modern2usbFirmwareUpdatePulseLevel(millis());
    rgb_color_t updateColor{white, white, white};
    if (phase == FirmwareUpdatePhase::FactoryPassed) {
      updateColor = COLOR_GREEN;
    } else if (phase == FirmwareUpdatePhase::Failed ||
               phase == FirmwareUpdatePhase::FactoryFailed) {
      updateColor = COLOR_RED;
    }
    rgbLed.setStatusPixels(updateColor, updateColor, true);
    return;
  }

  if (bluetoothPairingVisible()) {
    const uint8_t blue = modern2usbPairingPulseLevel(millis());
    const rgb_color_t pairingColor{0, 0, blue};
    rgbLed.setStatusPixels(pairingColor, pairingColor, true);
    return;
  }
  const outputMode_t activeMode =
      canonicalizeOutputMode(get_effective_output_mode());
  if ((activeMode == OUTPUT_PS4 || activeMode == OUTPUT_PS5) &&
      !authOutputModeHasProvider(activeMode)) {
    const rgb_color_t authColor{0, 0, modern2usbAuthPulseLevel(millis())};
    rgbLed.setStatusPixels(authColor, authColor);
    return;
  }


#ifdef ENABLE_EXPERIMENTAL_XBOXONE_OUTPUT
  if (activeMode == OUTPUT_XBOXONE &&
      authOutputModeRequiresAuth(activeMode)) {
    if (!xbone_auth_passthrough_authenticated()) {
      const rgb_color_t authColor{0, modern2usbAuthPulseLevel(millis()), 0};
      rgbLed.setStatusPixels(authColor, authColor);
      return;
    }
  }
#endif

  if (led_mode != LED_MODE_USB_PORTS) {
    rgbLed.clearStatusPixels();
    return;
  }

  // Both pixels describe the upstream persona; the OLED describes inputs.
  const rgb_color_t hostColor = activeUsbHostColor();
  rgbLed.setStatusPixels(hostColor, hostColor);
}

void latchModern2UsbHostLedBeforeTimingQuietUsb() {
  if (led_mode != LED_MODE_USB_PORTS) return;

  // PS5 suppresses periodic PIO work for the whole session. Latch its host
  // color before device USB connects, so no WS2812 transaction occurs while
  // authentication/report timing is live.
  const rgb_color_t hostColor = activeUsbHostColor();
  rgbLed.setStatusPixels(hostColor, hostColor, true);
  rgbLed.update();
}
void serviceModern2UsbFirmwareUpdateLedRuntime() {
  if (!firmwareUpdateScreenActive()) return;
  updateModern2UsbLedRuntime();
  rgbLed.update();
}

#else

void updateModern2UsbLedRuntime() {}
void serviceModern2UsbFirmwareUpdateLedRuntime() {}

void latchModern2UsbHostLedBeforeTimingQuietUsb() {}
#endif
