#pragma once

#include <Arduino.h>

#include "../platform/button_handler.h"
#include "device_mode.h"
#include "../firmware_platform_config.h"

#ifdef ADAPT_FEATURE_RESET_BUTTON
extern ButtonHandler resetButton;
#else
extern BootselButtonHandler resetButton;
#endif
extern ButtonHandler modeButton;

#ifdef ENABLE_SERIAL_UI_BUTTONS
enum class SerialUiButton : uint8_t { Left = 1, Right = 2, Both = 3 };
enum class SerialUiButtonResult : uint8_t { Accepted, InvalidDuration, Unavailable, Busy };

SerialUiButtonResult startSerialUiButtonPress(SerialUiButton buttons, long durationMs);
#endif

void delayWithButtonPolling(uint32_t ms);

enum ps4_device_type_emum {
  PS4_DEVICE_TYPE_GAMEPAD = 0,
  PS4_DEVICE_TYPE_ARCADESTICK,
};

extern ps4_device_type_emum ps4_type;

void reboot(bool rediscoverMixedInput = false);
void rebootToBootloader(void);
// For resets that do not go through reboot(): marks the reset as deliberate
// so CRASH STATUS does not report it as a watchdog timeout.
void markIntentionalReset(void);
bool prepareForFirmwareReset(void);
void setLed(uint8_t state);
void waitWithBuzzerUpdates(uint32_t durationMs);
void webhid_set_turbo_rate(uint8_t btn_index, uint8_t rate);
