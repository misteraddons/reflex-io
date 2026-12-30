#pragma once

#include "../output_mode.h"

#ifdef __cplusplus
constexpr bool ps4OutputAllowsStoredKeys() {
#if defined(ENABLE_PS4_DONOR_ONLY_BENCH)
  return false;
#else
  return true;
#endif
}

extern "C" {
#endif

bool authOutputModeRequiresAuth(outputMode_t mode);
// PS4 output signs with the stored key, so it needs no controller to sign.
bool authStoredPs4KeySigns();
bool authOutputModeHasProvider(outputMode_t mode);
bool authOutputModeCanRun(outputMode_t mode);
bool authOutputModeShouldShowLock(outputMode_t mode);
bool authOutputModeShouldShowKey(outputMode_t mode);

#ifdef __cplusplus
}
#endif
