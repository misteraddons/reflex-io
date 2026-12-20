#pragma once
#include "../../../core/rp2040_update_rollback.h"
#include "../../../platform/runtime/rp2040_crash_telemetry.h"
#if defined(ENABLE_INPUT_ESP32_SPI)
#include "../../../core/esp32_rp2040_update.h"
#include "../../../core/serial_debug_runtime.h"
#include "../../../platform/runtime/platform_modern2usb_led_runtime.h"
void esp32SpiFirmwareUpdateTask();
#endif
#if defined(ENABLE_INPUT_ESP32_SPI) && defined(ENABLE_RUNTIME_SERIAL_DEBUG_CDC)
#include "../../../input/esp32_spi/esp32_service_uart.h"
#include "../../../core/runtime/runtime_debug_cdc_state.h"
#include "../../../core/runtime/runtime_serial_debug.h"
#endif
inline void productRuntimeMaintenanceHealth() {
  rp2040UpdateRollbackHealthTask();
  rp2040CrashTelemetryRuntimeWatchdogTask(rp2040UpdateRollbackTrialActive());
}
inline bool productRuntimeExclusiveMaintenance() {
  rp2040UpdateRollbackDeferredResetTask();
#if defined(ENABLE_INPUT_ESP32_SPI)
  if (esp32Rp2040UpdateActive()) {
    if (esp32Rp2040UpdateDirectActive()) {
      serialDebugRuntimeTask();
#ifdef ENABLE_RUNTIME_SERIAL_DEBUG_CDC
      if (runtimeDebugCdcEnabled) processRuntimeSerialCommands();
#endif
    } else {
      esp32SpiFirmwareUpdateTask();
    }
    esp32Rp2040UpdateTask();
    serviceModern2UsbFirmwareUpdateLedRuntime();
    return true;
  }
#endif
#if defined(ENABLE_INPUT_ESP32_SPI) && defined(ENABLE_RUNTIME_SERIAL_DEBUG_CDC)
  if (esp32ServiceUartBridgeActive()) {
    esp32ServiceUartBridgeTask(runtimeDebugCdc);
    serviceModern2UsbFirmwareUpdateLedRuntime();
    return true;
  }
#endif
  return false;
}
