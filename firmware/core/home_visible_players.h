#pragma once

#include <stdint.h>
#include "controller_frame_state.h"
#include "../output/output_runtime_state.h"

// Players Home and serial STATE show. Normally the output's player count, but
// KB+Mouse with Mouse Players 1P still reads both ports: port 2's mouse can
// drive the pointer and its keys type (owner, 2026-11-28), so a connected
// port 2 is shown too.
inline uint8_t homeVisiblePlayerCount() {
#if defined(ADAPT_BRIDGE_CLASSIC_TO_USB)
  if (max_devices == 1 && MAX_USB_OUT > 1 &&
      get_effective_output_mode() == OUTPUT_ROTARY_MOUSE &&
      controllerFrameConst(1).connected) {
    return 2;
  }
#endif
  return max_devices;
}
