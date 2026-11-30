#include "mixed_controller_settings.h"

#if ADAPT_POLICY_MIXED_RETRO_INPUT

#include "input_mixed_runtime_state.h"
#include "../../core/button_remap.h"
#include "../../core/controller_frame_state.h"
#include "../../core/controller_settings_state.h"
#include "../../core/device_runtime_state.h"
#include "../../core/remap_pairs.h"
#include "../../core/settings_store.h"
#include "../../core/turbo.h"
#include "../../output/output_runtime_state.h"

#include <cstring>

namespace {

struct MixedPortSettings {
  PerModeSettingsRecord settings{};
  uint8_t remaps[REMAP_MAX_BUTTONS] = {};
  bool hasRemaps = false;
  TurboController turbo;
};

MixedPortSettings portSettings[INPUT_MIXED_PORT_COUNT];

}  // namespace

void refreshMixedControllerSettings(bool resetRuntime) {
  if (!inputMixedModeActive()) return;
  for (uint8_t port = 0; port < INPUT_MIXED_PORT_COUNT; ++port) {
    auto& cache = portSettings[port];
    const DeviceEnum mode = inputMixedPortMode(port);
    readPerModeSettings(mode, cache.settings);
    readRemapsForPair(mode, configuredOutputMode, cache.remaps);
#ifdef ENABLE_INPUT_GAMECUBE
    // GameCube Z uses the Select source slot. Its default destination is R1
    // unless the per-mode preference keeps Select or a remap overrides it.
    constexpr uint8_t kSelectSlot = 11, kRightBumperSlot = 5;
    if (mode == RZORD_GAMECUBE && cache.settings.n64_z_mode == 0 &&
        cache.remaps[kSelectSlot] == kSelectSlot) {
      cache.remaps[kSelectSlot] = kRightBumperSlot;
    }
#endif
    cache.hasRemaps = false;
    for (uint8_t button = 0; button < REMAP_MAX_BUTTONS; ++button) {
      if (cache.remaps[button] != button) {
        cache.hasRemaps = true;
        break;
      }
    }
    cache.turbo.setInputMode(getTurboInputModeForDeviceMode(mode));
    uint8_t currentRates[TURBO_BTN_COUNT];
    cache.turbo.getAllRates(currentRates);
    if (std::memcmp(currentRates, cache.settings.turbo_rates, TURBO_BTN_COUNT) != 0) {
      cache.turbo.setAllRates(cache.settings.turbo_rates);
    } else if (resetRuntime) {
      cache.turbo.resetRuntimeState();
    }
  }
}

DeviceEnum mixedControllerMode(uint8_t port) {
  return inputMixedModeActive() && port < INPUT_MIXED_PORT_COUNT
      ? inputMixedPortMode(port) : deviceMode;
}

const PerModeSettingsRecord* mixedControllerSettings(uint8_t port) {
  return inputMixedModeActive() && port < INPUT_MIXED_PORT_COUNT
      ? &portSettings[port].settings : nullptr;
}

const PerModeSettingsRecord* mixedControllerFrameSettings(const controller_state_t& frame) {
  if (!inputMixedModeActive()) return nullptr;
  for (uint8_t port = 0; port < INPUT_MIXED_PORT_COUNT; ++port) {
    if (&frame == &controllerFrameConst(port)) return &portSettings[port].settings;
  }
  return nullptr;
}

const uint8_t* mixedControllerRemaps(uint8_t port) {
  if (!mixedControllerSettings(port)) return active_remaps;
  return portSettings[port].hasRemaps ? portSettings[port].remaps : nullptr;
}

TurboController& mixedControllerTurbo(uint8_t port) {
  return mixedControllerSettings(port) ? portSettings[port].turbo : turbo;
}

uint8_t mixedControllerTriggerMode(uint8_t port) {
  const auto* settings = mixedControllerSettings(port);
  return settings ? settings->trigger_mode : trigger_mode;
}

#endif
