#pragma once

#include "../../../platform/runtime/rp2040_crash_telemetry.h"

inline void productWebhidGetBegin(uint8_t reportId) {
  rp2040CrashTelemetrySetPhase(RP2040_CRASH_PHASE_WEBHID_GET);
  rp2040CrashTelemetrySetReport(reportId);
}
inline void productWebhidSetBegin(uint8_t reportId) {
  rp2040CrashTelemetrySetPhase(RP2040_CRASH_PHASE_WEBHID_SET);
  rp2040CrashTelemetrySetReport(reportId);
}
inline void productWebhidRequestEnd() {
  rp2040CrashTelemetrySetReport(0);
  rp2040CrashTelemetrySetPhase(RP2040_CRASH_PHASE_RUNTIME);
}
