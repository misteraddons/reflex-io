#pragma once

#include "../../../output/bluetooth/modern2usb_bt_output.h"

inline bool productOutputTransportAllowsUsbConnect() {
  return modern2usbBtOutputAllowsUsbConnect();
}
inline void productOutputTransportTask() {
  modern2usbBtOutputTask();
}
inline bool productOutputTransportIsActive() {
  return modern2usbBtOutputIsActive();
}
inline bool productOutputTransportSendPreparedFrame() {
  if (!modern2usbBtOutputIsActive()) return false;
  modern2usbBtOutputSendPreparedFrame();
  return true;
}
