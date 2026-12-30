#pragma once

#ifndef ADAPT_POLICY_MIXED_RETRO_INPUT
#define ADAPT_POLICY_MIXED_RETRO_INPUT 0
#endif

#ifndef ADAPT_POLICY_COOPERATIVE_OLED
  #define ADAPT_POLICY_COOPERATIVE_OLED 0
#endif

// U8g2 resets the display with three waits of 100 ms when it starts. They are
// kept in the first second after power-up only. A product whose boot must not
// pause that long either, and whose display has no reset line, sets 0.
#ifndef ADAPT_POLICY_OLED_RESET_WAITS
  #define ADAPT_POLICY_OLED_RESET_WAITS 1
#endif

// Every RP2040 product reboots itself from a stuck boot (8 s) or main loop
// (4 s) and keeps a hard-fault record and the stalled phase and loop step for
// CRASH STATUS. A product that cannot keep both limits sets 0 and says why.
#ifndef ADAPT_POLICY_RP2040_CRASH_TELEMETRY
  #define ADAPT_POLICY_RP2040_CRASH_TELEMETRY 1
#endif

// Product profiles override only the policy that cannot be derived from a
// board, ingress/egress role, or fitted capability. Shared modules consume
// these names and never need a retail-product allow-list.
#ifndef ADAPT_POLICY_QUICK_SELECTED_CONTROLLER
  #define ADAPT_POLICY_QUICK_SELECTED_CONTROLLER 0
#endif
#ifndef ADAPT_POLICY_QUICK_SHOW_INPUT_MODE
  #define ADAPT_POLICY_QUICK_SHOW_INPUT_MODE 0
#endif
#ifndef ADAPT_POLICY_QUICK_SHOW_OUTPUT_MODE
  #define ADAPT_POLICY_QUICK_SHOW_OUTPUT_MODE 0
#endif
#ifndef ADAPT_POLICY_QUICK_SHOW_SOCD
  #define ADAPT_POLICY_QUICK_SHOW_SOCD 1
#endif
#ifndef ADAPT_POLICY_QUICK_STICK_CALIBRATION
  #define ADAPT_POLICY_QUICK_STICK_CALIBRATION 1
#endif
#ifndef ADAPT_POLICY_QUICK_RETAIN_RETRO_FIELDS
  #define ADAPT_POLICY_QUICK_RETAIN_RETRO_FIELDS 1
#endif
#ifndef ADAPT_POLICY_SYSTEM_MENU_USB_INPUT
  #define ADAPT_POLICY_SYSTEM_MENU_USB_INPUT 0
#endif
// OLED minigames submenu (System Settings > Games). Products that hide Games
// leave its handlers, games, and large font out of flash.
#ifndef ADAPT_POLICY_OLED_GAMES
  #if ADAPT_POLICY_SYSTEM_MENU_USB_INPUT || defined(ADAPT_CAP_JVS_INPUT_STATUS)
    #define ADAPT_POLICY_OLED_GAMES 0
  #else
    #define ADAPT_POLICY_OLED_GAMES 1
  #endif
#endif
#ifndef ADAPT_POLICY_SYSTEM_PC_MODE
  #define ADAPT_POLICY_SYSTEM_PC_MODE 0
#endif
#ifndef ADAPT_POLICY_DEFAULT_PC_MODE
  #define ADAPT_POLICY_DEFAULT_PC_MODE HOST_OUTPUT_PREFERENCE_XINPUT
#endif
#ifndef ADAPT_POLICY_MODE_BUTTON_BOOTLOADER_AT_STARTUP
  #define ADAPT_POLICY_MODE_BUTTON_BOOTLOADER_AT_STARTUP 1
#endif
// Home-screen Reset hold also returns the output to Auto on opted-in products.
#ifndef ADAPT_POLICY_RESET_HOLD_AUTO_OUTPUT
  #define ADAPT_POLICY_RESET_HOLD_AUTO_OUTPUT 0
#endif
#ifndef ADAPT_POLICY_SYSTEM_MENU_JVS_INPUT
  #define ADAPT_POLICY_SYSTEM_MENU_JVS_INPUT 0
#endif
#ifndef ADAPT_POLICY_DEFAULT_JVS_USB_OUTPUT
  #define ADAPT_POLICY_DEFAULT_JVS_USB_OUTPUT 0
#endif
#ifndef ADAPT_POLICY_SOCD_FIXED_OFF
  #define ADAPT_POLICY_SOCD_FIXED_OFF 0
#endif
#ifndef ADAPT_POLICY_SOCD_DEFAULT
  #define ADAPT_POLICY_SOCD_DEFAULT SOCD_OFF
#endif
// Turbo, D-pad mode and Adapt chords of a board with no menu.
#ifndef ADAPT_POLICY_DIRECT_BOARD_CONTROLS
  #define ADAPT_POLICY_DIRECT_BOARD_CONTROLS 0
#endif
#ifndef ADAPT_POLICY_FIXED_HOTKEY_ASSIGNMENTS
  #define ADAPT_POLICY_FIXED_HOTKEY_ASSIGNMENTS 0
#endif
#ifndef ADAPT_POLICY_FIRMWARE_UPDATE_NOTICE
  #define ADAPT_POLICY_FIRMWARE_UPDATE_NOTICE 0
#endif
// Offer the OLED setup wizard once on factory defaults.
#ifndef ADAPT_POLICY_FIRST_BOOT_SETUP
  #define ADAPT_POLICY_FIRST_BOOT_SETUP 0
#endif
#ifndef ADAPT_POLICY_HIDE_UNADAPTED_KEYPAD_INPUTS
  #define ADAPT_POLICY_HIDE_UNADAPTED_KEYPAD_INPUTS 0
#endif
// System Settings gets a What's new item: a QR code for the release notes
// (menu/whats_new_qr.h, a Classic2USB link).
#ifndef ADAPT_POLICY_WHATS_NEW_QR
  #define ADAPT_POLICY_WHATS_NEW_QR 0
#endif
#ifndef ADAPT_POLICY_NATIVE_PS3_OUTPUT
  #define ADAPT_POLICY_NATIVE_PS3_OUTPUT 0
#endif
#ifndef ADAPT_POLICY_TOURNAMENT_KIOSK
  #define ADAPT_POLICY_TOURNAMENT_KIOSK 0
#endif
// Start+Up presses Coin (Select), so a cabinet without a coin mech can add
// credits without free-play mappings.
#ifndef ADAPT_POLICY_START_UP_COIN
  #define ADAPT_POLICY_START_UP_COIN 0
#endif
#ifndef ADAPT_PRODUCT_KIOSK_MENU_LABEL
  #define ADAPT_PRODUCT_KIOSK_MENU_LABEL "Kiosk"
#endif
#ifndef ADAPT_PRODUCT_KIOSK_MENU_TITLE
  #define ADAPT_PRODUCT_KIOSK_MENU_TITLE "Kiosk Mode"
#endif
#ifndef ADAPT_POLICY_LEGACY_ANALOG_CALIBRATION
  #define ADAPT_POLICY_LEGACY_ANALOG_CALIBRATION 1
#endif
#ifndef ADAPT_POLICY_USB_INPUT_ANALOG_BENCHMARK
  #define ADAPT_POLICY_USB_INPUT_ANALOG_BENCHMARK 0
#endif
#ifndef ADAPT_POLICY_BT_AUTO_SLEEP
  #define ADAPT_POLICY_BT_AUTO_SLEEP 0
#endif
#ifndef ADAPT_POLICY_USB_BT_OUTPUT_SETTINGS
  #define ADAPT_POLICY_USB_BT_OUTPUT_SETTINGS 0
#endif
#ifndef ADAPT_POLICY_RESERVED_FEEDBACK_STORAGE
  #define ADAPT_POLICY_RESERVED_FEEDBACK_STORAGE 0
#endif
#ifndef ADAPT_POLICY_FIXED_END_RESERVED_FLASH_LAYOUT
  #define ADAPT_POLICY_FIXED_END_RESERVED_FLASH_LAYOUT 0
#endif
#ifndef ADAPT_POLICY_EXPERIMENTAL_XBOXONE_OUTPUT
  #define ADAPT_POLICY_EXPERIMENTAL_XBOXONE_OUTPUT 0
#endif
#ifndef ADAPT_POLICY_AUTH_RAW_FLASH_STORAGE
  #define ADAPT_POLICY_AUTH_RAW_FLASH_STORAGE 0
#endif
#ifndef ADAPT_POLICY_CONTROLLER_FEEDBACK_COMMANDS
  #define ADAPT_POLICY_CONTROLLER_FEEDBACK_COMMANDS 0
#endif
#ifndef ADAPT_POLICY_SERIAL_NEUTRAL_FRAME_INJECTION
  #define ADAPT_POLICY_SERIAL_NEUTRAL_FRAME_INJECTION 0
#endif
#ifndef ADAPT_POLICY_USB_POLL_LATENCY_DIAGNOSTICS
  #define ADAPT_POLICY_USB_POLL_LATENCY_DIAGNOSTICS 0
#endif
#ifndef ADAPT_POLICY_XUSB_PERIODIC_PRESENCE
  #define ADAPT_POLICY_XUSB_PERIODIC_PRESENCE 0
#endif
#ifndef ADAPT_POLICY_USB_HOST_ENUMERATION_BUFFER_SIZE
  #define ADAPT_POLICY_USB_HOST_ENUMERATION_BUFFER_SIZE 0
#endif
#ifndef ADAPT_POLICY_TOUCHPAD_MOUSE_TELEMETRY
  #define ADAPT_POLICY_TOUCHPAD_MOUSE_TELEMETRY 0
#endif
#ifndef ADAPT_POLICY_AUTO_OUTPUT_PROBE_SKIP_INPUT_WARMUP
  #define ADAPT_POLICY_AUTO_OUTPUT_PROBE_SKIP_INPUT_WARMUP 0
#endif
#ifndef ADAPT_POLICY_USB_HOST_STATUS_LED_RUNTIME
  #define ADAPT_POLICY_USB_HOST_STATUS_LED_RUNTIME 0
#endif
#ifndef ADAPT_POLICY_DYNAMIC_N64_NSO_PLAYER_COUNT
  #define ADAPT_POLICY_DYNAMIC_N64_NSO_PLAYER_COUNT 0
#endif
#ifndef ADAPT_POLICY_PS5_DIAGNOSTIC_RUNTIME
  #define ADAPT_POLICY_PS5_DIAGNOSTIC_RUNTIME 0
#endif
#ifndef ADAPT_POLICY_ALWAYS_REFLEX_PSX_MISTER_IDENTITY
  #define ADAPT_POLICY_ALWAYS_REFLEX_PSX_MISTER_IDENTITY 0
#endif
#ifndef ADAPT_POLICY_REFLEX_PSX_MISTER_IDENTITY_WHEN_PSX
  #define ADAPT_POLICY_REFLEX_PSX_MISTER_IDENTITY_WHEN_PSX 0
#endif
#ifndef ADAPT_POLICY_DYNAMIC_MISTER_INPUT_IDENTITY
  #define ADAPT_POLICY_DYNAMIC_MISTER_INPUT_IDENTITY 0
#endif
#ifndef ADAPT_POLICY_HID_OUTPUT_SLOT_CAP
  #define ADAPT_POLICY_HID_OUTPUT_SLOT_CAP 0
#endif
#ifndef ADAPT_POLICY_XINPUT2P_OUTPUT_SLOT_CAP
  #define ADAPT_POLICY_XINPUT2P_OUTPUT_SLOT_CAP 0
#endif
// 0: live sources fill the lowest XInput receiver children (a lone pad on
// either port is player 1). 1: each source keeps its own child, so players
// keep their numbers when another pad drops and returns.
#ifndef ADAPT_POLICY_XINPUT2P_STABLE_CHILDREN
  #define ADAPT_POLICY_XINPUT2P_STABLE_CHILDREN 0
#endif
#ifndef ADAPT_POLICY_LED_DEFAULT_MODE
  #define ADAPT_POLICY_LED_DEFAULT_MODE LED_MODE_OFF
#endif
#ifndef ADAPT_POLICY_LED_DEFAULT_BRIGHTNESS
  #define ADAPT_POLICY_LED_DEFAULT_BRIGHTNESS 128
#endif
#ifndef ADAPT_PRODUCT_USB_PID
  #define ADAPT_PRODUCT_USB_PID 0x1460
#endif
#ifndef ADAPT_PRODUCT_USB_VID
  #define ADAPT_PRODUCT_USB_VID 0x16D0
#endif
#ifndef PRODUCT_PROTOCOL_ID
  #define PRODUCT_PROTOCOL_ID PRODUCT_SHORT_NAME
#endif

#if ADAPT_POLICY_QUICK_SELECTED_CONTROLLER && \
    !defined(ADAPT_CAP_MULTI_SOURCE_CONTROLLER_INPUT)
  #error "Selected-controller menu policy requires multi-source input"
#endif
#if ADAPT_POLICY_USB_BT_OUTPUT_SETTINGS && \
    !defined(ADAPT_CAP_OUTPUT_TRANSPORT_SELECTION)
  #error "USB/Bluetooth output settings require transport selection"
#endif
#if ADAPT_POLICY_QUICK_SHOW_INPUT_MODE && \
    defined(ADAPT_PRIMARY_INGRESS_USB_DEVICE)
  #error "USB-controller ingress is fixed and cannot expose Input Mode"
#endif
#if ADAPT_POLICY_HID_OUTPUT_SLOT_CAP < 0
  #error "HID output slot cap cannot be negative"
#endif
#if ADAPT_POLICY_XINPUT2P_OUTPUT_SLOT_CAP < 0
  #error "XInput2P output slot cap cannot be negative"
#endif
#if defined(ADAPT_HAS_OLED) && defined(ADAPT_PRIMARY_EGRESS_USB_HOST) && \
    !ADAPT_POLICY_QUICK_SHOW_OUTPUT_MODE
  #error "OLED USB-output products must expose Output Mode in Quick Menu"
#endif
