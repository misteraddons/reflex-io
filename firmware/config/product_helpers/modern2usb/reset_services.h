#pragma once

#include "../../../core/rp2040_update_rollback.h"
#include "../../../platform/runtime/rp2040_crash_telemetry.h"

inline bool productDeferIntentionalReset() {
#if defined(ENABLE_ESP32_RP2040_UPDATE) && defined(ARDUINO_ARCH_RP2040) && !defined(ARDUINO_ARCH_MBED)
  return rp2040UpdateRollbackDeferIntentionalReset();
#else
  return false;
#endif
}
// The update trial replays a deferred reset once the candidate is accepted.
inline bool productIntentionalResetDeferred() {
#if defined(ENABLE_ESP32_RP2040_UPDATE) && defined(ARDUINO_ARCH_RP2040) && !defined(ARDUINO_ARCH_MBED)
  return rp2040UpdateRollbackTrialActive();
#else
  return false;
#endif
}
inline void productMarkIntentionalReset() {
  rp2040CrashTelemetrySetPhase(RP2040_CRASH_PHASE_INTENTIONAL_RESET);
}
inline void productPrepareBootloaderReset() {
#if defined(ENABLE_ESP32_RP2040_UPDATE) && defined(ARDUINO_ARCH_RP2040) && !defined(ARDUINO_ARCH_MBED)
  watchdog_hw->scratch[MODERN2USB_FW_UPDATE_BOOT_HOLD_SCRATCH_MAGIC] =
      MODERN2USB_FW_UPDATE_BOOT_HOLD_MAGIC;
  watchdog_hw->scratch[MODERN2USB_FW_UPDATE_BOOT_HOLD_SCRATCH_COMPLEMENT] =
      ~MODERN2USB_FW_UPDATE_BOOT_HOLD_MAGIC;
#endif
}
