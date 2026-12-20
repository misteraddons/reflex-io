#pragma once

#include "../../../core/rp2040_update_rollback.h"
#include "../../../menu/menu_system_screens.h"
#include "../../../output/bluetooth/modern2usb_bt_output.h"
#ifdef ENABLE_INPUT_ESP32_SPI
#include "../../../input/esp32_spi/Input_Esp32Spi.h"
#endif

inline void productFirmwareUpdatePoll() {
#ifdef ENABLE_INPUT_ESP32_SPI
  constexpr char kWebUploadTarget[] = "WEB UPLOAD";
  const bool active = esp32SpiRuntimeStatus().portal_update_active;
  if (active && !firmwareUpdateScreenHasTarget()) {
    queueFirmwareUpdateScreen(kWebUploadTarget,
                              FirmwareUpdatePhase::Uploading);
  } else if (!active && firmwareUpdateScreenMatchesTarget(kWebUploadTarget)) {
    clearFirmwareUpdateScreen();
  }
#endif
}

inline void productFirmwareUpdateOnClear() {
  modern2usbBtOutputSetFirmwareUpdateHold(false);
}

inline bool productFirmwareRollbackNoticeActive() {
  return rp2040UpdateRollbackNoticePending();
}

inline bool productAcknowledgeFirmwareRollbackNotice() {
  return rp2040UpdateRollbackAcknowledgeNotice();
}
