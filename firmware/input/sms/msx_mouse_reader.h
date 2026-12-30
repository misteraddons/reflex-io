#pragma once

#include <stdint.h>

// MSX and FM Towns mouse on the Japanese PC input. The computer drives the
// strobe (pin 8). Each strobe edge presents the next nibble on Up, Down, Left
// and Right as D0..D3 (line high = 1): strobe high X high, low X low, high Y
// high, low Y low. Each axis is an 8-bit two's-complement count since the
// previous packet, positive to the left and up. Pins 6 and 7 are the left and
// right buttons, low while held.
// Sources: MSX Datapack mouse description (via MSX Resource Center) and MAME's
// msx/ctrl/mouse.cpp (research only). Unverified on hardware.
//
// The 9-pin adapter grounds pin 8 and gives pin 9 a signal line, so the mouse
// needs a plug that swaps the two. Pads also work through that plug, and a pad
// without it only has its pin 9 ground let go through a 10 kohm pull-up for
// each strobe pulse.
struct MsxMousePort {
  uint32_t dueUs = 0;
  int16_t deferX = 0;
  int16_t deferY = 0;
  bool active = false;
  uint8_t confirm = 0;
  uint8_t leave = 0;
  uint8_t tail = 0xFF;  // the lines a moving mouse's last probe left
  bool allLow = false;
};

namespace msx_mouse {

// Waits after each strobe edge before sampling. The mouse's processor takes
// longest to answer the first.
constexpr uint8_t kFirstNibbleWaitUs = 100;
constexpr uint8_t kNibbleWaitUs = 50;
// The pause also lets a mouse that missed an edge start its next packet afresh.
constexpr uint32_t kPacketIntervalUs = 8000;
// A port without a pad is probed this often, and one with a moving mouse
// every packet interval.
constexpr uint32_t kProbeIntervalUs = 250000;
constexpr uint8_t kConfirmPackets = 3;  // all-zero packets, a mouse at rest
// The same on a port whose pad was already used, two seconds. An FM Towns pad
// without the plug holds all four lines low for Run + Select, and that is
// what a mouse at rest looks like.
constexpr uint8_t kConfirmPacketsInUse = 250;
constexpr uint8_t kLeavePackets = 32;   // pad-like packets, a quarter second
constexpr uint8_t kNoTail = 0xFF;

// Four equal nibbles are a pad that ignores the strobe or, all ones, an empty
// port. A pad that uses it reads idle with the strobe high. All zero is a
// mouse at rest: no pad shows all four directions in both strobe states.
inline constexpr bool padLikePacket(uint16_t packet) {
  return packet != 0 && (packet >> 8) == (packet & 0xFF) &&
         ((packet & 0xF0) == 0xF0 || ((packet >> 4) & 0x0F) == (packet & 0x0F));
}

inline constexpr int16_t usbDx(uint16_t packet) {
  return static_cast<int16_t>(-static_cast<int8_t>(packet >> 8));
}
inline constexpr int16_t usbDy(uint16_t packet) {
  return static_cast<int16_t>(-static_cast<int8_t>(packet & 0xFF));
}

}  // namespace msx_mouse
