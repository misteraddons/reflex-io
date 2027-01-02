#pragma once

#if defined(ADAPT_FEATURE_JVS_SWITCHED_SENSE) && \
    (!defined(ADAPT_HAS_JVS_SENSE_SWITCH) || !defined(PIN_JVS_REVISION) || \
     !defined(PIN_JVS_SENSE_SEL0) || !defined(PIN_JVS_SENSE_SEL1) || \
     !defined(PIN_JVS_SENSE) || PIN_JVS_SENSE < 26 || PIN_JVS_SENSE > 29 || \
     PIN_JVS_SENSE_SEL1 != PIN_JVS_SENSE_SEL0 + 1 || \
     PIN_JVS_REVISION == PIN_JVS_SENSE_SEL0 || PIN_JVS_REVISION == PIN_JVS_SENSE_SEL1)
  #error "Switched JVS SENSE requires a revision strap, adjacent selects and a passive ADC input"
#endif

#if defined(ADAPT_FEATURE_MAPLE_DEVICE) && \
    (!defined(ADAPT_HAS_MAPLE_PORT) || !defined(ADAPT_USB_HOST_SWITCHED_VBUS) || \
     !defined(PIN_MAPLE_A) || !defined(PIN_MAPLE_B) || PIN_MAPLE_B != PIN_MAPLE_A + 1 || \
     !defined(PIN_MAPLE_PLAYER) || !defined(PIN_MAPLE_SENSE) || \
     !defined(PIN_MAPLE_STATUS_LED) || MAX_USB_DEVICES != 1)
  #error "Maple output requires a fitted adjacent GPIO pair and one native USB host port"
#endif
#if defined(ADAPT_USB_HOST_SWITCHED_VBUS) && \
    (!defined(ADAPT_USB_HOST_NATIVE_RHPORT) || !defined(PIN_USB_VBUS_ENABLE) || \
     !defined(PIN_USB_VBUS_FAULT) || !defined(PIN_USB_VBUS_ADC) || \
     PIN_USB_VBUS_ADC < 26 || PIN_USB_VBUS_ADC > 29)
  #error "Switched USB host VBUS requires native USB, enable/fault GPIOs and an ADC pin"
#endif

#if defined(ADAPT_FEATURE_OLED_DISPLAY) && !defined(ADAPT_HAS_OLED)
  #error "OLED display feature requires ADAPT_HAS_OLED"
#endif
#if defined(ADAPT_HAS_OLED) && !defined(ADAPT_HARDWARE_STUB) && \
    (!defined(PIN_OLED_SDA) || !defined(PIN_OLED_SCL))
  #error "OLED capability requires SDA and SCL pins"
#endif

#if defined(ADAPT_FEATURE_BUZZER) && !defined(ADAPT_HAS_BUZZER)
  #error "Buzzer feature requires ADAPT_HAS_BUZZER"
#endif
#if defined(ADAPT_HAS_BUZZER) && !defined(ADAPT_HARDWARE_STUB) && \
    !defined(PIN_BUZZER) && !defined(PIN_BUZZER_LED)
  #error "Buzzer capability requires PIN_BUZZER or PIN_BUZZER_LED"
#endif

#if defined(ADAPT_FEATURE_RGB_LED) && !defined(ADAPT_HAS_RGB_LED)
  #error "RGB LED feature requires ADAPT_HAS_RGB_LED"
#endif
#if defined(ADAPT_HAS_RGB_LED) && !defined(ADAPT_HARDWARE_STUB) && \
    !defined(PIN_RGB_LED) && !defined(PIN_STATUS_LED) && \
    !defined(PIN_BUZZER_LED)
  #error "RGB LED capability requires a supported LED pin"
#endif

#if defined(ADAPT_HAS_MODE_BUTTON) && !defined(ADAPT_HARDWARE_STUB)
  #if !defined(PIN_MODE_BTN) || PIN_MODE_BTN == 0xFF || PIN_MODE_BTN == 255
    #error "Mode-button capability requires a real GPIO"
  #endif
#endif
#if defined(ADAPT_HAS_RESET_BUTTON) && !defined(PIN_RESET_BTN)
  #error "Reset-button capability requires PIN_RESET_BTN"
#endif
#if defined(ADAPT_HAS_DEBUG_UART) && \
    (!defined(PIN_DEBUG_UART_TX) || !defined(PIN_DEBUG_UART_RX))
  #error "Debug-UART capability requires TX and RX pins"
#endif
#if defined(ENABLE_DEBUG_UART) && !defined(ADAPT_HAS_DEBUG_UART)
  #error "Debug UART was enabled on hardware without that capability"
#endif

#if defined(ADAPT_HAS_USB_HOST_STACK) && \
    !defined(ADAPT_USB_HOST_NATIVE_RHPORT) && \
    !defined(PIN_USB_HOST_DP) && !defined(PIN_USB_HOST_DP_DEFAULT)
  #error "PIO USB host-stack capability requires a D+ pin"
#endif
#if defined(ADAPT_USB_HOST_NATIVE_RHPORT) && \
    !defined(ADAPT_HAS_USB_HOST_STACK)
  #error "Native USB-host routing requires the USB host stack"
#endif
#if defined(ADAPT_USB_HOST_NATIVE_RHPORT) && defined(ADAPT_OUTPUT_USB_DEVICE)
  #error "RP2040 native USB cannot be host and device simultaneously"
#endif
#if defined(ADAPT_USB_HOST_NATIVE_RHPORT) && !defined(USE_TINYUSB_HOST)
  #error "Native RP2040 USB host requires the Arduino-Pico USE_TINYUSB_HOST stack"
#endif
#if defined(ADAPT_CAP_NATIVE_USB_OFF) && \
    (defined(ADAPT_OUTPUT_USB_DEVICE) || defined(ADAPT_USB_HOST_NATIVE_RHPORT) || \
     defined(USE_TINYUSB_HOST) || defined(ENABLE_RUNTIME_SERIAL_DEBUG_CDC))
  #error "The native USB pair belongs to another processor: no device, native host or CDC"
#endif
#if defined(ADAPT_CAP_NATIVE_USB_OFF) && !defined(ADAPT_HAS_RESET_BUTTON)
  // Without one, Reset/Left is the chip's own BOOTSEL line, which the other
  // processor uses to load firmware.
  #error "A shared native USB pair needs a Reset/Left button that is not BOOTSEL"
#endif
#if defined(ADAPT_HAS_USB_AUTH_SIDECAR) && \
    !defined(ADAPT_HAS_USB_HOST_STACK)
  #error "USB auth sidecar requires the USB host stack"
#endif
#if defined(ADAPT_HAS_ONBOARD_USB_HUB) && \
    (!defined(ADAPT_USB_HOST_LEFT_ROOT_PORT) || \
     !defined(ADAPT_USB_HOST_RIGHT_ROOT_PORT) || \
     !defined(ADAPT_USB_HOST_HAS_ONBOARD_HUB))
  #error "Onboard USB hub capability requires both root-port identities"
#endif
#if defined(ADAPT_HAS_ONBOARD_USB_HUB_RESET) && \
    (!defined(ADAPT_HAS_ONBOARD_USB_HUB) || !defined(PIN_USB_HUB_RESET))
  #error "Onboard USB hub reset capability requires an onboard hub and PIN_USB_HUB_RESET"
#endif
#if defined(ADAPT_HAS_USB_HOST_PORT_POWER_SWITCHES) && \
    (!defined(ADAPT_HAS_ONBOARD_USB_HUB) || \
     !defined(PIN_USB_HOST_LEFT_PWR_EN) || \
     !defined(PIN_USB_HOST_RIGHT_PWR_EN) || \
     PIN_USB_HOST_LEFT_PWR_EN == PIN_USB_HOST_RIGHT_PWR_EN)
  #error "USB host port power switches require an onboard hub and distinct left/right enable pins"
#endif
#if defined(ADAPT_HAS_ONBOARD_USB_HUB_RESET) && \
    defined(ADAPT_HAS_USB_HOST_PORT_POWER_SWITCHES) && \
    (PIN_USB_HUB_RESET == PIN_USB_HOST_LEFT_PWR_EN || \
     PIN_USB_HUB_RESET == PIN_USB_HOST_RIGHT_PWR_EN)
  #error "USB hub reset pin cannot collide with a port power enable pin"
#endif

#if ADAPT_ARCADE_PLAYER_COUNT > 1 && \
    (ADAPT_ARCADE_PLAYER_COUNT != 2 || MAX_USB_DEVICES != ADAPT_ARCADE_PLAYER_COUNT || \
     !defined(ADAPT_HAS_ONBOARD_USB_HUB) || !defined(PIN_DB15_P2_UP))
  #error "Two arcade players need a USB slot, a hub port and output pins each"
#endif

#if defined(ADAPT_HAS_LATENCY_HARNESS) && \
    (!defined(PIN_LATENCY_PULSE) || !defined(PIN_LATENCY_RETURN))
  #error "Latency-harness capability requires pulse and return pins"
#endif

#if defined(ENABLE_NFC) && !defined(ADAPT_HAS_NFC_BRIDGE)
  #error "NFC was enabled without ADAPT_HAS_NFC_BRIDGE"
#endif
#if defined(ADAPT_HAS_NFC_BRIDGE) && \
    (!defined(PIN_NFC_SDA) || !defined(PIN_NFC_SCL))
  #error "NFC capability requires dedicated NFC I2C pin aliases"
#endif
#if defined(ADAPT_HAS_RAIL_MONITOR) && \
    !defined(ADAPT_RAIL_MONITOR_BACKEND_READY)
  #error "Rail-monitor capability requires a private sensor backend contract"
#endif

#if defined(ADAPT_HARDWARE_STUB) && \
    (defined(ADAPT_HAS_OLED) || defined(ADAPT_HAS_BUZZER) || \
     defined(ADAPT_HAS_RGB_LED) || defined(ADAPT_HAS_MODE_BUTTON) || \
     defined(ADAPT_HAS_RESET_BUTTON) || defined(ADAPT_HAS_DEBUG_UART) || \
     defined(ADAPT_HAS_USB_HOST_STACK) || \
     defined(ADAPT_HAS_USB_AUTH_SIDECAR) || \
     defined(ADAPT_HAS_ONBOARD_USB_HUB) || \
     defined(ADAPT_HAS_ONBOARD_USB_HUB_RESET) || \
     defined(ADAPT_HAS_USB_HOST_PORT_POWER_SWITCHES) || \
     defined(ADAPT_HAS_NFC_BRIDGE) || defined(ADAPT_HAS_RAIL_MONITOR))
  #error "Hardware stubs cannot claim fitted peripherals"
#endif

// The Linux SDL controller table is compiled in (USB2DB15) or read from flash
// (MODERN2USB), never both, and only the fixed-end reserved layout keeps the
// sectors the flash copy uses (core/rp2040_update_rollback_format.h).
#if defined(ADAPT_CAP_SDL_CONTROLLER_FLASH_TABLE) && \
    (defined(ADAPT_CAP_SDL_CONTROLLER_MAPPINGS) || \
     defined(ADAPT_CAP_SDL_CONTROLLER_IDENTITIES) || \
     !ADAPT_POLICY_FIXED_END_RESERVED_FLASH_LAYOUT)
  #error "The SDL controller table is either compiled in or read from the fixed-end flash layout"
#endif
