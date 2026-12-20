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

uint16_t xboxone_scale_trigger_8_to_10(uint8_t value);
uint16_t xboxone_build_rumble_command(uint8_t sequence, uint8_t left,
                                      uint8_t right, uint8_t* out,
                                      uint16_t capacity);
bool xboxone_decode_rumble_payload(const uint8_t* payload, uint16_t len,
                                  XboxOneRumbleFeedback* out);
