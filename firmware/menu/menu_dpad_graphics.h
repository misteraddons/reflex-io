#pragma once

#include <stdint.h>

#include "oled_pixel_surface.h"

// Shared direction and center tiles in the ReflexPad5x7 font.
#define PAD_UP_ON 34
#define PAD_UP_OFF 35
#define PAD_DOWN_ON 36
#define PAD_DOWN_OFF 37
#define PAD_LEFT_ON 38
#define PAD_LEFT_OFF 39
#define PAD_RIGHT_ON 40
#define PAD_RIGHT_OFF 41
#define PAD_DPAD_CENTER '*'

namespace pad_dpad_graphics {

struct Stick {
  int8_t x = 0, y = 0;
  bool visible = false;
};

#if defined(ADAPT_BRIDGE_CLASSIC_TO_USB)
constexpr int kSize = 21;
enum Direction : uint8_t { Up, Down, Left, Right, DirectionCount };
enum class Style : uint8_t { Cross, SegaGate };

struct GlyphColumn {
  uint32_t outline = 0;
  uint32_t arms[DirectionCount]{};
};

struct Glyph {
  GlyphColumn columns[kSize]{};
};

constexpr int absPixel(int n) { return n < 0 ? -n : n; }

constexpr bool insideRim(int x, int y) { return x * x + y * y <= 107; }

constexpr bool onRim(int x, int y) {
  return insideRim(x, y) &&
      (!insideRim(x - 1, y) || !insideRim(x + 1, y) ||
       !insideRim(x, y - 1) || !insideRim(x, y + 1));
}

constexpr bool insideCross(int x, int y, Style style) {
  if (absPixel(x) > 3 && absPixel(y) > 3) return false;
  if (style == Style::SegaGate) return insideRim(x, y);
  // All four ends have the same two beveled corners.
  return absPixel(x) <= 10 && absPixel(y) <= 10 &&
         !(absPixel(x) == 10 && absPixel(y) == 3) &&
         !(absPixel(y) == 10 && absPixel(x) == 3);
}

constexpr Glyph makeGlyph(Style style) {
  Glyph result{};
  for (int x = -10; x <= 10; ++x) {
    auto& column = result.columns[x + 10];
    for (int y = -10; y <= 10; ++y) {
      const uint32_t bit = 1u << (y + 10);
      const bool rim = style == Style::SegaGate && onRim(x, y);
      if (rim || absPixel(x) + absPixel(y) == 1) column.outline |= bit;
      if (!insideCross(x, y, style)) continue;
      if (!insideCross(x - 1, y, style) || !insideCross(x + 1, y, style) ||
          !insideCross(x, y - 1, style) || !insideCross(x, y + 1, style)) {
        column.outline |= bit;
      }
      if (y < -3) column.arms[Up] |= bit;
      if (y > 3) column.arms[Down] |= bit;
      if (x < -3) column.arms[Left] |= bit;
      if (x > 3) column.arms[Right] |= bit;
    }
  }
  return result;
}

constexpr auto kCross = makeGlyph(Style::Cross);
constexpr auto kSegaGate = makeGlyph(Style::SegaGate);

inline void drawPixels(oled_pixel::Surface& surface, int left, int top,
                       Style style, bool up, bool down, bool leftPressed, bool right,
                       const Stick* stick = nullptr) {
  if (surface.bottom - surface.top + 1 < kSize) return;
  if (left < 0) left = 0;
  if (left > 128 - kSize) left = 128 - kSize;
  if (top < surface.top) top = surface.top;
  if (top + kSize - 1 > surface.bottom) top = surface.bottom - kSize + 1;
  const auto& glyph = style == Style::SegaGate ? kSegaGate : kCross;
  const uint8_t firstPage = top / 8;
  const uint8_t lastPage = (top + kSize - 1) / 8;
  for (uint8_t x = 0; x < kSize; ++x) {
    const auto& column = glyph.columns[x];
    const auto& arms = column.arms;
    uint32_t owned = column.outline | arms[Up] | arms[Down] | arms[Left] | arms[Right];
    uint32_t ink = column.outline | (up ? arms[Up] : 0) | (down ? arms[Down] : 0) |
                   (leftPressed ? arms[Left] : 0) | (right ? arms[Right] : 0);
    if (stick) {
      if (stick->visible) ink = 0;
      const int dx = x - kSize / 2;
      for (int dy = -kSize / 2; dy <= kSize / 2; ++dy) {
        const bool rim = onRim(dx, dy);
        // Clear only the rim and the area covered by the moving thumb marker.
        if (!rim && dx * dx + dy * dy > 25) continue;
        const uint32_t pixel = 1u << (dy + kSize / 2);
        owned |= pixel;
        if (stick->visible &&
            (rim || absPixel(dx - stick->x) + absPixel(dy - stick->y) <= 1)) {
          ink |= pixel;
        }
      }
    }
    uint32_t mask = owned << (top % 8);
    uint32_t value = ink << (top % 8);
    for (uint8_t page = firstPage; page <= lastPage; ++page) {
      if (uint8_t(mask)) surface.blend(left + x, page, uint8_t(value), uint8_t(mask));
      mask >>= 8;
      value >>= 8;
    }
  }
}
#endif

// Caller selects ReflexPad5x7. Keep the connector columns pressed/released
// along with the side tiles, including incremental redraws after a release.
template <typename Display>
void drawCenter(Display& display, uint8_t centerCol, uint8_t centerRow,
                bool leftPressed, bool rightPressed) {
  display.setCursor(centerCol, centerRow);
  display.print(PAD_DPAD_CENTER);
  if (centerCol > 0) {
    display.setCursor(centerCol - 1, centerRow);
    display.ssd1306WriteRamBuf(leftPressed ? 0x7F : 0x41);
  }
  if (centerCol + 5 < 128) {
    display.setCursor(centerCol + 5, centerRow);
    display.ssd1306WriteRamBuf(rightPressed ? 0x7F : 0x41);
  }
}

// Same 6x8 tile geometry as the standard controller layouts (18x24 total).
template <typename Display>
void draw(Display& display, uint8_t leftCol, uint8_t topRow,
          bool up, bool down, bool left, bool right) {
#if defined(ADAPT_BRIDGE_CLASSIC_TO_USB)
  if (auto* surface = oled_pixel::homeSurface(); surface && surface->active) {
    drawPixels(*surface, int(leftCol) - 2, topRow * 8 + surface->offset + 1,
               Style::Cross, up, down, left, right);
    return;
  }
#endif
  display.setCursor(leftCol + 6, topRow);
  display.print(static_cast<char>(up ? PAD_UP_ON : PAD_UP_OFF));
  display.setCursor(leftCol + 6, topRow + 2);
  display.print(static_cast<char>(down ? PAD_DOWN_ON : PAD_DOWN_OFF));
  display.setCursor(leftCol, topRow + 1);
  display.print(static_cast<char>(left ? PAD_LEFT_ON : PAD_LEFT_OFF));
  display.setCursor(leftCol + 12, topRow + 1);
  display.print(static_cast<char>(right ? PAD_RIGHT_ON : PAD_RIGHT_OFF));
  drawCenter(display, leftCol + 6, topRow + 1, left, right);
}

} // namespace pad_dpad_graphics
