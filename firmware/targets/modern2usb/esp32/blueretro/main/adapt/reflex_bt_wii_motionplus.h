#pragma once

#include <stdint.h>

namespace wii_motionplus_test {

struct Sample {
  int16_t yaw;
  int16_t roll;
  int16_t pitch;
  uint8_t slow;
};

// Keep native counts until the per-session bias has been removed.
inline int16_t rate(uint8_t low, uint8_t high) {
  return low | ((high & 0xfc) << 6);
}

inline bool decode(const uint8_t* data, uint32_t length, Sample& sample) {
  sample = {};
  if (!data || length < 6 || (data[5] & 3) != 2) return false;
  sample.yaw = rate(data[0], data[3]);
  sample.roll = rate(data[1], data[4]);
  sample.pitch = rate(data[2], data[5]);
  sample.slow = ((data[3] & 2) >> 1) | (data[4] & 2) | ((data[3] & 1) << 2);
  return true;
}

struct Calibration {
  static constexpr unsigned kSamples = 80;
  unsigned count;
  int32_t sum[3];
  int16_t low[3], high[3];
  Sample zero;

  bool observe(const Sample& s) {
    if (count == kSamples) return true;
    const int16_t values[] = {s.yaw, s.roll, s.pitch};
    for (unsigned i = 0; i < 3; ++i) {
      const int16_t v = values[i];
      if (!count || v < low[i]) low[i] = v;
      if (!count || v > high[i]) high[i] = v;
      // Allow unit-specific bias but reject motion and range transitions.
      if (s.slow != 7 || v < 7168 || v > 9216 || high[i] - low[i] > 128) {
        count = 0;
        return false;
      }
      sum[i] = count ? sum[i] + v : v;
    }
    if (++count < kSamples) return false;
    zero.yaw = sum[0] / kSamples;
    zero.roll = sum[1] / kSamples;
    zero.pitch = sum[2] / kSamples;
    return true;
  }
};

inline int16_t axis(int delta, bool slow) {
  // Express both ranges in slow-range counts. Each axis switches separately.
  int value = slow ? delta : delta * 50 / 11;
  if (value > 64) value -= 64;
  else if (value < -64) value += 64;
  else return 0;
  return value > INT16_MAX ? INT16_MAX : value < INT16_MIN ? INT16_MIN : value;
}

struct State {
  Calibration calibration;
  uint32_t gyroMs, stickMs;
  int16_t yaw, pitch, roll;
  int16_t x, y;
  uint32_t buttons;
};

// Keep the other half across alternating samples. Never latch Remote buttons.
inline void publish(const bt_data& data, Esp32SpiBridgePadPacket& packet,
                    State& state, uint32_t now, uint32_t stickButtons) {
  const auto& report = data.base;
  const bool paired = report.pids->subtype == BT_WII_MOTION_PLUS_NUNCHUK;
  const bool valid = report.input && report.input_len >= 21 &&
      (report.report_id == BT_HIDP_WII_CORE_ACC_EXT ||
       report.report_id == BT_HIDP_WII_CORE_ACC_IR_EXT);
  const unsigned offset = report.report_id == BT_HIDP_WII_CORE_ACC_EXT ? 5 : 15;
  const uint8_t* ext = valid ? report.input + offset : nullptr;
  constexpr uint32_t kHoldMs = 100;
  if (report.report_cnt <= 2) state = {};
  if (now - state.gyroMs > kHoldMs) {
    state.yaw = state.pitch = state.roll = 0;
    if (state.calibration.count < Calibration::kSamples) state.calibration.count = 0;
  }
  Sample s{};
  const bool gyro = decode(ext, valid ? report.input_len - offset : 0, s);
  if (gyro) {
    state.gyroMs = now;
    if (state.calibration.observe(s)) {
      const Sample& zero = state.calibration.zero;
      state.yaw = axis(s.yaw - zero.yaw, s.slow & 1);
      state.roll = axis(s.roll - zero.roll, s.slow & 2);
      state.pitch = axis(s.pitch - zero.pitch, s.slow & 4);
    }
  }
  if (!paired) {
    packet.lx = gyro ? state.yaw : 0;
    packet.ly = gyro ? state.pitch : 0;
    packet.rx = gyro ? state.roll : 0;
    // Valid and slow-range flags stay below one DInput step.
    packet.ry = gyro && state.calibration.count == Calibration::kSamples ? 8 | s.slow : 0;
    return;
  }
  if (ext && (ext[4] & 1) && (ext[5] & 3) == 0) {
    state.stickMs = now;
    state.x = packet.lx;
    state.y = packet.ly;
    state.buttons = packet.digital_buttons & stickButtons;
  } else if (!ext || !(ext[4] & 1) || now - state.stickMs > kHoldMs) {
    state.x = state.y = 0;
    state.buttons = 0;
  }
  packet.digital_buttons = (packet.digital_buttons & ~stickButtons) | state.buttons;
  packet.lx = state.x;
  packet.ly = state.y;
  packet.rx = state.yaw;
  packet.ry = state.pitch;
}

}  // namespace wii_motionplus_test
