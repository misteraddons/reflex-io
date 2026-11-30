#pragma once

#include <cstdint>
#include "../core/classic_keyboard_state.h"
#include "oled_pixel_surface.h"

// Home for a native keyboard (the Dreamcast keyboard), owner 2026-11-28:
//  - alone on Home, or beside mice only: a small QWERTY keyboard whose held
//    keys, modifiers included, fill in (panel(), OLED pages 3-7, full width),
//    with a wide space bar centered on the bottom row and a tall inverted-L
//    Enter (owner); a mouse gets no picture;
//  - beside a pad: the keyboard's half shows Shift/Ctrl/Alt markers and the
//    last characters typed, newest at the right (textHalf()).
// The key table is const, so it stays in flash.
namespace keyboard_home {

constexpr uint8_t kFirstPage = 3;
constexpr uint8_t kLastPage = 7;
constexpr uint8_t kRows = kLastPage - kFirstPage + 1;
// Modifier keys use their HID usages, 0xE0 + bit; a modifier key lights for
// either side (Left Shift or Right Shift).
constexpr uint8_t kCtrl = 0xE0, kShift = 0xE1, kAlt = 0xE2;
constexpr uint8_t kSpace = 0x2C;

// Most keys are one box. Enter is two pieces that join across the page
// boundary: the top on the Q row, open below where the bottom piece, on the
// A row and kEnterStep pixels narrower on the left, continues it.
enum : uint8_t { kShapeKey = 0, kShapeEnterTop = 1, kShapeEnterBottom = 2 };
constexpr uint8_t kEnterStep = 4;

struct Key {
  uint8_t usage;
  uint8_t x;
  uint8_t row;   // 0..kRows-1, OLED page kFirstPage + row
  uint8_t width;
  uint8_t shape = kShapeKey;
};

// Five rows of 8-pixel keys on a 10-pixel pitch, staggered like a real
// keyboard by the width of each row's first key. The space bar is centered
// on the panel (x + width / 2 = 64), under the arrows' left edge.
constexpr Key kKeys[] = {
  // Esc 1 2 3 4 5 6 7 8 9 0 Backspace
  {0x29, 1, 0, 8}, {0x1E, 11, 0, 8}, {0x1F, 21, 0, 8}, {0x20, 31, 0, 8}, {0x21, 41, 0, 8},
  {0x22, 51, 0, 8}, {0x23, 61, 0, 8}, {0x24, 71, 0, 8}, {0x25, 81, 0, 8}, {0x26, 91, 0, 8},
  {0x27, 101, 0, 8}, {0x2A, 111, 0, 16},
  // Tab Q W E R T Y U I O P, Enter's top
  {0x2B, 1, 1, 10}, {0x14, 13, 1, 8}, {0x1A, 23, 1, 8}, {0x08, 33, 1, 8}, {0x15, 43, 1, 8},
  {0x17, 53, 1, 8}, {0x1C, 63, 1, 8}, {0x18, 73, 1, 8}, {0x0C, 83, 1, 8}, {0x12, 93, 1, 8},
  {0x13, 103, 1, 8}, {0x28, 113, 1, 14, kShapeEnterTop},
  // Caps A S D F G H J K L Semicolon, Enter's bottom
  {0x39, 1, 2, 14}, {0x04, 17, 2, 8}, {0x16, 27, 2, 8}, {0x07, 37, 2, 8}, {0x09, 47, 2, 8},
  {0x0A, 57, 2, 8}, {0x0B, 67, 2, 8}, {0x0D, 77, 2, 8}, {0x0E, 87, 2, 8}, {0x0F, 97, 2, 8},
  {0x33, 107, 2, 8}, {0x28, 113 + kEnterStep, 2, 14 - kEnterStep, kShapeEnterBottom},
  // Shift Z X C V B N M Comma Up
  {kShift, 1, 3, 18}, {0x1D, 21, 3, 8}, {0x1B, 31, 3, 8}, {0x06, 41, 3, 8}, {0x19, 51, 3, 8},
  {0x05, 61, 3, 8}, {0x11, 71, 3, 8}, {0x10, 81, 3, 8}, {0x36, 91, 3, 8}, {0x52, 109, 3, 8},
  // Ctrl Alt Space Left Down Right
  {kCtrl, 1, 4, 14}, {kAlt, 17, 4, 16}, {kSpace, 35, 4, 58},
  {0x50, 99, 4, 8}, {0x51, 109, 4, 8}, {0x4F, 119, 4, 8},
};

inline bool keyHeld(const ClassicKeyboardKeys& held, uint8_t usage) {
  if (usage >= 0xE0) {
    const uint8_t bit = static_cast<uint8_t>(usage - 0xE0);
    return (held.modifiers & ((1u << bit) | (1u << (bit + 4)))) != 0;
  }
  return classicKeyboardKeyHeld(held, usage);
}

// One column of a key: a 6-pixel outline (bits 1-6), filled while held.
// Enter's top runs on to bit 7 and its bottom from bit 0 where they join.
inline uint8_t keyColumn(const Key& key, uint8_t col, bool held) {
  const bool right = col + 1 == key.width;
  if (key.shape == kShapeEnterTop && col >= kEnterStep) {
    if (held || right) return 0xFE;
    return col == kEnterStep ? 0xC2 : 0x02;  // the inner corner turns down
  }
  if (key.shape == kShapeEnterBottom) {
    return (held || col == 0 || right) ? 0x7F : 0x40;
  }
  if (col == 0 || right) return 0x7E;
  return held ? 0x7E : 0x42;
}

template <typename Display>
void panel(Display& display, const ClassicKeyboardKeys& held,
           const ClassicKeyboardKeys& previous, bool force) {
  if (force) {
#if !defined(ARDUINO) || defined(PRODUCT_CLASSIC2USB)
    if (oled_pixel::homeSurface() && oled_pixel::homeSurface()->active) {
      oled_pixel::Origin clearOrigin(0, 25, 63);
      display.clear(0, 127, kFirstPage, 7);
    } else
#endif
    display.clear(0, 127, kFirstPage, 7);
  }
  for (const Key& key : kKeys) {
    const bool on = keyHeld(held, key.usage);
    if (!force && on == keyHeld(previous, key.usage)) continue;
    display.setCursor(key.x, kFirstPage + key.row);
    for (uint8_t col = 0; col < key.width; ++col) {
      display.ssd1306WriteRamBuf(keyColumn(key, col, on));
    }
  }
}

// The typed-text half: markers on page 4, the newest characters that fit on
// page 6, right-aligned. width is the half's width in pixels.
template <typename Display>
void textHalf(Display& display, uint8_t col, uint8_t width,
              const ClassicKeyboardKeys& held, const ClassicKeyboardText& text) {
  constexpr uint8_t kCharPixels = 6;
  const uint8_t fit = static_cast<uint8_t>(width / kCharPixels);
  display.clear(col, static_cast<uint8_t>(col + width - 1), 3, 7);
  struct Marker { uint8_t mask; const char* label; };
  static constexpr Marker kMarkers[] = {{0x22, "Sh"}, {0x11, "Ct"}, {0x44, "Al"}};
  uint8_t x = col;
  for (const Marker& marker : kMarkers) {
    const bool on = (held.modifiers & marker.mask) != 0;
    display.setInvertMode(on);
    display.setCursor(x, 4);
    display.print(marker.label);
    display.setInvertMode(false);
    x = static_cast<uint8_t>(x + 3 * kCharPixels);
  }
  const uint8_t shown = text.length < fit ? text.length : fit;
  char line[kClassicKeyboardTextChars + 1];
  for (uint8_t i = 0; i < shown; ++i) line[i] = text.chars[text.length - shown + i];
  line[shown] = '\0';
  display.setCursor(static_cast<uint8_t>(col + width - shown * kCharPixels), 6);
  display.print(line);
}

}  // namespace keyboard_home
