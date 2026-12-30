#pragma once
#include "menu_pad_layouts_internal.h"
namespace fishing_pad_art {
#ifdef ENABLE_INPUT_DREAMCAST
// The rod reports acceleration. Ordinary moves stay below a fifth of the range
// and last a few milliseconds, so the dots take uneven steps, skip the smallest
// one to stand out, and hold a move long enough to see it.
inline int8_t rodMotionStep(int value) {
  const int size = value < 0 ? -value : value;
  const int step = size < 10 ? 0 : size < 24 ? 2 : size < 56 ? 3 : 4;
  return int8_t(value < 0 ? -step : step);
}
struct RodMotion { int8_t x, y, z; };
struct RodMotionHold {
  int8_t step = 0;
  uint32_t since = 0;
  int8_t update(int value, uint32_t now) {
    const int8_t next = rodMotionStep(value);
    if (next * next >= step * step || now - since >= 300u) {
      step = next;
      since = now;
    }
    return step;
  }
};
// The rod has a joystick where a pad has its D-pad, so the stick circle takes
// that place. The box and slot beside it show rod motion. There is no left
// trigger, so only the right trigger's gauge is drawn: that is the reel.
inline const PadButton dreamcast[] = {
 {GPAD_START,0,26,PAD_WIDE_TRIANGLE_LEFT_ON,PAD_WIDE_TRIANGLE_LEFT_OFF},
 {GPAD_Y,1,48,PAD_FACE_ON,PAD_FACE_OFF},
 {GPAD_X,2,42,PAD_FACE_ON,PAD_FACE_OFF},
 {GPAD_B,2,54,PAD_FACE_ON,PAD_FACE_OFF},
 {GPAD_A,3,48,PAD_FACE_ON,PAD_FACE_OFF},
};
#endif
// DualShock button positions with its D-pad replaced by the real stick.
// The reel gauge sits to the stick's left, below the shoulder-button row.
// Fishing has no L3/R3, so only its ten physical buttons are shown.
inline const PadButton layout[] = {
 {GPAD_L2,0,0,PAD_SHOULDER_ON,PAD_SHOULDER_OFF},
 {GPAD_L1,0,15,PAD_SHOULDER_ON,PAD_SHOULDER_OFF},
 {GPAD_R1,0,39,PAD_SHOULDER_ON,PAD_SHOULDER_OFF},
 {GPAD_R2,0,54,PAD_SHOULDER_ON,PAD_SHOULDER_OFF},
 {GPAD_SELECT,2,24,PAD_RECT_ON,PAD_RECT_OFF},
 {GPAD_START,2,33,PAD_PS_TRIANGLE_ON,PAD_PS_TRIANGLE_OFF},
 {GPAD_Y,1,48,PAD_FACE_ON,PAD_FACE_OFF},
 {GPAD_X,2,42,PAD_FACE_ON,PAD_FACE_OFF},
 {GPAD_B,2,54,PAD_FACE_ON,PAD_FACE_OFF},
 {GPAD_A,3,48,PAD_FACE_ON,PAD_FACE_OFF},
};
}
