#pragma once

// Cached physical presence check. OLED-capable builds probe address 0x3C once;
// headless builds always return false.
bool displayRuntimeAvailable();

#include "../product_config.h"
#include "../firmware_platform_config.h"

#include "cooperative_oled.h"

#ifdef USE_I2C_DISPLAY
  #include <Wire.h>
  #include <SSD1306Ascii/SSD1306Ascii.h>
  #include <SSD1306Ascii/SSD1306AsciiWire.h>
  #include <U8g2lib.h>

  #define I2C_ADDRESS 0x3C
  #if ADAPT_OLED_I2C1
  #define ADAPT_DISPLAY_WIRE Wire1
  #else
  #define ADAPT_DISPLAY_WIRE Wire
  #endif

  #if ADAPT_POLICY_COOPERATIVE_OLED
  extern CooperativeOledAscii display;
  extern CooperativeOledU8g2 u8g2;
  #else
  extern SSD1306AsciiWire display;
  extern U8G2_SSD1306_128X64_NONAME_F_HW_I2C u8g2;
  #endif

  static inline void beginDisplayWire() {
    if (cooperativeOledActive()) return;
    ADAPT_DISPLAY_WIRE.setSDA(OLED_I2C_SDA);
    ADAPT_DISPLAY_WIRE.setSCL(OLED_I2C_SCL);
    ADAPT_DISPLAY_WIRE.setClock(400000L);
    ADAPT_DISPLAY_WIRE.setTimeout(2, false);
    ADAPT_DISPLAY_WIRE.begin();
  }

  static inline void endDisplayWire() {
    if (!cooperativeOledActive()) ADAPT_DISPLAY_WIRE.end();
  }

  static inline void restoreOledPanelOrientation() {
    u8g2.setDisplayRotation(U8G2_R0);
    #if ADAPT_OLED_FLIPPED
    // Physical 180 degree mount. Both libraries use the same SEG/COM order.
    u8g2.setFlipMode(1);
    display.displayRemap(true);
    #else
    u8g2.setFlipMode(0);
    display.displayRemap(false);
    #endif
    #if INCLUDE_SCROLLING
    display.setStartLine(0);
    #endif
  }
#else
  // Headless builds have no display bus to claim; shared menu code (the setup
  // tour's button handling) still brackets its display work with these.
  static inline void beginDisplayWire() {}
  static inline void endDisplayWire() {}
#endif
