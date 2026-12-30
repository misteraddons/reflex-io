#include "xboxone_report_codec.h"

uint16_t xboxone_scale_trigger_8_to_10(uint8_t value) {
  // Exact endpoint-preserving conversion: 0 -> 0 and 255 -> 1023.
  return static_cast<uint16_t>(
      (static_cast<uint32_t>(value) * 1023u + 127u) / 255u);
}

uint16_t xboxone_build_rumble_command(uint8_t sequence, uint8_t left,
                                      uint8_t right, uint8_t* out,
                                      uint16_t capacity) {
  constexpr uint16_t kLength = 13;
  if (out == nullptr || capacity < kLength) return 0;
  const uint8_t report[kLength] = {
      0x09, 0x00, static_cast<uint8_t>(sequence == 0 ? 1 : sequence), 0x09,
      0x00, 0x0F, 0x00, 0x00,
      static_cast<uint8_t>(left >> 1),
      static_cast<uint8_t>(right >> 1),
      0xFF, 0x00, 0xFF};
  for (uint16_t i = 0; i < kLength; ++i) out[i] = report[i];
  return kLength;
}

uint8_t xboxone_rumble_level_to_u8(uint8_t level) {
  return level >= 100 ? 255 : static_cast<uint8_t>((level * 255u + 50u) / 100u);
}

uint32_t xboxone_rumble_duration_ms(const XboxOneRumbleFeedback& feedback) {
  if (feedback.duration == 0) return 0;
  return 10u * (feedback.duration * (feedback.repeat + 1u) +
                feedback.delay * static_cast<uint32_t>(feedback.repeat));
}

bool xboxone_decode_rumble_payload(const uint8_t* payload, uint16_t len,
                                  XboxOneRumbleFeedback* out) {
  if (payload == nullptr || out == nullptr || len < 9) return false;
  XboxOneRumbleFeedback decoded = {};
  decoded.enable_mask = payload[1];
  decoded.left_trigger = (decoded.enable_mask & (1u << 3)) ? payload[2] : 0;
  decoded.right_trigger = (decoded.enable_mask & (1u << 2)) ? payload[3] : 0;
  decoded.left_motor = (decoded.enable_mask & (1u << 1)) ? payload[4] : 0;
  decoded.right_motor = (decoded.enable_mask & (1u << 0)) ? payload[5] : 0;
  decoded.duration = payload[6];
  decoded.delay = payload[7];
  decoded.repeat = payload[8];
  *out = decoded;
  return true;
}
