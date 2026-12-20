#pragma once

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../input/jvs/jvs_driving_values.h"

namespace jvs_driving_home {

using jvs_driving::Values;
using jvs_driving::read;

struct StickValues {
  int16_t x = 0;
  int16_t y = 0;
  bool learned = false;
};

inline bool readStick(const JvsAnalogConfig& config, const char* boardId,
                      uint8_t channels, uint8_t bits, const uint16_t* samples,
                      StickValues& values) {
  if (jvsAnalogLayout(config) != JvsAnalogLayout::Joystick ||
      !jvsAnalogConfigMatchesBoard(config, boardId, channels, bits)) {
    return false;
  }
  uint8_t found = 0;
  values = {};
  values.learned = true;
  for (uint8_t channel = 0;
       channel < channels && channel < JVS_ANALOG_CONFIG_CHANNELS; ++channel) {
    const auto target = static_cast<JvsAnalogTarget>(config.target[channel]);
    if (target != JVS_ANALOG_TARGET_LX && target != JVS_ANALOG_TARGET_LY) continue;
    found |= static_cast<uint8_t>(1u << target);
    const bool calibrated = jvsAnalogChannelCalibrationUsable(
        config, channel, jvsAnalogMinimumTravel(bits));
    values.learned = values.learned && calibrated;
    const int16_t axis = jvsAnalogMapBipolar(
        samples[channel], calibrated ? config.minimum[channel] : 0,
        calibrated ? config.center[channel] : 0,
        calibrated ? config.maximum[channel] : 0,
        (config.invert_mask & (1u << channel)) != 0);
    if (target == JVS_ANALOG_TARGET_LX) values.x = axis;
    else values.y = axis;
  }
  return found == ((1u << JVS_ANALOG_TARGET_LX) | (1u << JVS_ANALOG_TARGET_LY));
}

inline int steeringPercent(int16_t steering) {
  return int32_t(steering) * 100 / (steering < 0 ? 32768 : 32767);
}

inline uint8_t steeringAngle(int16_t steering) {
  return (uint32_t(int32_t(steering) + 32768) * 16u + 32767u) / 65535u;
}

inline uint8_t pedalFill(uint8_t value) {
  return (uint16_t(value) * 26u + 127u) / 255u;
}

inline bool samePixels(const Values& a, const Values& b) {
  return a.learned == b.learned &&
         steeringPercent(a.steering) == steeringPercent(b.steering) &&
         steeringAngle(a.steering) == steeringAngle(b.steering) &&
         pedalFill(a.brake) == pedalFill(b.brake) &&
         pedalFill(a.gas) == pedalFill(b.gas);
}

constexpr uint8_t kStickDotReach = 6;
// A square gate puts the dot on a diagonal, and it must stay inside the ring.
static_assert(8 * (kStickDotReach + 2) * (kStickDotReach + 2) <= 25 * 25,
              "The stick dot would cross its ring");

// 0 is full left or up, kStickDotReach * 2 full right or down.
inline uint8_t stickDot(int16_t axis) {
  return (uint32_t(int32_t(axis) + 32768) * (kStickDotReach * 2u) + 32767u) / 65535u;
}

inline bool samePixels(const StickValues& a, const StickValues& b) {
  return a.learned == b.learned && stickDot(a.x) == stickDot(b.x) &&
         stickDot(a.y) == stickDot(b.y);
}

inline bool wheelPixel(int x, int y, uint8_t angle) {
  static const int8_t cosine[17] =
      {0,6,12,18,23,27,30,31,32,31,30,27,23,18,12,6,0};
  static const int8_t sine[17] =
      {-32,-31,-30,-27,-23,-18,-12,-6,0,6,12,18,23,27,30,31,32};
  x -= 15;
  y -= 16;
  const int radius = 4 * (x * x + y * y);
  if (radius > 29 * 29) return false;
  if (radius >= 25 * 25) return true;
  if (radius <= 9 * 9) return radius >= 5 * 5 || radius <= 4;
  const int u = x * cosine[angle] + y * sine[angle];
  const int v = -x * sine[angle] + y * cosine[angle];
  const int au = u < 0 ? -u : u;
  const int av = v < 0 ? -v : v;
  return (av <= 32 && au >= 96) || (au <= 32 && v >= 96);
}

// The gate, a tick at its center and a 5 x 5 dot for the stick.
inline bool stickPixel(int x, int y, uint8_t dotX, uint8_t dotY) {
  x -= 15;
  y -= 16;
  const int radius = 4 * (x * x + y * y);
  if (radius > 29 * 29) return false;
  if (radius >= 25 * 25) return true;
  const int dx = x - (int(dotX) - kStickDotReach);
  const int dy = y - (int(dotY) - kStickDotReach);
  if (dx >= -2 && dx <= 2 && dy >= -2 && dy <= 2) return true;
  return (x == 0 && y >= -1 && y <= 1) || (y == 0 && x >= -1 && x <= 1);
}

inline bool pedalPixel(int x, int y, uint8_t fill) {
  if (x < 0 || x >= 10 || y < 3 || y >= 31) return false;
  return x == 0 || x == 9 || y == 3 || y == 30 || y >= 30 - fill;
}

inline bool textPixel(const uint8_t* font, const char* text, int x, int y) {
  if (x < 0 || y < 0 || y >= 7) return false;
  const unsigned character = unsigned(x) / 6;
  if (character >= strlen(text) || x % 6 == 5) return false;
  const uint8_t glyph = static_cast<uint8_t>(text[character]);
  if (glyph < font[4] || glyph >= unsigned(font[4]) + font[5]) return false;
  return (font[6 + (glyph - font[4]) * 5 + x % 6] & (1u << y)) != 0;
}

// Only the left 64 columns of Home's bottom five pages belong to this panel.
// Compose each byte once so wheel motion cannot erase the pedals or P1 buttons.
template<class Display>
void draw(Display& display, const Values& values, const uint8_t* font) {
  char steering[8] = {};
  if (values.learned) {
    snprintf(steering, sizeof(steering), "%d", steeringPercent(values.steering));
  } else {
    snprintf(steering, sizeof(steering), "Learn");
  }
  const int textLeft = (32 - int(strlen(steering)) * 6 + 1) / 2;
  const uint8_t angle = steeringAngle(values.steering);
  const uint8_t brake = pedalFill(values.brake);
  const uint8_t gas = pedalFill(values.gas);
  for (uint8_t page = 0; page < 5; ++page) {
    display.setCursor(0, page + 3);
    for (uint8_t x = 0; x < 64; ++x) {
      uint8_t column = 0;
      for (uint8_t bit = 0; bit < 8; ++bit) {
        const int y = page * 8 + bit;
        const bool ink =
            (x < 32 && y < 32 && wheelPixel(x, y, angle)) ||
            pedalPixel(int(x) - 36, y, brake) ||
            pedalPixel(int(x) - 52, y, gas) ||
            textPixel(font, steering, int(x) - textLeft, y - 33) ||
            textPixel(font, "B", int(x) - 39, y - 33) ||
            textPixel(font, "G", int(x) - 55, y - 33);
        if (ink) column |= static_cast<uint8_t>(1u << bit);
      }
      display.ssd1306WriteRamBuf(column);
    }
  }
}

// Fills the same 64 columns as the wheel view, with the gate in their middle.
template<class Display>
void drawStick(Display& display, const StickValues& values, const uint8_t* font) {
  const char* label = values.learned ? "Stick" : "Learn";
  const int textLeft = (64 - int(strlen(label)) * 6 + 1) / 2;
  const uint8_t dotX = stickDot(values.x);
  const uint8_t dotY = stickDot(values.y);
  for (uint8_t page = 0; page < 5; ++page) {
    display.setCursor(0, page + 3);
    for (uint8_t x = 0; x < 64; ++x) {
      uint8_t column = 0;
      for (uint8_t bit = 0; bit < 8; ++bit) {
        const int y = page * 8 + bit;
        const bool ink = (y < 32 && stickPixel(int(x) - 16, y, dotX, dotY)) ||
                         textPixel(font, label, int(x) - textLeft, y - 33);
        if (ink) column |= static_cast<uint8_t>(1u << bit);
      }
      display.ssd1306WriteRamBuf(column);
    }
  }
}

}  // namespace jvs_driving_home
