#pragma once

#include "../../../core/rp2040_update_rollback.h"
#include "../../../input/usb_host/input_usb_host_service.h"

inline bool productQuiesceForFlash(unsigned long timeoutMs) {
  return usb_host_service_quiesce_for_flash(timeoutMs);
}
inline void productReleaseFlashQuiesce() {
  usb_host_service_release_flash_quiesce();
}
// An update trial past its health deadline stops feeding the watchdog so stage
// 3 restores the backup; a save must not postpone that, and neither may one
// during the early-boot watchdog window before it.
inline bool productFlashMayFeedWatchdog() {
#if defined(ENABLE_ESP32_RP2040_UPDATE) && defined(ARDUINO_ARCH_RP2040) && !defined(ARDUINO_ARCH_MBED)
  return !rp2040UpdateRollbackTrialOwnsWatchdog();
#else
  return true;
#endif
}
// After each window in which a journaled save stopped the chip.
inline void productAfterFlashWindow() {}
