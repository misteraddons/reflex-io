#pragma once

#include <stdint.h>

// GameCube keyboard controller (ASCII ASC-1901PO and compatible), Joybus type
// 0x0820. It answers the poll 54 00 00 with eight bytes: a 4-bit counter in
// byte 0, up to three key codes in bytes 4-6, and in byte 7 the XOR of those
// four. A code stays in the reply while its key is held.
// Reference for the codes and the checksum: Dolphin's SI_DeviceKeyboard. No
// keyboard has been connected, so the punctuation, Alt and Windows rows below
// still need a real one.
namespace gamecube_keyboard {

constexpr uint8_t kReplyBytes = 8;
constexpr uint8_t kReportKeys = 3;

inline bool replyValid(const uint8_t* reply) {
  return reply[7] == (reply[4] ^ reply[5] ^ reply[6] ^ (reply[0] & 0x0F));
}

// HID usage for a key code, or 0 for a code with no key. Modifiers are their
// usages, 0xE0-0xE7.
inline uint8_t usage(uint8_t code) {
  if (code >= 0x10 && code <= 0x29) return 0x04 + (code - 0x10);  // A-Z
  if (code >= 0x2A && code <= 0x33) return 0x1E + (code - 0x2A);  // 1-9, 0
  if (code >= 0x40 && code <= 0x4B) return 0x3A + (code - 0x40);  // F1-F12
  switch (code) {
    case 0x06: return 0x4A;  // Home
    case 0x07: return 0x4D;  // End
    case 0x08: return 0x4B;  // Page Up
    case 0x09: return 0x4E;  // Page Down
    case 0x0A: return 0x47;  // Scroll Lock
    case 0x34: return 0x2D;  // -
    case 0x35: return 0x2E;  // =
    case 0x36: return 0x46;  // Print Screen
    case 0x37: return 0x2F;  // [
    case 0x38: return 0x30;  // ]
    case 0x39: return 0x33;  // ;
    case 0x3A: return 0x34;  // '
    case 0x3B: return 0x31;  // backslash
    case 0x3C: return 0x36;  // ,
    case 0x3D: return 0x37;  // .
    case 0x3E: return 0x38;  // /
    case 0x3F: return 0x87;  // International 1
    case 0x4C: return 0x29;  // Esc
    case 0x4D: return 0x49;  // Insert
    case 0x4E: return 0x4C;  // Delete
    case 0x4F: return 0x35;  // `
    case 0x50: return 0x2A;  // Backspace
    case 0x51: return 0x2B;  // Tab
    case 0x53: return 0x39;  // Caps Lock
    case 0x54: return 0xE1;  // Left Shift
    case 0x55: return 0xE5;  // Right Shift
    case 0x56: return 0xE0;  // Left Ctrl
    case 0x57: return 0xE2;  // Alt
    case 0x58: return 0xE3;  // Left Windows
    case 0x59: return 0x2C;  // Space
    case 0x5A: return 0xE7;  // Right Windows
    case 0x5B: return 0x65;  // Menu
    case 0x5C: return 0x50;  // Left
    case 0x5D: return 0x51;  // Down
    case 0x5E: return 0x52;  // Up
    case 0x5F: return 0x4F;  // Right
    case 0x61: return 0x28;  // Enter
    default: return 0;
  }
}

// The three codes as HID modifier bits and a six-key list.
inline void toHid(const uint8_t* codes, uint8_t* modifiers, uint8_t* keys) {
  uint8_t count = 0;
  *modifiers = 0;
  for (uint8_t i = 0; i < 6; ++i) keys[i] = 0;
  for (uint8_t i = 0; i < kReportKeys; ++i) {
    const uint8_t key = usage(codes[i]);
    if (key >= 0xE0) *modifiers |= 1u << (key - 0xE0);
    else if (key != 0) keys[count++] = key;
  }
}

}  // namespace gamecube_keyboard
