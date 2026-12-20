#pragma once
#include "jvs_analog_range.h"
#include "jvs_host_runtime.h"
#include "jvs_panel_detect.h"

// One effective copy per USB player; returned data is RAM-only.
const JvsAnalogConfig& jvsEffectiveAnalogConfig(uint8_t player);
// Snapshot only a changed configuration from the current source and routing.
// The caller must also validate transport freshness before persisting it.
bool jvsCopyLearnedAnalogRanges(uint8_t player, const JvsBoardInfo& sourceBoard,
                                const uint8_t* busChannels, JvsAnalogConfig& config);
void jvsResetAnalogRange(uint8_t player);
void jvsObserveAnalogRange(uint8_t player, const JvsAnalogConfig& saved,
                           const JvsBoardInfo& sourceBoard, const uint8_t* busChannels,
                           const uint16_t* values, uint32_t syncCount);
// RAM-only, read by Home and the JVS report. USB axes never read these.
void jvsObservePanelDetector(const JvsHostState& state, const JvsBoardInfo& board,
                             uint32_t syncCount);
const JvsPanelDetector& jvsPanelDetector();
bool jvsDetectedPanelConfig(JvsAnalogConfig& config);
