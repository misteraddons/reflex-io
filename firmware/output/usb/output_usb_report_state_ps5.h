#pragma once

// Default report values from GP2040-CE's P5General driver
// (src/drivers/p5general/P5GeneralDriver.cpp, PR #1546). MIT, Copyright (c)
// 2024 OpenStickCommunity; notice in third_party/licenses/GP2040-CE-LICENSE.
constexpr const usbout_ps5_report_t _default_ps5_report = {
  .report_id = 0x01,
  .left_stick_x = 0x80,
  .left_stick_y = 0x80,
  .right_stick_x = 0x80,
  .right_stick_y = 0x80,
  .dpad = 0x08,
  .data_30_31_0x001a = 0x001a,
};
usbout_ps5_report_t _ps5_report = _default_ps5_report;
uint32_t ps5_report_sequence = 0;
