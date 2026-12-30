#pragma once

#include <limits.h>
#include <stdint.h>

struct SwitchProAxisCalib {
  uint16_t center;
  uint16_t min_span;
  uint16_t max_span;
};

struct SwitchProStickCalibration {
  SwitchProAxisCalib lx;
  SwitchProAxisCalib ly;
  SwitchProAxisCalib rx;
  SwitchProAxisCalib ry;
  bool left_read;  // lx and ly come from this pad, not from the nominal Pro range
};

namespace switch_pro_calib {

// Matches BlueRetro sw.c default (0x578 * 0.95) for official Switch Pro sticks
// whose 12-bit ADC travels roughly +/-1400 around 0x800 instead of +/-2048.
constexpr uint16_t kDefaultCenter = 2048;
constexpr uint16_t kDefaultSpan = 1330;
constexpr uint16_t kMinValidCenter = 1024;
constexpr uint16_t kMaxValidCenter = 3072;
constexpr uint16_t kMinValidSpan = 400;
constexpr uint16_t kMaxValidSpan = 2048;
constexpr uint32_t kPullbackPercent = 95;

inline uint16_t applyPullback(uint16_t span) {
  const uint32_t scaled = (static_cast<uint32_t>(span) * kPullbackPercent) / 100u;
  return scaled > 0 ? static_cast<uint16_t>(scaled) : 1u;
}

inline bool validAxis(uint16_t center, uint16_t minSpan, uint16_t maxSpan) {
  return center >= kMinValidCenter && center <= kMaxValidCenter &&
         minSpan >= kMinValidSpan && minSpan <= kMaxValidSpan &&
         maxSpan >= kMinValidSpan && maxSpan <= kMaxValidSpan;
}

inline bool parseStickBlock(const uint8_t* data, bool leftStick,
                            SwitchProAxisCalib& xOut,
                            SwitchProAxisCalib& yOut) {
  if (data == nullptr) return false;
  bool allFf = true;
  for (uint8_t i = 0; i < 9; ++i) {
    if (data[i] != 0xFFu) {
      allFf = false;
      break;
    }
  }
  if (allFf) return false;

  const uint16_t x0 =
      static_cast<uint16_t>(data[0]) | ((static_cast<uint16_t>(data[1]) & 0x0Fu) << 8);
  const uint16_t y0 =
      (static_cast<uint16_t>(data[1]) >> 4) | (static_cast<uint16_t>(data[2]) << 4);
  const uint16_t x1 =
      static_cast<uint16_t>(data[3]) | ((static_cast<uint16_t>(data[4]) & 0x0Fu) << 8);
  const uint16_t y1 =
      (static_cast<uint16_t>(data[4]) >> 4) | (static_cast<uint16_t>(data[5]) << 4);
  const uint16_t x2 =
      static_cast<uint16_t>(data[6]) | ((static_cast<uint16_t>(data[7]) & 0x0Fu) << 8);
  const uint16_t y2 =
      (static_cast<uint16_t>(data[7]) >> 4) | (static_cast<uint16_t>(data[8]) << 4);

  // Nintendo Switch SPI layout:
  //   Left stick:  [max_above, center, min_below]
  //   Right stick: [center, min_below, max_above]
  const uint16_t xCenter = leftStick ? x1 : x0;
  const uint16_t yCenter = leftStick ? y1 : y0;
  const uint16_t xMinSpan = leftStick ? x2 : x1;
  const uint16_t yMinSpan = leftStick ? y2 : y1;
  const uint16_t xMaxSpan = leftStick ? x0 : x2;
  const uint16_t yMaxSpan = leftStick ? y0 : y2;

  if (!validAxis(xCenter, xMinSpan, xMaxSpan) ||
      !validAxis(yCenter, yMinSpan, yMaxSpan)) {
    return false;
  }

  xOut.center = xCenter;
  xOut.min_span = applyPullback(xMinSpan);
  xOut.max_span = applyPullback(xMaxSpan);
  yOut.center = yCenter;
  yOut.min_span = applyPullback(yMinSpan);
  yOut.max_span = applyPullback(yMaxSpan);
  return true;
}

}  // namespace switch_pro_calib

inline SwitchProStickCalibration switchProDefaultStickCalibration() {
  const SwitchProAxisCalib axis = {
      switch_pro_calib::kDefaultCenter,
      switch_pro_calib::kDefaultSpan,
      switch_pro_calib::kDefaultSpan,
  };
  return {axis, axis, axis, axis, false};
}

inline bool switchProParseFactoryCalibration(
    const uint8_t* data, uint16_t len, SwitchProStickCalibration& calib) {
  if (data == nullptr || len < 18) return false;
  const bool leftOk =
      switch_pro_calib::parseStickBlock(data, true, calib.lx, calib.ly);
  const bool rightOk =
      switch_pro_calib::parseStickBlock(data + 9, false, calib.rx, calib.ry);
  calib.left_read = leftOk;
  return leftOk || rightOk;
}

inline bool switchProParseUserCalibration(
    const uint8_t* data, uint16_t len, SwitchProStickCalibration& calib) {
  if (data == nullptr || len < 22) return false;
  bool updated = false;
  if (data[0] == 0xB2u && data[1] == 0xA1u) {
    updated |=
        switch_pro_calib::parseStickBlock(data + 2, true, calib.lx, calib.ly);
  }
  if (data[11] == 0xB2u && data[12] == 0xA1u) {
    updated |=
        switch_pro_calib::parseStickBlock(data + 13, false, calib.rx, calib.ry);
  }
  return updated;
}

inline int32_t switchProScaleAxis(
    uint16_t raw, const SwitchProAxisCalib& calib, bool invert) {
  const int32_t delta = static_cast<int32_t>(raw) - static_cast<int32_t>(calib.center);
  if (delta == 0) return 0;

  const uint16_t span = delta > 0 ? calib.max_span : calib.min_span;
  if (span == 0) return 0;

  const int32_t signedDelta = invert ? -delta : delta;
  if (signedDelta < 0) {
    const uint32_t mag = static_cast<uint32_t>(-signedDelta);
    if (mag >= span) return INT16_MIN;
    return -static_cast<int32_t>((mag * 32768u) / static_cast<uint32_t>(span));
  }
  const uint32_t mag = static_cast<uint32_t>(signedDelta);
  if (mag >= span) return INT16_MAX;
  return static_cast<int32_t>((mag * 32767u) / static_cast<uint32_t>(span));
}
