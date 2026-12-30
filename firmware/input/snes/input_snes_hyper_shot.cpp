#include "Input_Snes.h"
#include "famicom_expansion_pins.h"
#include "../shared/input_button_bits.h"

#include <initializer_list>

// Konami Hyper Shot, on the Famicom expansion port through the keyboard's
// plug: Run and Jump buttons for two players. Each player's pair answers on
// $4017 while its enable is low, Player 1 on D1 and D2 with OUT2, Player 2 on
// D3 and D4 with OUT1, so both enables stay low. A held button pulls its line
// low. Sources: NESdev "Konami Hyper Shot" and nocash's Everynes.
// https://www.nesdev.org/wiki/Konami_Hyper_Shot
//
// The Hyper Shot cannot be told from an empty port, so while it is selected
// Player 1 and Player 2 are always there, and it works in either port.
namespace {

constexpr uint32_t kReadIntervalUs = 4000;  // longer than the buttons bounce
constexpr uint8_t kPlayers = 2;
constexpr uint8_t kNeverRead = 0xFF;

}  // namespace

bool RZInputSnes::hyperShotModeActive() {
  return getInternalMode() == 1 && menu_powerpad_mode == NES_DEVICE_HYPER_SHOT;
}

void RZInputSnes::setupHyperShotPorts() {
  for (const FamicomExpansionPins& pins : kPins) {
    for (uint8_t data : pins.data) pinMode(data, INPUT_PULLUP);
    for (uint8_t out : {pins.out0, pins.out1, pins.out2}) {
      pinMode(out, OUTPUT);
      digitalWrite(out, LOW);
    }
  }
  hyper_shot_pressed = kNeverRead;
  hyper_shot_read_us = micros();
}

bool RZInputSnes::pollHyperShot() {
  if (static_cast<uint32_t>(micros() - hyper_shot_read_us) < kReadIntervalUs) return false;
  hyper_shot_read_us = micros();
  const uint8_t pressed = ~(readLines(kPins[0]) & readLines(kPins[1])) & 0x0F;
  if (pressed == hyper_shot_pressed) return false;
  const bool first = hyper_shot_pressed == kNeverRead;
  hyper_shot_pressed = pressed;
  for (uint8_t player = 0; player < kPlayers && player < MAX_USB_OUT; ++player) {
    controller_state_t& frame = inputFrame(player);
    if (first) {
      resetState(player);
      frame.HAS_BTN_START = false;
      frame.HAS_BTN_SELECT = false;
      setInputFrameConnected(frame, true);
      setInputFrameTypeName(frame, "Hyper Shot");
      // dtype stays empty: Auto must not take these for a controller that
      // someone plugged in.
    }
    const uint8_t buttons = pressed >> (player * 2);
    frame.digital_buttons = ((buttons & 1) ? INPUT_A : 0) | ((buttons & 2) ? INPUT_B : 0);
    setUpdated(player);
  }
  return true;
}

void RZInputSnes::releaseHyperShotPorts() {
  if (configured_nes_device_mode != NES_DEVICE_HYPER_SHOT) return;
  for (const FamicomExpansionPins& pins : kPins) {
    for (uint8_t out : {pins.out0, pins.out1, pins.out2}) pinMode(out, INPUT);
    for (uint8_t data : pins.data) pinMode(data, INPUT);
  }
}
