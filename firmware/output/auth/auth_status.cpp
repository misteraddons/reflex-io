#include "auth_status.h"

#include "../output_runtime_state.h"
#include "auth_storage.h"
#include "ps_auth_dongle_runtime.h"
#include "webhid_auth_runtime.h"
#include "xbone_auth_passthrough.h"
#include "../xboxone/out_xboxone.h"

namespace {

constexpr uint8_t kPs4AuthStatusMask = 0x01;

}  // namespace

bool authStoredPs4KeySigns() {
#if defined(ADAPT_OUTPUT_USB_DEVICE)
  return ps4OutputAllowsStoredKeys() && ps4Auth.isReady();
#else
  return false;
#endif
}

bool authOutputModeRequiresAuth(outputMode_t mode) {
  switch (canonicalizeOutputMode(mode)) {
    case OUTPUT_XINPUT:
      // Xbox 360 is the only XInput-shaped mode that requires console auth.
      // Windows XInput2P must remain absent from this switch so saved/manual
      // Windows output cannot be blocked by XSM3 provider state.
    case OUTPUT_PS4:
    case OUTPUT_PS5:
    case OUTPUT_XBOXONE:
#ifdef ENABLE_EXPERIMENTAL_XBOXONE_OUTPUT
      if (xboxone_windows_multi_enabled()) return false;
#endif
      return true;
    default:
      return false;
  }
}

bool authOutputModeHasProvider(outputMode_t mode) {
  switch (canonicalizeOutputMode(mode)) {
    case OUTPUT_XINPUT:
      // XSM3 is internal and always available for the dedicated Xbox 360 path.
    case OUTPUT_XINPUT2P:
      // XInput2P is auth-free but returns true here so generic "can run?"
      // checks do not treat Windows XInput as locked console output.
      return true;
    case OUTPUT_PS4:
#if defined(ADAPT_FEATURE_PS4_ARCADE_SIDECAR)
      if (configuredOutputMode == OUTPUT_PS5 && outputMode == OUTPUT_PS4)
        return ps_auth_dongle_has_provider_for_mode(OUTPUT_PS4);
#endif
      return (ps4OutputAllowsStoredKeys() &&
              (authStorageKeyStatus() & kPs4AuthStatusMask) != 0) ||
             ps_auth_dongle_has_provider_for_mode(OUTPUT_PS4);
    case OUTPUT_PS5:
      #if defined(ENABLE_OUTPUT_PS5)
      return ps_auth_dongle_has_provider_for_mode(OUTPUT_PS5);
      #else
      return false;
      #endif
    case OUTPUT_XBOXONE:
      #if !ADAPT_POLICY_EXPERIMENTAL_XBOXONE_OUTPUT
      return false;
      #else
      #ifdef ENABLE_EXPERIMENTAL_XBOXONE_OUTPUT
      if (xboxone_windows_multi_enabled()) return true;
      return xbone_auth_passthrough_authenticated() ||
             xbone_auth_passthrough_ready();
      #else
      return false;
      #endif
      #endif
    default:
      return true;
  }
}

bool authOutputModeCanRun(outputMode_t mode) {
  mode = canonicalizeOutputMode(mode);
  if (mode == OUTPUT_PS4) {
    // PS4 accepts unauthenticated controllers for the timeout grace window.
    return true;
  }
  if (mode == OUTPUT_PS5) {
    #if defined(ENABLE_OUTPUT_PS5)
    // PS5 output is part of the shared USB output matrix. Builds without an
    // auth provider can still enumerate locked so the UI can explain why
    // controls will not pass through.
    return true;
    #else
    return false;
    #endif
  }
  if (mode == OUTPUT_XBOXONE) {
    #if !ADAPT_POLICY_EXPERIMENTAL_XBOXONE_OUTPUT
    return false;
    #else
    #ifdef ENABLE_EXPERIMENTAL_XBOXONE_OUTPUT
    return true;
    #else
    return false;
    #endif
    #endif
  }
  return !authOutputModeRequiresAuth(mode) || authOutputModeHasProvider(mode);
}

bool authOutputModeShouldShowLock(outputMode_t mode) {
  return authOutputModeRequiresAuth(mode) && !authOutputModeHasProvider(mode);
}

bool authOutputModeShouldShowKey(outputMode_t mode) {
  return authOutputModeRequiresAuth(mode) && authOutputModeHasProvider(mode);
}
