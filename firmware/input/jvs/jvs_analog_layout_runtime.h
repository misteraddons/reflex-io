#pragma once

#include "jvs_analog_layout.h"
#include "jvs_cabinet_data.h"
#include "jvs_host_runtime.h"

inline JvsAnalogLayout jvsCurrentAnalogLayout() {
  const auto& config = jvsAnalogGetConfig();
  const auto layout = jvsAnalogLayout(config);
  if (layout == JvsAnalogLayout::Off || config.profile == JVS_ANALOG_PROFILE_LEGACY)
    return layout;
  const auto& state = getJvsHostState();
  const auto& board = getJvsBoardInfo();
  if (jvsCabinetRejectsMapping(board, isJvsHostSyncedRecently(250), jvsAnalogConfigMatchesBoard(
      config, board.io_id, state.analog_channels, board.analog_bits)))
    return JvsAnalogLayout::Off;
  return layout;
}

inline bool jvsCurrentAnalogHasPedals() {
  return jvsCurrentAnalogLayout() != JvsAnalogLayout::Off &&
         jvsAnalogHasPedals(jvsAnalogGetConfig());
}

inline bool jvsCurrentAnalogHasCenteredAxes() {
  return jvsCurrentAnalogLayout() != JvsAnalogLayout::Off &&
         jvsAnalogHasCenteredAxes(jvsAnalogGetConfig());
}
