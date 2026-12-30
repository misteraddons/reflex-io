#pragma once

#include <stdint.h>

struct XboxOneRumbleFeedback {
  uint8_t enable_mask;
  uint8_t left_trigger;
  uint8_t right_trigger;
  uint8_t left_motor;
  uint8_t right_motor;
  uint8_t duration;
  uint8_t delay;
  uint8_t repeat;
};

// How long an effect lasts with its repeats, 0 for one without an end. The
// message counts in steps of 10 ms and waits `delay` before each repeat.
uint32_t xboxone_rumble_duration_ms(const XboxOneRumbleFeedback& feedback);

uint16_t xboxone_scale_trigger_8_to_10(uint8_t value);
uint16_t xboxone_build_rumble_command(uint8_t sequence, uint8_t left,
                                      uint8_t right, uint8_t* out,
                                      uint16_t capacity);
// A console or PC sends each motor's level as 0 to 100.
uint8_t xboxone_rumble_level_to_u8(uint8_t level);
bool xboxone_decode_rumble_payload(const uint8_t* payload, uint16_t len,
                                  XboxOneRumbleFeedback* out);
