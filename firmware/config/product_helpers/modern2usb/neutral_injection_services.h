#pragma once

#include "../../../output/bluetooth/modern2usb_bt_output.h"

inline bool productNeutralInjectionBlocked(Print& out) {
  if (modern2usbBtOutputFirmwareUpdateHold()) {
    out.println(F("ERR:NFRAME_FIRMWARE_UPDATE"));
    return true;
  }
  if (modern2usbBtOutputTestStatus().active) {
    out.println(F("ERR:NFRAME_BT_OUTPUT_TEST_ACTIVE"));
    return true;
  }
  if (modern2usbBtOutputIsActive()) {
    const uint8_t source = modern2usbBtOutputSourceSlot();
    if (source != 0xFF && source != 0) {
      out.println(F("ERR:NFRAME_P1_NOT_BT_SOURCE"));
      return true;
    }
  }
  return false;
}
inline bool productNeutralTrainBlocked(Print& out) {
  if (modern2usbBtOutputFirmwareUpdateHold()) {
    out.println(F("ERR:NFRAME_FIRMWARE_UPDATE"));
    return true;
  }
  if (modern2usbBtOutputTestStatus().active) {
    out.println(F("ERR:NFRAME_BT_OUTPUT_TEST_ACTIVE"));
    return true;
  }
  if (modern2usbBtOutputIsActive()) {
    out.println(F("ERR:NFRAME_TRAIN_REQUIRES_USB"));
    return true;
  }
  return false;
}
inline bool productNeutralReleaseMustCancel() { return modern2usbBtOutputFirmwareUpdateHold(); }
inline bool productNeutralRuntimeBlocked() {
  return modern2usbBtOutputFirmwareUpdateHold() || modern2usbBtOutputTestStatus().active;
}
