#pragma once
#include "menu_pad_layouts_internal.h"
namespace fishing_pad_art {
#ifdef ENABLE_INPUT_DREAMCAST
// Start separates the Z and reel gauges. The two circles between the D-pad
// and the face buttons show the thumbstick and rod motion independently.
inline const PadButton dreamcast[] = {
 {GPAD_START,0,26,PAD_WIDE_TRIANGLE_LEFT_ON,PAD_WIDE_TRIANGLE_LEFT_OFF},
 {GPAD_UP,1,6,PAD_UP_ON,PAD_UP_OFF},
 {GPAD_DOWN,3,6,PAD_DOWN_ON,PAD_DOWN_OFF},
 {GPAD_LEFT,2,0,PAD_LEFT_ON,PAD_LEFT_OFF},
 {GPAD_RIGHT,2,12,PAD_RIGHT_ON,PAD_RIGHT_OFF},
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
