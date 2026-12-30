#pragma once

#include <stdint.h>
#include <string.h>

// Keys held on a native classic keyboard (Dreamcast, Famicom or GameCube), per
// physical input slot, in HID boot-keyboard form: modifier bits and up to six
// usage codes. Kept outside controller_state_t so pads pay no RAM for it.
// Keyboard output and the keyboard half of KB+Mouse send these keys as they
// are; no other output reads them.
//
// out_usb.h is included inside extern "C"; the C++ block keeps one linkage,
// and so one store, for the input module and the USB output alike.
extern "C++" {

constexpr uint8_t kClassicKeyboardPorts = 2;

// The controller type names whose keys live here.
inline bool isClassicKeyboardTypeName(const char* name) {
  return strcmp(name, "DC Keyboard") == 0 || strcmp(name, "FC Keyboard") == 0 ||
         strcmp(name, "GC Keyboard") == 0;
}

struct ClassicKeyboardKeys {
  uint8_t modifiers;
  uint8_t keys[6];
};

inline ClassicKeyboardKeys* classicKeyboardStorage() {
  static ClassicKeyboardKeys keys[kClassicKeyboardPorts] = {};
  return keys;
}

// Counts presses (a key or modifier that was not held before), per port, so
// the screensaver can wake on typing the way it wakes on a button press.
inline uint8_t* classicKeyboardPressSequenceStorage() {
  static uint8_t sequence[kClassicKeyboardPorts] = {};
  return sequence;
}

inline uint8_t classicKeyboardPressSequence(uint8_t port) {
  return port < kClassicKeyboardPorts ? classicKeyboardPressSequenceStorage()[port] : 0;
}

inline bool classicKeyboardKeyHeld(const ClassicKeyboardKeys& keys, uint8_t key) {
  for (uint8_t i = 0; i < sizeof(keys.keys); ++i) {
    if (keys.keys[i] == key) return true;
  }
  return false;
}

// The last characters typed on each port, for Home's typed-text line beside a
// mouse or pad (owner, 2026-11-28). A small ring, newest last; Backspace
// removes the newest. Only keys with a character or a short glyph go in.
constexpr uint8_t kClassicKeyboardTextChars = 16;
constexpr uint8_t kClassicKeyboardShiftBits = 0x22;  // Left and Right Shift

struct ClassicKeyboardText {
  char chars[kClassicKeyboardTextChars];
  uint8_t length;    // 0..kClassicKeyboardTextChars, newest at chars[length-1]
  uint8_t sequence;  // changes with every edit, so Home redraws only then
};

inline ClassicKeyboardText* classicKeyboardTextStorage() {
  static ClassicKeyboardText text[kClassicKeyboardPorts] = {};
  return text;
}

inline const ClassicKeyboardText& classicKeyboardText(uint8_t port) {
  static const ClassicKeyboardText none = {};
  return port < kClassicKeyboardPorts ? classicKeyboardTextStorage()[port] : none;
}

// The character a key types on a US layout, a glyph for Enter and the arrows,
// '\b' for Backspace, or 0 for a key with nothing to show.
inline char classicKeyboardKeyChar(uint8_t usage, bool shift) {
  if (usage >= 0x04 && usage <= 0x1D) return static_cast<char>((shift ? 'A' : 'a') + (usage - 0x04));
  if (usage >= 0x1E && usage <= 0x27) {
    static const char kDigits[] = "1234567890";
    static const char kShifted[] = "!@#$%^&*()";
    return (shift ? kShifted : kDigits)[usage - 0x1E];
  }
  switch (usage) {
    case 0x28: return '|';   // Enter
    case 0x2A: return '\b';  // Backspace
    case 0x2B:
    case 0x2C: return ' ';   // Tab, Space
    case 0x2D: return shift ? '_' : '-';
    case 0x2E: return shift ? '+' : '=';
    case 0x2F: return shift ? '{' : '[';
    case 0x30: return shift ? '}' : ']';
    case 0x31: return shift ? '|' : '\\';
    case 0x33: return shift ? ':' : ';';
    case 0x34: return shift ? '"' : '\'';
    case 0x35: return shift ? '~' : '`';
    case 0x36: return shift ? '<' : ',';
    case 0x37: return shift ? '>' : '.';
    case 0x38: return shift ? '?' : '/';
    case 0x4F: return '>';   // Right arrow
    case 0x50: return '<';   // Left arrow
    case 0x51: return 'v';   // Down arrow
    case 0x52: return '^';   // Up arrow
    default: return 0;
  }
}

inline void appendClassicKeyboardText(uint8_t port, uint8_t usage, bool shift) {
  if (port >= kClassicKeyboardPorts) return;
  const char c = classicKeyboardKeyChar(usage, shift);
  if (c == 0) return;
  ClassicKeyboardText& text = classicKeyboardTextStorage()[port];
  if (c == '\b') {
    if (text.length == 0) return;
    --text.length;
  } else {
    if (text.length == kClassicKeyboardTextChars) {
      memmove(text.chars, text.chars + 1, kClassicKeyboardTextChars - 1);
      --text.length;
    }
    text.chars[text.length++] = c;
  }
  ++text.sequence;
}

inline void clearClassicKeyboardText(uint8_t port) {
  if (port >= kClassicKeyboardPorts) return;
  ClassicKeyboardText& text = classicKeyboardTextStorage()[port];
  text.length = 0;
  ++text.sequence;
}

// Stores a port's keys and returns true when they changed, so the input
// module can ask for a report only then. Each newly pressed key is typed into
// the port's text line.
inline bool setClassicKeyboardKeys(uint8_t port, uint8_t modifiers, const uint8_t* keys) {
  if (port >= kClassicKeyboardPorts) return false;
  ClassicKeyboardKeys next = {};
  next.modifiers = modifiers;
  if (keys != nullptr) memcpy(next.keys, keys, sizeof(next.keys));
  ClassicKeyboardKeys& current = classicKeyboardStorage()[port];
  if (memcmp(&current, &next, sizeof(next)) == 0) return false;
  bool pressed = (next.modifiers & ~current.modifiers) != 0;
  const bool shift = (next.modifiers & kClassicKeyboardShiftBits) != 0;
  for (uint8_t i = 0; i < sizeof(next.keys); ++i) {
    if (next.keys[i] != 0 && !classicKeyboardKeyHeld(current, next.keys[i])) {
      pressed = true;
      appendClassicKeyboardText(port, next.keys[i], shift);
    }
  }
  if (pressed) ++classicKeyboardPressSequenceStorage()[port];
  current = next;
  return true;
}

inline bool clearClassicKeyboardKeys(uint8_t port) {
  return setClassicKeyboardKeys(port, 0, nullptr);
}

inline const ClassicKeyboardKeys& classicKeyboardKeys(uint8_t port) {
  static const ClassicKeyboardKeys none = {};
  return port < kClassicKeyboardPorts ? classicKeyboardStorage()[port] : none;
}

}  // extern "C++"
