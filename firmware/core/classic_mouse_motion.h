#pragma once

#include <stdint.h>
#include "../firmware_platform_config.h"

extern "C++" {
// Relative samples belong to a poll, not to the persistent controller frame.
// Keep them until the output accepts a report, with a bounded backlog per port.
struct ClassicMouseMotion {
  int16_t x = 0;
  int16_t y = 0;
  int16_t wheel = 0;
};

inline ClassicMouseMotion* classicMouseMotionState() {
  static ClassicMouseMotion state[MAX_USB_OUT] = {};
  return state;
}

// The UI runs after USB and at a lower rate than input polling. Retain an
// activity generation independently of the queue USB is allowed to consume.
inline uint32_t* classicMouseMotionActivityState() {
  static uint32_t sequence[MAX_USB_OUT] = {};
  return sequence;
}

inline uint32_t classicMouseMotionActivitySequence(uint8_t port) {
  return port < MAX_USB_OUT ? classicMouseMotionActivityState()[port] : 0;
}

inline int16_t classicMouseBoundedAdd(int16_t value, int16_t delta) {
  const int32_t sum = static_cast<int32_t>(value) + delta;
  // Eight USB chunks retain a complete signed ten-bit console-mouse sample.
  return sum > 1016 ? 1016 : (sum < -1016 ? -1016 : sum);
}

// The pointer gain each port's samples are queued with (Mouse output's Gain,
// owner 2026-11-28), numerator over denominator; 1/1 elsewhere. The remainder
// a fractional gain leaves stays here, so slow motion still adds up.
struct ClassicMouseGain {
  uint8_t numerator = 1;
  uint8_t denominator = 1;
  int16_t rest_x = 0;
  int16_t rest_y = 0;
};

inline ClassicMouseGain* classicMouseGainState() {
  static ClassicMouseGain state[MAX_USB_OUT] = {};
  return state;
}

inline void setClassicMouseGain(uint8_t port, uint8_t numerator, uint8_t denominator) {
  if (port >= MAX_USB_OUT || numerator == 0 || denominator == 0) return;
  ClassicMouseGain& gain = classicMouseGainState()[port];
  if (gain.numerator == numerator && gain.denominator == denominator) return;
  gain = {};
  gain.numerator = numerator;
  gain.denominator = denominator;
}

inline int16_t classicMouseScaled(int16_t delta, int16_t& rest, uint8_t numerator,
                                  uint8_t denominator) {
  const int32_t total = static_cast<int32_t>(delta) * numerator + rest;
  const int32_t whole = total / denominator;  // toward zero; the rest keeps its sign
  rest = static_cast<int16_t>(total - whole * denominator);
  return static_cast<int16_t>(whole > 1016 ? 1016 : (whole < -1016 ? -1016 : whole));
}

// Out of line, one copy in flash: the drivers' poll functions run from RAM,
// and an inline queue with the gain copied itself into each of them.
inline __attribute__((noinline)) void queueClassicMouseMotion(uint8_t port, int16_t dx, int16_t dy,
                                                              int16_t wheel = 0) {
  if (port >= MAX_USB_OUT) return;
  if (dx != 0 || dy != 0 || wheel != 0) {
    ++classicMouseMotionActivityState()[port];
  }
  ClassicMouseGain& gain = classicMouseGainState()[port];
  if (gain.numerator != gain.denominator) {
    dx = classicMouseScaled(dx, gain.rest_x, gain.numerator, gain.denominator);
    dy = classicMouseScaled(dy, gain.rest_y, gain.numerator, gain.denominator);
  }
  ClassicMouseMotion& state = classicMouseMotionState()[port];
  state.x = classicMouseBoundedAdd(state.x, dx);
  state.y = classicMouseBoundedAdd(state.y, dy);
  state.wheel = classicMouseBoundedAdd(state.wheel, wheel);
}

inline int8_t classicMouseChunk(int16_t value) {
  return static_cast<int8_t>(value > 127 ? 127 : (value < -127 ? -127 : value));
}

inline int8_t peekClassicMouseX(uint8_t port) {
  return port < MAX_USB_OUT ? classicMouseChunk(classicMouseMotionState()[port].x) : 0;
}
inline int8_t peekClassicMouseY(uint8_t port) {
  return port < MAX_USB_OUT ? classicMouseChunk(classicMouseMotionState()[port].y) : 0;
}
inline int8_t peekClassicMouseWheel(uint8_t port) {
  return port < MAX_USB_OUT ? classicMouseChunk(classicMouseMotionState()[port].wheel) : 0;
}

inline void consumeClassicMouseAxis(int16_t& pending, int8_t sent) {
  if (pending > 0 && sent > 0) pending -= sent > pending ? pending : sent;
  else if (pending < 0 && sent < 0) pending -= sent < pending ? pending : sent;
}
inline void consumeClassicMouseMotion(uint8_t port, int8_t dx, int8_t dy,
                                      int8_t wheel = 0) {
  if (port >= MAX_USB_OUT) return;
  ClassicMouseMotion& state = classicMouseMotionState()[port];
  consumeClassicMouseAxis(state.x, dx);
  consumeClassicMouseAxis(state.y, dy);
  consumeClassicMouseAxis(state.wheel, wheel);
}
inline void resetClassicMouseMotion(uint8_t port) {
  if (port >= MAX_USB_OUT) return;
  classicMouseMotionState()[port] = {};
  classicMouseGainState()[port].rest_x = 0;
  classicMouseGainState()[port].rest_y = 0;
}
inline void resetAllClassicMouseMotion() {
  for (uint8_t port = 0; port < MAX_USB_OUT; ++port) resetClassicMouseMotion(port);
}
}  // extern "C++"
