/*
 * SPDX-License-Identifier: MIT
 * SPDX-FileCopyrightText: Copyright (c) 2026 amccomb
 */

#include "switch_nso_input_decoder.h"

namespace {

constexpr uint8_t kFullReportId = 0x30;
constexpr uint8_t kSimpleReportId = 0x3F;
constexpr uint16_t kMinimumFullReportLength = 12;
constexpr uint16_t kMinimumSimpleReportLength = 8;

constexpr uint16_t kSnesControllerPid = 0x2017;
constexpr uint16_t kN64ControllerPid = 0x2019;
constexpr uint16_t kGenesisControllerPid = 0x201E;

constexpr uint32_t kButtonY = 1u << 0;
constexpr uint32_t kButtonX = 1u << 1;
constexpr uint32_t kButtonB = 1u << 2;
constexpr uint32_t kButtonA = 1u << 3;
constexpr uint32_t kButtonR = 1u << 6;
constexpr uint32_t kButtonZr = 1u << 7;
constexpr uint32_t kButtonMinus = 1u << 8;
constexpr uint32_t kButtonPlus = 1u << 9;
constexpr uint32_t kButtonRightStick = 1u << 10;
constexpr uint32_t kButtonLeftStick = 1u << 11;
constexpr uint32_t kButtonHome = 1u << 12;
constexpr uint32_t kButtonCapture = 1u << 13;
constexpr uint32_t kButtonDown = 1u << 16;
constexpr uint32_t kButtonUp = 1u << 17;
constexpr uint32_t kButtonRight = 1u << 18;
constexpr uint32_t kButtonLeft = 1u << 19;
constexpr uint32_t kButtonL = 1u << 22;
constexpr uint32_t kButtonZl = 1u << 23;

bool supportedPid(uint16_t pid) {
  return pid == kSnesControllerPid ||
         pid == kN64ControllerPid ||
         pid == kGenesisControllerPid;
}

uint32_t unpackFullButtons(const uint8_t* report) {
  return static_cast<uint32_t>(report[3]) |
         (static_cast<uint32_t>(report[4]) << 8) |
         (static_cast<uint32_t>(report[5]) << 16);
}

uint32_t unpackSimpleButtons(const uint8_t* report) {
  const uint16_t simple = static_cast<uint16_t>(report[1]) |
                          (static_cast<uint16_t>(report[2]) << 8);
  uint32_t buttons = 0;
  if (simple & (1u << 0)) buttons |= kButtonY;
  if (simple & (1u << 1)) buttons |= kButtonB;
  if (simple & (1u << 2)) buttons |= kButtonA;
  if (simple & (1u << 3)) buttons |= kButtonX;
  if (simple & (1u << 4)) buttons |= kButtonL;
  if (simple & (1u << 5)) buttons |= kButtonR;
  if (simple & (1u << 6)) buttons |= kButtonZl;
  if (simple & (1u << 7)) buttons |= kButtonZr;
  if (simple & (1u << 8)) buttons |= kButtonMinus;
  if (simple & (1u << 9)) buttons |= kButtonPlus;
  if (simple & (1u << 10)) buttons |= kButtonLeftStick;
  if (simple & (1u << 11)) buttons |= kButtonRightStick;
  if (simple & (1u << 12)) buttons |= kButtonHome;
  if (simple & (1u << 13)) buttons |= kButtonCapture;
  return buttons;
}

uint16_t unpackAxisX(const uint8_t* data) {
  return static_cast<uint16_t>(data[0]) |
         ((static_cast<uint16_t>(data[1]) & 0x0F) << 8);
}

uint16_t unpackAxisY(const uint8_t* data) {
  return (static_cast<uint16_t>(data[1]) >> 4) |
         (static_cast<uint16_t>(data[2]) << 4);
}

void decodeCommonButtons(uint32_t buttons, usb_input_report_t& decoded) {
  decoded.PAD_D = (buttons & kButtonDown) != 0;
  decoded.PAD_U = (buttons & kButtonUp) != 0;
  decoded.PAD_R = (buttons & kButtonRight) != 0;
  decoded.PAD_L = (buttons & kButtonLeft) != 0;
  decoded.START = (buttons & kButtonPlus) != 0;
  decoded.HOME = (buttons & kButtonHome) != 0;
  decoded.CAPTURE = (buttons & kButtonCapture) != 0;
}

void decodeSimpleHat(uint8_t hat, usb_input_report_t& decoded) {
  hat &= 0x0F;
  decoded.PAD_U = hat == 0 || hat == 1 || hat == 7;
  decoded.PAD_R = hat == 1 || hat == 2 || hat == 3;
  decoded.PAD_D = hat == 3 || hat == 4 || hat == 5;
  decoded.PAD_L = hat == 5 || hat == 6 || hat == 7;
}

void decodeSnes(uint32_t buttons, usb_input_report_t& decoded) {
  // Keep Nintendo's physical diamond positions in the shared neutral frame.
  decoded.A = (buttons & kButtonB) != 0;  // B, south.
  decoded.B = (buttons & kButtonA) != 0;  // A, east.
  decoded.X = (buttons & kButtonY) != 0;  // Y, west.
  decoded.Y = (buttons & kButtonX) != 0;  // X, north.
  decoded.L1 = (buttons & kButtonL) != 0;
  decoded.R1 = (buttons & kButtonR) != 0;
  decoded.L2 = (buttons & kButtonZl) != 0;
  decoded.R2 = (buttons & kButtonZr) != 0;
  decoded.SELECT = (buttons & kButtonMinus) != 0;
}

void decodeGenesis(uint32_t buttons, usb_input_report_t& decoded) {
  // Nintendo's Genesis firmware deliberately assigns the six face buttons to
  // Pro Controller A/B/R and X/Y/L. Normalizing those positions here makes a
  // later Switch Pro output reproduce the original NSO report bits exactly.
  decoded.B = (buttons & kButtonA) != 0;   // Genesis A -> Pro A, east.
  decoded.A = (buttons & kButtonB) != 0;   // Genesis B -> Pro B, south.
  decoded.R1 = (buttons & kButtonR) != 0;  // Genesis C -> Pro R.
  decoded.Y = (buttons & kButtonX) != 0;   // Genesis X -> Pro X, north.
  decoded.X = (buttons & kButtonY) != 0;   // Genesis Y -> Pro Y, west.
  decoded.L1 = (buttons & kButtonL) != 0;  // Genesis Z -> Pro L.
  decoded.R2 = (buttons & kButtonZr) != 0; // Mode -> Pro ZR.
}

void decodeN64Buttons(uint32_t buttons, usb_input_report_t& decoded) {
  decoded.A = (buttons & kButtonA) != 0;
  decoded.B = (buttons & kButtonB) != 0;
  decoded.L2 = (buttons & kButtonZl) != 0;       // Z.
  decoded.L1 = (buttons & kButtonL) != 0;
  decoded.R1 = (buttons & kButtonR) != 0;
  decoded.R2 = (buttons & kButtonLeftStick) != 0; // ZR.
  decoded.X = (buttons & kButtonY) != 0;          // C-Up.
  decoded.L3 = (buttons & kButtonZr) != 0;        // C-Down.
  decoded.Y = (buttons & kButtonX) != 0;          // C-Left.
  decoded.R3 = (buttons & kButtonMinus) != 0;     // C-Right.
}

void decodeN64FullAxes(const uint8_t* report,
                       const SwitchProStickCalibration& calib,
                       usb_input_report_t& decoded) {
  if (calib.left_read) {
    decoded.LX.value =
        switchProScaleAxis(unpackAxisX(report + 6), calib.lx, false);
    decoded.LX.precision = 16;
    decoded.LY.value =
        switchProScaleAxis(unpackAxisY(report + 6), calib.ly, true);
    decoded.LY.precision = 16;
    return;
  }
  decoded.LX.value = static_cast<int32_t>(unpackAxisX(report + 6)) - 2048;
  decoded.LX.precision = 12;
  decoded.LY.value = 2048 - static_cast<int32_t>(unpackAxisY(report + 6));
  decoded.LY.precision = 12;
}

void decodeN64SimpleAxes(const uint8_t* report, usb_input_report_t& decoded) {
  decoded.LX.value = static_cast<int32_t>(report[4]) - 128;
  decoded.LX.precision = 8;
  decoded.LY.value = 128 - static_cast<int32_t>(report[5]);
  decoded.LY.precision = 8;
}

}  // namespace

bool inputusb_is_switch_nso_input_report(const uint8_t* report, uint16_t len) {
  if (report == nullptr) {
    return false;
  }
  return (report[0] == kFullReportId && len >= kMinimumFullReportLength) ||
         (report[0] == kSimpleReportId && len >= kMinimumSimpleReportLength);
}

bool inputusb_decode_switch_nso_input_report(const uint8_t* report,
                                             uint16_t len,
                                             uint16_t pid,
                                             const SwitchProStickCalibration& calib,
                                             usb_input_report_t* out) {
  if (out == nullptr || !supportedPid(pid) ||
      !inputusb_is_switch_nso_input_report(report, len)) {
    return false;
  }

  usb_input_report_t decoded = {};
  const bool fullReport = report[0] == kFullReportId;
  const uint32_t buttons =
      fullReport ? unpackFullButtons(report) : unpackSimpleButtons(report);
  decodeCommonButtons(buttons, decoded);
  if (!fullReport) {
    decodeSimpleHat(report[3], decoded);
  }

  if (pid == kGenesisControllerPid) {
    decodeGenesis(buttons, decoded);
  } else if (pid == kN64ControllerPid) {
    decodeN64Buttons(buttons, decoded);
    if (fullReport) {
      decodeN64FullAxes(report, calib, decoded);
    } else {
      decodeN64SimpleAxes(report, decoded);
    }
  } else {
    decodeSnes(buttons, decoded);
  }

  decoded.CONFIG.DEVICE_TYPE = DEVICE_TYPE_SWITCH;
  decoded.CONFIG.HAS_BTN_HOME = 1;
  *out = decoded;
  return true;
}
