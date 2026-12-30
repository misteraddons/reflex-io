#pragma once

#include "../../product_config.h"
#include "../../core/controller_state.h"
#include "../../output/output_mode.h"

extern "C++" {
#ifdef ENABLE_INPUT_USB_BT
bool usbBtUsesSinglePlayerOutput(outputMode_t mode);
bool usbBtSinglePlayerOutput();
uint8_t usbBtActivePlayer();
uint8_t usbBtSinglePlayerSourcePort();
bool usbBtHandoverPending();
// 2P Merge has made one pad of two Joy-Con halves in the first player's slot.
bool usbBtJoyconPairJoined();
bool usbBtHandoverReportActive();

class UsbBtHandoverReport {
public:
  explicit UsbBtHandoverReport(uint8_t sourcePort);
  ~UsbBtHandoverReport();

private:
  controller_state_t previous_;
  uint8_t source_;
  bool neutral_;
};
#endif
}
