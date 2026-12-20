#pragma once

#include "../../../core/rp2040_update_rollback.h"
#include "../../../output/bluetooth/modern2usb_bt_output.h"
#include "../../../platform/runtime/platform_modern2usb_led_runtime.h"
#include "../../../platform/runtime/rp2040_crash_telemetry.h"
#include "../../../platform/usb_host_bridge.h"
#if defined(ENABLE_INPUT_USB)
#include "../../../input/usb_host/input_usb_host_service.h"
#endif

inline void productRuntimeBootInit() { rp2040CrashTelemetryBootInit(); }
inline void productRuntimePhaseBoot() { rp2040CrashTelemetrySetPhase(RP2040_CRASH_PHASE_BOOT); }
inline void productRuntimePhaseHardware() { rp2040CrashTelemetrySetPhase(RP2040_CRASH_PHASE_HARDWARE); }
inline void productRuntimePhaseStorage() { rp2040CrashTelemetrySetPhase(RP2040_CRASH_PHASE_STORAGE); }
inline void productRuntimeMarkSettingsReady() { rp2040UpdateRollbackMarkSettingsReady(); }
inline void productRuntimePhaseInput() { rp2040CrashTelemetrySetPhase(RP2040_CRASH_PHASE_INPUT); }
inline void productRuntimePhaseOutput() { rp2040CrashTelemetrySetPhase(RP2040_CRASH_PHASE_OUTPUT); }
inline void productRuntimeSetupInputBridge(bool afterUsbConnect) { maybeSetupInputUsbBridge(afterUsbConnect); }
inline void productRuntimeBeforeTimingQuietUsb() { latchModern2UsbHostLedBeforeTimingQuietUsb(); }
inline void productRuntimePhaseUsbConfig() { rp2040CrashTelemetrySetPhase(RP2040_CRASH_PHASE_USB_CONFIG); }
inline void productRuntimeAfterOutputConnect() { modern2usbBtOutputBeginStartupGrace(); }
inline void productRuntimeStartDeferredInputHost() {
#if defined(ENABLE_INPUT_USB)
  if (!rp2040UpdateRollbackTrialActive()) usb_host_service_request_start();
#endif
}
inline void productRuntimePhaseMainLoop() { rp2040CrashTelemetrySetPhase(RP2040_CRASH_PHASE_RUNTIME); }
