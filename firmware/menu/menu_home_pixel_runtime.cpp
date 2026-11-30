#include "menu_home_pixel_runtime.h"
#include "../platform/display_runtime_state.h"
#include "menu_runtime_state.h"
#include "menu_start_shortcuts.h"

#if defined(PRODUCT_CLASSIC2USB) && defined(USE_I2C_DISPLAY)
namespace {
oled_pixel::Surface surface;

#if ADAPT_POLICY_FIXED_HOTKEY_ASSIGNMENTS
constexpr uint8_t kBoxWidth = 58;
constexpr uint8_t kBoxTop = 27, kBoxBottom = 53;
constexpr uint8_t kBoxFirstPage = kBoxTop / 8, kBoxLastPage = kBoxBottom / 8;
constexpr uint8_t kNoPad = 128;
uint8_t padLeft[2];
uint8_t lastLeft = kNoPad;
start_shortcuts::Activity lastActivity;

uint8_t centerBoxText(uint8_t left, size_t width) {
  return left + (kBoxWidth - width) / 2;
}

void drawBoxText(uint8_t left, uint8_t y, const char* text, size_t length) {
  const oled_pixel::Origin origin(y % 8, kBoxTop + 1, kBoxBottom - 1);
  display.setCursor(centerBoxText(left, length * 6 - 1), y / 8);
  for (size_t i = 0; i < length; ++i) display.print(text[i]);
}

void drawStartShortcutBox(uint8_t left, const start_shortcuts::Activity& activity,
                          const char* label) {
  using start_shortcuts::Gesture;
  for (uint8_t page = kBoxFirstPage; page <= kBoxLastPage; ++page) {
    const uint8_t mask =
        (page == kBoxFirstPage ? 0xFF << (kBoxTop % 8) : 0xFF) &
        (page == kBoxLastPage ? (1u << (kBoxBottom % 8 + 1)) - 1 : 0xFF);
    const uint8_t edge =
        (page == kBoxFirstPage ? 1u << (kBoxTop % 8) : 0) |
        (page == kBoxLastPage ? 1u << (kBoxBottom % 8) : 0);
    for (uint8_t x = 0; x < kBoxWidth; ++x) {
      auto& pixel = surface.pixels[page * 128 + left + x];
      pixel = (pixel & ~mask) | (x == 0 || x == kBoxWidth - 1 ? mask : edge);
    }
  }
  display.setFont(System5x7);
  display.set1X();
  display.setInvertMode(false);
  const size_t length = strlen(label);
  // Nine characters fit. Break longer two-word labels between words.
  const char* split = length > 9 ? strchr(label, ' ') : nullptr;
  const uint8_t gestureY = split ? 29 : 32;
  if (activity.gesture == Gesture::Hold) {
    const uint16_t holdMs = start_shortcuts::holdMs();
    char text[] = "Hold 0.0s";
    text[5] += holdMs / 1000;
    text[7] += holdMs % 1000 / 100;
    drawBoxText(left, gestureY, text, sizeof(text) - 1);
  } else {
    const oled_pixel::Origin origin(gestureY % 8, kBoxTop + 1, kBoxBottom - 1);
    const uint8_t col = centerBoxText(left, 6 * 6 + 5);
    display.setCursor(col, gestureY / 8);
    display.print("Start+");
    drawStartShortcutArrow(activity.gesture, col + 6 * 6, gestureY / 8);
  }
  if (split) {
    drawBoxText(left, 37, label, split - label);
    drawBoxText(left, 45, split + 1, strlen(split + 1));
  } else {
    drawBoxText(left, 42, label, length);
  }
}

void refreshBox(uint8_t left) {
  const uint8_t right = left + kBoxWidth - 1;
  for (uint8_t page = kBoxFirstPage; page <= kBoxLastPage; ++page) {
    if (left < surface.first[page]) surface.first[page] = left;
    if (right > surface.last[page]) surface.last[page] = right;
  }
}

bool boxHasDirtyPixels(uint8_t left) {
  for (uint8_t page = kBoxFirstPage; page <= kBoxLastPage; ++page) {
    if (surface.first[page] < left + kBoxWidth && surface.last[page] >= left) return true;
  }
  return false;
}

// The surface holds the current pad pixels. Composite the box only for the
// transfer so live updates on either pad survive until the box is dismissed.
void endHomeWithToast() {
  start_shortcuts::Activity activity;
  uint8_t left = kNoPad;
  const char* label = nullptr;
  if (start_shortcuts::recentActivity(activity) &&
      activity.port < sizeof(padLeft) && padLeft[activity.port] != kNoPad) {
    label = start_shortcuts::actionLabel(activity.gesture, activity.action, activity.output);
    if (label) left = padLeft[activity.port];
  }
  if (lastLeft != kNoPad && lastLeft != left) refreshBox(lastLeft);
  const bool changed = left != lastLeft || activity.at != lastActivity.at ||
      activity.port != lastActivity.port || activity.output != lastActivity.output ||
      activity.gesture != lastActivity.gesture || activity.action != lastActivity.action;
  lastLeft = left;
  if (!label || (!changed && !boxHasDirtyPixels(left))) {
    surface.end(display);
    return;
  }
  uint8_t padPixels[kBoxLastPage - kBoxFirstPage + 1][kBoxWidth];
  for (uint8_t page = kBoxFirstPage; page <= kBoxLastPage; ++page) {
    memcpy(padPixels[page - kBoxFirstPage], surface.pixels + page * 128 + left, kBoxWidth);
  }
  drawStartShortcutBox(left, activity, label);
  if (changed) refreshBox(left);
  surface.end(display);
  for (uint8_t page = kBoxFirstPage; page <= kBoxLastPage; ++page) {
    memcpy(surface.pixels + page * 128 + left, padPixels[page - kBoxFirstPage], kBoxWidth);
  }
  lastActivity = activity;
}
#endif
}
extern "C" bool reflex_oled_pixel_ram_write(uint8_t col, uint8_t row, uint8_t value) {
  return surface.write(col, row, value);
}
void beginHomePixelFrame(bool fullRefresh) {
  display.flush(); oled_pixel::sharedSurface() = &surface; surface.begin(fullRefresh);
  surface.buttonLabels = menu_home_button_labels != 0;
#if ADAPT_POLICY_FIXED_HOTKEY_ASSIGNMENTS
  memset(padLeft, kNoPad, sizeof(padLeft));
#endif
}
#if ADAPT_POLICY_FIXED_HOTKEY_ASSIGNMENTS
void noteHomeShortcutPad(uint8_t port, uint8_t column) {
  if (port >= sizeof(padLeft)) return;
  const uint8_t left = column + 3;
  padLeft[port] = left + kBoxWidth <= 128 ? left : 128 - kBoxWidth;
}
#endif
void endHomePixelFrame() {
  const uint8_t col = display.col(), row = display.row();
#if ADAPT_POLICY_FIXED_HOTKEY_ASSIGNMENTS
  endHomeWithToast();
#else
  surface.end(display);
#endif
  display.setCursor(col, row);
}
#else
void beginHomePixelFrame(bool) {}
void endHomePixelFrame() {}
#endif
