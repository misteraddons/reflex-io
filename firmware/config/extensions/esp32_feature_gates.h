#pragma once

#if defined(ADAPT_HAS_ESP32_BRIDGE) && \
    !defined(DISABLE_INPUT_ESP32_SPI) && !defined(ADAPT_HARDWARE_STUB)
  #define ENABLE_INPUT_ESP32_SPI
  #if ADAPT_POLICY_BT_AUTO_SLEEP
    #define ADAPT_FEATURE_BT_AUTO_SLEEP
  #endif
#endif

// Modern2USB normally treats wired USB and the onboard Bluetooth bridge as
// concurrent controller sources. Keep the standalone bridge mode available as
// a diagnostic fallback, but make normal USB mode own both transports.
#if defined(ADAPT_BRIDGE_USB_TO_USB) && defined(ENABLE_INPUT_USB) && \
    defined(ENABLE_INPUT_ESP32_SPI)
  #define ENABLE_INPUT_USB_BT
#endif

#if defined(ENABLE_USB_BT_HCI) || defined(ENABLE_INPUT_ESP32_SPI)
  #define ENABLE_BLUETOOTH_PAIRING 1
#endif
