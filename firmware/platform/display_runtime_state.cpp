#include "display_runtime_state.h"
#include "u8g2_oled_mirror.h"

#ifdef USE_I2C_DISPLAY
#if ADAPT_POLICY_COOPERATIVE_OLED
CooperativeOledAscii display(Wire);
CooperativeOledU8g2 u8g2;
#else
SSD1306AsciiWire display(ADAPT_DISPLAY_WIRE);
U8G2_SSD1306_128X64_NONAME_F_HW_I2C u8g2(U8G2_R0, /* reset=*/ U8X8_PIN_NONE);
#endif
namespace {
#if !ADAPT_POLICY_COOPERATIVE_OLED
// The panel has no reset line, so U8g2's three reset waits of 100 ms only give
// its supply time to come up. Each start and end of the idle picture resets the
// panel again, and there the waits would hold up the main loop.
constexpr uint32_t kPanelPowerUpMs = 1000;

uint8_t u8g2GpioAndPowerUpDelay(u8x8_t* u8x8, uint8_t message, uint8_t argument, void* pointer) {
  if (message == U8X8_MSG_DELAY_MILLI &&
      (!ADAPT_POLICY_OLED_RESET_WAITS || millis() >= kPanelPowerUpMs)) {
    return 1;
  }
  return u8x8_gpio_and_delay_arduino(u8x8, message, argument, pointer);
}
#endif
// Defined after u8g2 in this file, so it runs after u8g2's constructor.
struct U8g2OledMirrorInstall {
  U8g2OledMirrorInstall() {
#if ADAPT_OLED_I2C1
#ifndef U8X8_HAVE_2ND_HW_I2C
#error "The display requires U8g2 support for Wire1"
#endif
    u8g2.getU8x8()->byte_cb = u8x8_byte_arduino_2nd_hw_i2c;
#endif
    installU8g2OledMirror(u8g2.getU8x8());
#if !ADAPT_POLICY_COOPERATIVE_OLED
    u8g2.getU8x8()->gpio_and_delay_cb = u8g2GpioAndPowerUpDelay;
#endif
  }
} u8g2OledMirrorInstall;
}  // namespace
#else
// Some dormant menu handlers retain a reference to the legacy display object
// even in a headless product. Provide construction-only storage; all display
// initialization and I2C access remain gated by USE_I2C_DISPLAY.
#include <Wire.h>
#include <SSD1306Ascii/SSD1306AsciiWire.h>
SSD1306AsciiWire display(Wire);
#endif

namespace {
bool displayPresenceChecked = false;
bool displayPresent = false;
}

bool displayRuntimeAvailable() {
#ifdef USE_I2C_DISPLAY
  if (!displayPresenceChecked) {
    beginDisplayWire();
    ADAPT_DISPLAY_WIRE.beginTransmission(I2C_ADDRESS);
    displayPresent = ADAPT_DISPLAY_WIRE.endTransmission() == 0;
    endDisplayWire();
    displayPresenceChecked = true;
  }
  return displayPresent;
#else
  return false;
#endif
}
