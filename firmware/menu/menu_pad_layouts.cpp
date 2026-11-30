#include "../product_config.h"

#include "menu_pad_layouts.h"
#include "menu_pad_layouts_internal.h"

#include "../platform/display_runtime_state.h"
#include "menu_home_pad_geometry.h"
#ifdef USE_I2C_DISPLAY
#include "../src/SSD1306Ascii/fonts/ReflexPad5x7.h"
#endif

namespace {

bool isDirectionalPadGlyph(const PadButton& button, char onChar, char offChar) {
  return button.on == onChar && button.off == offChar;
}

struct DpadMasks {
  uint32_t up = 0, down = 0, left = 0, right = 0;
  bool complete() const { return up && down && left && right; }
};

DpadMasks dpadMasksAt(const PadButton* layout, uint8_t count, int centerCol, int centerRow) {
  DpadMasks masks;
  for (uint8_t i = 0; i < count; ++i) {
    const auto& button = layout[i];
    if (button.col == centerCol) {
      if (button.row == centerRow - 1 && isDirectionalPadGlyph(button, PAD_UP_ON, PAD_UP_OFF))
        masks.up |= button.mask;
      if (button.row == centerRow + 1 && isDirectionalPadGlyph(button, PAD_DOWN_ON, PAD_DOWN_OFF))
        masks.down |= button.mask;
    } else if (button.row == centerRow) {
      if (button.col == centerCol - 6 && isDirectionalPadGlyph(button, PAD_LEFT_ON, PAD_LEFT_OFF))
        masks.left |= button.mask;
      if (button.col == centerCol + 6 && isDirectionalPadGlyph(button, PAD_RIGHT_ON, PAD_RIGHT_OFF))
        masks.right |= button.mask;
    }
  }
  return masks;
}

#if defined(ADAPT_BRIDGE_CLASSIC_TO_USB)
pad_dpad_graphics::Style dpadStyle(const PadButton* layout) {
  using namespace menu_pad_layouts_internal;
  if (layout == padLayoutSaturn || layout == padLayoutSaturn3D
#ifdef ENABLE_INPUT_MEGADRIVE
      || layout == padLayoutGenesis3 || layout == padLayoutGenesis6
#endif
  ) return pad_dpad_graphics::Style::SegaGate;
  return pad_dpad_graphics::Style::Cross;
}
#endif

}  // namespace

bool isGameCubePadLayout(const PadButton* layout) {
  return layout == menu_pad_layouts_internal::padLayoutGC;
}

bool homeDpadOwnsGlyph(const PadButton* layout, uint8_t count, const PadButton& button) {
#if defined(ADAPT_BRIDGE_CLASSIC_TO_USB)
  const auto* surface = oled_pixel::homeSurface();
  if (!surface || !surface->active || layout == menu_pad_layouts_internal::padLayoutDancePad) return false;
  int centerCol = button.col, centerRow = button.row;
  switch (button.on) {
    case PAD_UP_ON: ++centerRow; break;
    case PAD_DOWN_ON: --centerRow; break;
    case PAD_LEFT_ON: centerCol += 6; break;
    case PAD_RIGHT_ON: centerCol -= 6; break;
    default: return false;
  }
  return button.off == button.on + 1 && dpadMasksAt(layout, count, centerCol, centerRow).complete();
#else
  (void)layout;
  (void)count;
  (void)button;
  return false;
#endif
}

void drawDpadCentersForLayout(const PadButton* layout, uint8_t count, uint8_t colOffset, uint8_t rowOffset) {
  drawDpadCentersForLayoutState(layout, count, 0, colOffset, rowOffset);
}

void drawDpadCentersForLayoutState(const PadButton* layout, uint8_t count,
                                  uint32_t state, uint8_t colOffset, uint8_t rowOffset,
                                  const pad_dpad_graphics::Stick* stick) {
#if !defined(USE_I2C_DISPLAY) || !defined(ADAPT_BRIDGE_CLASSIC_TO_USB)
  (void)stick;
#endif
#ifndef USE_I2C_DISPLAY
  (void)layout;
  (void)count;
  (void)state;
  (void)colOffset;
  (void)rowOffset;
  return;
#else
  if (!layout) return;
#if !defined(ARDUINO) || defined(PRODUCT_CLASSIC2USB)
  if (layout==menu_pad_layouts_internal::padLayoutDancePad) return;
  colOffset=classic_pad_art::column(layout,colOffset);
  colOffset+=classic_pad_art::directionShift(layout);
  // Pixel buttons and analog gauges need not select the pad font themselves.
  // Incremental center repair must not inherit System5x7 from an axis label.
  display.setFont(ReflexPad5x7);
#endif
  home_pad_geometry::Origin origin(layout, count, ReflexPad5x7, true);

  for (uint8_t i = 0; i < count; ++i) {
    if (!isDirectionalPadGlyph(layout[i], PAD_UP_ON, PAD_UP_OFF)) continue;

    const uint8_t centerRow = layout[i].row + 1;
    const uint8_t centerCol = layout[i].col;
    const auto masks = dpadMasksAt(layout, count, centerCol, centerRow);
    if (!masks.complete()) continue;

#if defined(ADAPT_BRIDGE_CLASSIC_TO_USB)
    if (auto* surface = oled_pixel::homeSurface(); surface && surface->active) {
      int left = int(centerCol) + colOffset - 8;
#if ADAPT_POLICY_MIXED_RETRO_INPUT && defined(ENABLE_INPUT_PSX)
      if (layout == menu_pad_layouts_internal::padLayoutPSXJogcon && inputMixedModeActive()) {
        left = home_pad_geometry::mixedJogconControlLeft(colOffset);
      }
#endif
      // N64's side-by-side analog bars own the first 54 columns.
      if (layout == menu_pad_layouts_internal::padLayoutN64 && colOffset == 54) left = colOffset;
#ifdef ENABLE_INPUT_JAGUAR
      if (layout == menu_pad_layouts_internal::padLayoutJaguar) --left;
#endif
      const auto style = dpadStyle(layout);
      if (style == pad_dpad_graphics::Style::SegaGate) {
        using namespace menu_pad_layouts_internal;
        if (layout == padLayoutSaturn || layout == padLayoutSaturn3D) ++left;
        // Keep the one-pixel shift even when the gate starts at the screen edge.
        if (left < 1) left = 1;
      }
      pad_dpad_graphics::drawPixels(*surface, left,
                                    (layout[i].row + rowOffset) * 8 + surface->offset + 1,
                                    style, state & masks.up, state & masks.down,
                                    state & masks.left, state & masks.right,
                                    ((masks.up | masks.down | masks.left | masks.right) ==
                                     (GPAD_UP | GPAD_DOWN | GPAD_LEFT | GPAD_RIGHT)) ? stick : nullptr);
      continue;
    }
#endif
    pad_dpad_graphics::drawCenter(display, centerCol + colOffset, centerRow + rowOffset,
                                  (state & masks.left) != 0, (state & masks.right) != 0);
  }
#endif
}
