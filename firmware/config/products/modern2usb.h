#pragma once

#define PRODUCT_IDENTITY_KEY "MODERN2USB"
// One version for the RP2040 and ESP32 images of a pair (#84): the ESP32
// project reads these four lines (esp32/blueretro/CMakeLists.txt), and both
// updaters refuse versions below core/modern2usb_update_policy.h's floor. The
// release numbers are #17's decision.
#define PRODUCT_VERSION_MAJOR 1
#define PRODUCT_VERSION_MINOR 3
#define PRODUCT_VERSION_PATCH 0
#define PRODUCT_VERSION_STRING "1.3.0"
#if defined(MODERN2USB_RETROZORD_PINOUT)
#define PRODUCT_HARDWARE_TARGET "MODERN2USB_RETROZORD"
#else
#define PRODUCT_HARDWARE_TARGET "MODERN2USB_RP2040"
#endif

#define ADAPT_RUNTIME_PRODUCT_SERVICES_HEADER \
  "../../config/product_helpers/modern2usb/runtime_services.h"
#define ADAPT_PRODUCT_FLASH_SERVICES_HEADER \
  "../config/product_helpers/modern2usb/flash_services.h"
#define ADAPT_PRODUCT_RESET_SERVICES_HEADER \
  "../config/product_helpers/modern2usb/reset_services.h"
#define ADAPT_PRODUCT_NEUTRAL_INJECTION_SERVICES_HEADER \
  "../config/product_helpers/modern2usb/neutral_injection_services.h"
#define ADAPT_MENU_PRODUCT_PAGES_HEADER \
  "../config/product_helpers/modern2usb/menu_pages.h"
#define ADAPT_MENU_SYSTEM_PRODUCT_SERVICES_HEADER \
  "../config/product_helpers/modern2usb/menu_system_services.h"
#define ADAPT_OUTPUT_RUNTIME_PRODUCT_SERVICES_HEADER \
  "../../config/product_helpers/modern2usb/output_runtime_services.h"
#define ADAPT_WEBHID_PRODUCT_TELEMETRY_HEADER \
  "../../../config/product_helpers/modern2usb/webhid_telemetry.h"
#define ADAPT_PLATFORM_BACKGROUND_PRODUCT_HEADER \
  "../../config/product_helpers/modern2usb/platform_background.h"
#define ADAPT_BOOT_HARDWARE_PRODUCT_SERVICES_HEADER \
  "../../config/product_helpers/modern2usb/boot_hardware.h"
#define ADAPT_PLATFORM_INPUT_BOOT_PRODUCT_HEADER \
  "../../config/product_helpers/modern2usb/platform_input_boot.h"
#define ADAPT_PLATFORM_MAINTENANCE_PRODUCT_HEADER \
  "../../config/product_helpers/modern2usb/platform_maintenance.h"
#define ADAPT_PLATFORM_MENU_EVENTS_PRODUCT_HEADER \
  "../../config/product_helpers/modern2usb/platform_menu_events.h"
// Console association runs over the ESP32 bridge; a build without it keeps
// the default (no-op) seam.
#if !defined(DISABLE_INPUT_ESP32_SPI)
#define ADAPT_USB_ASSOCIATION_PRODUCT_HEADER \
  "../../config/product_helpers/modern2usb/usb_association.h"
#endif
#define ADAPT_BOARD_REFLEX_ADAPT2
#define ADAPT_PRIMARY_INGRESS_USB_DEVICE
#define ADAPT_PRIMARY_EGRESS_USB_HOST

#define ADAPT_PRODUCT_CAPABILITY_EXTENSION_HEADER \
  "config/extensions/esp32_capabilities.h"
#define ADAPT_PRODUCT_FEATURE_EXTENSION_HEADER \
  "config/extensions/esp32_feature_gates.h"
#define ADAPT_PRODUCT_HARDWARE_CONTRACT_EXTENSION_HEADER \
  "config/extensions/esp32_hardware_contracts.h"
#define ADAPT_BOOT_STORAGE_PRODUCT_HEADER \
  "../../config/product_helpers/modern2usb/boot_storage.h"

#define ADAPT_POLICY_FIRST_BOOT_SETUP 1
#define ADAPT_HAS_USB_HOST_STACK 1
#define ADAPT_HAS_USB_AUTH_SIDECAR 1
#if !defined(MODERN2USB_RETROZORD_PINOUT)
  #define ADAPT_HAS_OLED 1
  #define ADAPT_HAS_BUZZER 1
  #define ADAPT_HAS_RGB_LED 1
  #define ADAPT_HAS_MODE_BUTTON 1
  #define ADAPT_HAS_RESET_BUTTON 1
  #define ADAPT_HAS_DEBUG_UART 1
  #define ADAPT_HAS_ONBOARD_USB_HUB 1
  #define ADAPT_HAS_ONBOARD_USB_HUB_RESET 1
  #define ADAPT_HAS_USB_HOST_PORT_POWER_SWITCHES 1
  #define ADAPT_HAS_ESP32_BRIDGE 1
#endif

#if defined(MODERN2USB_RETROZORD_PINOUT)
  #define ADAPT_PRODUCT_USB_VID 0x1209
  #define ADAPT_PRODUCT_USB_PID 0x595A
#else
  #define ADAPT_PRODUCT_USB_PID 0x1460
  #define ADAPT_POLICY_DEFAULT_USB_OUTPUT_MODE OUTPUT_MISTER
#endif
#define ADAPT_POLICY_SYSTEM_PC_MODE 1
#define ADAPT_POLICY_DEFAULT_PC_MODE HOST_OUTPUT_PREFERENCE_DINPUT
#define ADAPT_POLICY_QUICK_SELECTED_CONTROLLER 1
#define ADAPT_POLICY_QUICK_SHOW_OUTPUT_MODE 1
#define ADAPT_POLICY_QUICK_STICK_CALIBRATION 0
#define ADAPT_POLICY_QUICK_RETAIN_RETRO_FIELDS 0
#define ADAPT_POLICY_SYSTEM_MENU_USB_INPUT 1
#define ADAPT_POLICY_BT_AUTO_SLEEP 1
// The USB/BT Output transport and persona settings exist while the image
// builds Bluetooth output.
#if defined(ENABLE_EXPERIMENTAL_MODERN2USB_BT_OUTPUT)
#define ADAPT_POLICY_USB_BT_OUTPUT_SETTINGS 1
#endif
#if defined(FORCE_MODERN2USB_AUTO_OUTPUT)
  #define ADAPT_POLICY_FORCE_AUTO_OUTPUT 1
#endif
#define ADAPT_POLICY_RESERVED_FEEDBACK_STORAGE 1
#define ADAPT_POLICY_FIXED_END_RESERVED_FLASH_LAYOUT 1
#define ADAPT_POLICY_CONTROLLER_FEEDBACK_COMMANDS 1
#ifndef ADAPT_POLICY_SERIAL_NEUTRAL_FRAME_INJECTION
  #define ADAPT_POLICY_SERIAL_NEUTRAL_FRAME_INJECTION 1
#endif
#define ADAPT_POLICY_USB_HOST_STATUS_LED_RUNTIME 1
#define ADAPT_POLICY_USB_POLL_LATENCY_DIAGNOSTICS 1
#define ADAPT_POLICY_XUSB_PERIODIC_PRESENCE 1
#define ADAPT_POLICY_USB_HOST_ENUMERATION_BUFFER_SIZE 1343
#define ADAPT_POLICY_RP2040_CRASH_TELEMETRY 1
#define ADAPT_POLICY_TOUCHPAD_MOUSE_TELEMETRY 1
#define ADAPT_POLICY_AUTO_OUTPUT_PROBE_SKIP_INPUT_WARMUP 1
#define ADAPT_POLICY_USB_INPUT_ANALOG_BENCHMARK 1
#define ADAPT_POLICY_LEGACY_ANALOG_CALIBRATION 0
#define ADAPT_POLICY_EXPERIMENTAL_XBOXONE_OUTPUT 1
// Pads come and go (Bluetooth sleep, hot-plug); players keep their receiver child.
#define ADAPT_POLICY_XINPUT2P_STABLE_CHILDREN 1
#if defined(MODERN2USB_RETROZORD_PINOUT)
  #define ADAPT_POLICY_ALWAYS_REFLEX_PSX_MISTER_IDENTITY 0
#else
  #define ADAPT_POLICY_ALWAYS_REFLEX_PSX_MISTER_IDENTITY 1
#endif
#define ADAPT_POLICY_LED_DEFAULT_MODE LED_MODE_USB_PORTS
#define ADAPT_POLICY_LED_DEFAULT_BRIGHTNESS 64

#if defined(MODERN2USB_RETROZORD_PINOUT)
  #define PRODUCT_NAME "RetroZord Modern2USB"
  #define PRODUCT_SHORT_NAME "RetroZord"
  #define PRODUCT_MISTER_MAP_SERIAL "RZordModern2USB"
#else
  #define PRODUCT_NAME "Reflex Adapt Modern2USB"
  #define PRODUCT_SHORT_NAME "Modern2USB"
  #define PRODUCT_MISTER_MAP_SERIAL "ReflexModern2USB"
#endif
#define PRODUCT_PROTOCOL_ID "MODERN2USB"
#define PRODUCT_WEBHID_ID "Modern2USB"
#define PRODUCT_OLED_BOOT_TITLE "Adapt Modern"
#define PRODUCT_OLED_HOME_TITLE "REFLEX"
#define PRODUCT_OLED_SCREENSAVER_TITLE "Adapt Modern"
#define PRODUCT_OLED_ABOUT_TITLE "ADAPT MODERN"
#define PRODUCT_OLED_ABOUT_LINK "Reflex-Adapt-Modern2USB"
