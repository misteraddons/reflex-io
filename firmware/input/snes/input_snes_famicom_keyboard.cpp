#include "Input_Snes.h"
#include "famicom_expansion_pins.h"
#include "../../core/classic_keyboard_state.h"

#include <initializer_list>

namespace {

void driveStep(const FamicomExpansionPins& pins, uint8_t step) {
  const famicom_keyboard::Outputs out = famicom_keyboard::outputsForStep(step);
  // Reset goes high first: the reset step's falling OUT1 must not leave a count.
  digitalWrite(pins.out0, out.reset ? HIGH : LOW);
  digitalWrite(pins.out2, out.enable ? HIGH : LOW);
  digitalWrite(pins.out1, out.column ? HIGH : LOW);
}

}  // namespace

bool RZInputSnes::famicomKeyboardModeActive() {
  return getInternalMode() == 1 && menu_powerpad_mode == NES_DEVICE_FAMICOM_KEYBOARD;
}

void RZInputSnes::setupFamicomKeyboardPort(uint8_t port) {
  if (port >= input_ports) return;
  const FamicomExpansionPins& pins = kPins[port];
  for (uint8_t data : pins.data) pinMode(data, INPUT_PULLUP);
  for (uint8_t out : {pins.out0, pins.out1, pins.out2}) pinMode(out, OUTPUT);
  driveStep(pins, famicom_keyboard::kResetStep);
  fckbd[port].reset();
  fckbd_step = famicom_keyboard::kResetStep;
  fckbd_step_at_us = micros();
}

// One step for both ports per call, so nothing waits for the lines to settle.
// A scan is 22 steps, about 3 ms at the NES poll rate.
bool RZInputSnes::pollFamicomKeyboards(uint32_t nowMs) {
  if (static_cast<uint32_t>(micros() - fckbd_step_at_us) < famicom_keyboard::kSettleUs) return false;

  famicom_keyboard::ScanEvent events[input_ports] = {};
  for (uint8_t port = 0; port < input_ports; ++port) {
    events[port] = fckbd[port].sample(fckbd_step, readLines(kPins[port]));
  }
  fckbd_step = fckbd_step + 1 < famicom_keyboard::kSteps ? fckbd_step + 1 : famicom_keyboard::kResetStep;
  for (uint8_t port = 0; port < input_ports; ++port) driveStep(kPins[port], fckbd_step);
  fckbd_step_at_us = micros();

  bool changed = false;
  for (uint8_t port = 0; port < input_ports && port < MAX_USB_OUT; ++port) {
    if (events[port] == famicom_keyboard::ScanEvent::None) continue;
    changed = true;
    if (events[port] == famicom_keyboard::ScanEvent::Disconnected) {
      releaseFamicomKeyboardKeys(port);
      setDisconnected(port);
      continue;
    }
    if (events[port] == famicom_keyboard::ScanEvent::Connected) {
      // The keyboard drives no controller buttons: the frame stays connected
      // and empty, and its keys go to the keyboard store.
      controller_state_t& frame = inputFrame(port);
      resetState(port);
      frame.HAS_BTN_START = false;
      frame.HAS_BTN_SELECT = false;
      frame.HAS_ANALOG_STICK_MAIN = false;
      frame.HAS_ANALOG_STICK_AUX = false;
      frame.HAS_ANALOG_TRIGGERS = false;
      frame.HAS_ANALOG_MAIN_BUTTONS = false;
      frame.HAS_ANALOG_DPAD = false;
      frame.analog_sticks = 0;
      frame.analog_buttons = 0;
      frame.analog_pad = 0;
      setInputFrameConnected(frame, true);
      setInputFrameTypeName(frame, "FC Keyboard");
      dtype[port] = SNES_DEVICE_NES;
      slot_physical_port[port] = port;
      clearDisconnectConfirm(port);
      clearClassicKeyboardText(port);
    }
    slotLastSeenMs[port] = nowMs;
    setClassicKeyboardKeys(port, fckbd[port].modifiers(), fckbd[port].keys());
    setUpdated(port);
  }
  return changed;
}

void RZInputSnes::releaseFamicomKeyboardKeys(uint8_t port) {
  clearClassicKeyboardKeys(port);
  clearClassicKeyboardText(port);
}

void RZInputSnes::releaseFamicomKeyboardPorts() {
  if (configured_nes_device_mode != NES_DEVICE_FAMICOM_KEYBOARD) return;
  for (uint8_t port = 0; port < input_ports; ++port) {
    const FamicomExpansionPins& pins = kPins[port];
    for (uint8_t out : {pins.out0, pins.out1, pins.out2}) pinMode(out, INPUT);
    for (uint8_t data : pins.data) pinMode(data, INPUT);
    releaseFamicomKeyboardKeys(port);
  }
}

void printFamicomKeyboardRawDump(Print& out) {
  if (deviceMode != RZORD_NES || menu_powerpad_mode != NES_DEVICE_FAMICOM_KEYBOARD) {
    out.println(F("ERR:FCKBD_NEEDS_NES_DEVICE_KEYBOARD"));
    return;
  }
  // A scan of its own, so the lines are shown even when no keyboard is
  // recognized. It spoils the scan in progress, and no single scan can press
  // or release a key.
  for (uint8_t port = 0; port < sizeof(kPins) / sizeof(kPins[0]); ++port) {
    famicom_keyboard::Keyboard scan;
    uint8_t keyless[2] = {};
    uint8_t disabled = 0;
    for (uint8_t step = 0; step < famicom_keyboard::kSteps; ++step) {
      driveStep(kPins[port], step);
      delayMicroseconds(famicom_keyboard::kSettleUs);
      const uint8_t lines = readLines(kPins[port]);
      scan.sample(step, lines);
      if (step == famicom_keyboard::kDisabledStep) disabled = lines;
      else if (step >= famicom_keyboard::kKeylessStep) keyless[step - famicom_keyboard::kKeylessStep] = lines;
    }
    out.print(F("FCKBD P"));
    out.print(port);
    out.print(F(" KEYLESS=0x"));
    out.print((keyless[1] << 4) | keyless[0], HEX);
    out.print(F(" OFF=0x"));
    out.print(disabled, HEX);
    out.print(F(" SIG="));
    out.print(keyless[0] == 0 && keyless[1] == 0 && disabled == 0x0F ? 1 : 0);
    out.print(F(" ROWS="));
    for (uint8_t row = 0; row < famicom_keyboard::kRows; ++row) {
      if (row) out.print(',');
      out.print(scan.rawRow(row), HEX);
    }
    out.println();
  }
  out.println(F("OK:FCKBD"));
}
