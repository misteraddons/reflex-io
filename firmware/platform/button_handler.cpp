#include "button_handler.h"
#include "button_handler_internal.h"
#include "../product_config.h"

// A board whose Reset/Left switch is wired to another controller names a header
// with bool productResetButtonHeld().
#ifdef ADAPT_REMOTE_RESET_BUTTON_HEADER
#include "../core/firmware_support.h"
#include ADAPT_REMOTE_RESET_BUTTON_HEADER
#endif

#ifdef ENABLE_SERIAL_UI_BUTTONS
#include "../product_config.h"
#include "../core/firmware_support.h"

namespace {

// Account for the debouncer and the left button's 16 ms idle polling cadence
// at each edge. The requested time is the intended debounced hold time.
constexpr uint32_t kSerialButtonEdgeMarginMs = BTN_DEBOUNCE_MS + 32;
uint32_t serialPressStartedMs = 0;
uint32_t serialPressDurationMs = 0;
uint8_t serialPressedButtons = 0;

bool serialUiButtonPressed(SerialUiButton button) {
  if (serialPressDurationMs == 0) return false;
  const uint32_t elapsed = millis() - serialPressStartedMs;
  if (elapsed >= serialPressDurationMs + kSerialButtonEdgeMarginMs) {
    serialPressDurationMs = 0;
    return false;
  }
  return elapsed < serialPressDurationMs &&
         (serialPressedButtons & static_cast<uint8_t>(button)) != 0;
}

}  // namespace

SerialUiButtonResult startSerialUiButtonPress(SerialUiButton buttons, long durationMs) {
  if (durationMs < 100 || durationMs > 5000) return SerialUiButtonResult::InvalidDuration;
#ifndef ADAPT_FEATURE_MODE_BUTTON
  if (buttons != SerialUiButton::Left) return SerialUiButtonResult::Unavailable;
#endif
  const uint32_t now = millis();
  if (serialPressDurationMs != 0 &&
      now - serialPressStartedMs < serialPressDurationMs + kSerialButtonEdgeMarginMs) {
    return SerialUiButtonResult::Busy;
  }
  serialPressStartedMs = now;
  serialPressDurationMs = static_cast<uint32_t>(durationMs) + kSerialButtonEdgeMarginMs;
  serialPressedButtons = static_cast<uint8_t>(buttons);
  return SerialUiButtonResult::Accepted;
}
#endif

bool ButtonHandler::readButton() {
#ifdef ADAPT_REMOTE_RESET_BUTTON_HEADER
  if (this == &resetButton) return productResetButtonHeld();
#endif
  if (pin == BUTTON_HANDLER_NO_PIN) {
    return false;
  }
  const bool raw = digitalRead(pin);
  const bool physical = active_low ? !raw : raw;
#ifdef ENABLE_SERIAL_UI_BUTTONS
  if (this == &modeButton) return serialUiButtonPressed(SerialUiButton::Right) || physical;
  #ifdef ADAPT_FEATURE_RESET_BUTTON
  if (this == &resetButton) return serialUiButtonPressed(SerialUiButton::Left) || physical;
  #endif
#endif
  return physical;
}

ButtonHandler::ButtonHandler(
    uint8_t pin_num,
    bool is_active_low,
    uint32_t long_press_duration_ms)
  : pin(pin_num),
    active_low(is_active_low),
    long_press_ms(long_press_duration_ms),
    last_raw(false),
    current_state(false),
    last_change_time(0),
    press_start_time(0),
    tap_count(0),
    first_tap_time(0),
    long_press_fired(false),
    waiting_for_double_tap(false),
    suppress_until_release(false),
    pendingEvent(BTN_EVENT_NONE) {}

void ButtonHandler::begin() {
  if (pin == BUTTON_HANDLER_NO_PIN) {
    last_raw = false;
    current_state = false;
    suppress_until_release = false;
    return;
  }
  pinMode(pin, INPUT_PULLUP);
  last_raw = readButton();
  current_state = last_raw;
  suppress_until_release = false;
}

void ButtonHandler::suppressUntilRelease() {
  uint32_t now = millis();
  last_raw = readButton();
  current_state = last_raw;
  last_change_time = now;
  press_start_time = 0;
  tap_count = 0;
  first_tap_time = 0;
  long_press_fired = false;
  waiting_for_double_tap = false;
  suppress_until_release = true;
  pendingEvent = BTN_EVENT_NONE;
}

bool ButtonHandler::isPressed() {
#ifdef ADAPT_REMOTE_RESET_BUTTON_HEADER
  if (this == &resetButton) return current_state;
#endif
  return pin == BUTTON_HANDLER_NO_PIN ? false : current_state;
}

void ButtonHandler::poll() {
  if (button_handler_internal::updateSuppressedState(
        readButton(), millis(),
        last_raw, current_state,
        last_change_time, press_start_time,
        tap_count, first_tap_time,
        long_press_fired, waiting_for_double_tap,
        suppress_until_release, pendingEvent)) {
    return;
  }

  button_handler_internal::pollState(
    readButton(), millis(),
    last_raw, current_state,
    last_change_time, press_start_time,
    tap_count, first_tap_time,
    long_press_fired, waiting_for_double_tap,
    long_press_ms,
    pendingEvent
  );
}

ButtonEvent ButtonHandler::update() {
  if (button_handler_internal::updateSuppressedState(
        readButton(), millis(),
        last_raw, current_state,
        last_change_time, press_start_time,
        tap_count, first_tap_time,
        long_press_fired, waiting_for_double_tap,
        suppress_until_release, pendingEvent)) {
    return BTN_EVENT_NONE;
  }

  return button_handler_internal::updateState(
    readButton(), millis(),
    last_raw, current_state,
    last_change_time, press_start_time,
    tap_count, first_tap_time,
    long_press_fired, waiting_for_double_tap,
    long_press_ms, pendingEvent, true
  );
}

bool BootselButtonHandler::readButton() {
#if defined(ENABLE_SERIAL_UI_BUTTONS) && !defined(ADAPT_FEATURE_RESET_BUTTON)
  if (this == &resetButton) {
    const bool physical = BOOTSEL;
    return serialUiButtonPressed(SerialUiButton::Left) || physical;
  }
#endif
  return BOOTSEL;  // BOOTSEL macro reads the boot button state
}

BootselButtonHandler::BootselButtonHandler()
  : long_press_ms(BTN_RESET_LONG_PRESS_MS),
    last_raw(false),
    current_state(false),
    last_change_time(0),
    press_start_time(0),
    tap_count(0),
    first_tap_time(0),
    long_press_fired(false),
    waiting_for_double_tap(false),
    suppress_until_release(false),
    pendingEvent(BTN_EVENT_NONE) {}

void BootselButtonHandler::begin() {
  // No pin setup needed for BOOTSEL
  last_raw = readButton();
  current_state = last_raw;
  suppress_until_release = false;
}

void BootselButtonHandler::suppressUntilRelease() {
  uint32_t now = millis();
  last_raw = readButton();
  current_state = last_raw;
  last_change_time = now;
  press_start_time = 0;
  tap_count = 0;
  first_tap_time = 0;
  long_press_fired = false;
  waiting_for_double_tap = false;
  suppress_until_release = true;
  pendingEvent = BTN_EVENT_NONE;
}

bool BootselButtonHandler::isPressed() {
  return current_state;
}

void BootselButtonHandler::poll() {
  if (button_handler_internal::updateSuppressedState(
        readButton(), millis(),
        last_raw, current_state,
        last_change_time, press_start_time,
        tap_count, first_tap_time,
        long_press_fired, waiting_for_double_tap,
        suppress_until_release, pendingEvent)) {
    return;
  }

  button_handler_internal::pollState(
    readButton(), millis(),
    last_raw, current_state,
    last_change_time, press_start_time,
    tap_count, first_tap_time,
    long_press_fired, waiting_for_double_tap,
    long_press_ms,
    pendingEvent
  );
}

ButtonEvent BootselButtonHandler::update() {
  if (button_handler_internal::updateSuppressedState(
        readButton(), millis(),
        last_raw, current_state,
        last_change_time, press_start_time,
        tap_count, first_tap_time,
        long_press_fired, waiting_for_double_tap,
        suppress_until_release, pendingEvent)) {
    return BTN_EVENT_NONE;
  }

  return button_handler_internal::updateState(
    readButton(), millis(),
    last_raw, current_state,
    last_change_time, press_start_time,
    tap_count, first_tap_time,
    long_press_fired, waiting_for_double_tap,
    long_press_ms, pendingEvent, false
  );
}
