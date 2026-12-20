#include "../product_config.h"
#include "button_remap.h"
#include "remap_pair_store.h"
#include "remap_pairs.h"
#include "../output/output_runtime_state.h"
#include "settings_store_per_mode_internal.h"
#include "turbo.h"

namespace {

PerModeSettingsRecord loadSettingsOrDefault(DeviceEnum mode, bool* found = nullptr) {
  PerModeSettingsRecord settings{};
  const bool hasSettings = readPerModeSettings(mode, settings);
  if (found != nullptr) {
    *found = hasSettings;
  }
  return settings;
}

}  // namespace

bool sanitizeTurboRatesForMode(DeviceEnum mode, uint8_t* turbo_rates) {
  bool allowed[TURBO_BTN_COUNT] = {false};
  const TurboButtonConfig& config = getTurboButtonConfig(getTurboInputModeForDeviceMode(mode));
  for (uint8_t i = 0; i < config.count; ++i) {
    if (config.indices[i] < TURBO_BTN_COUNT) {
      allowed[config.indices[i]] = true;
    }
  }

  bool changed = false;
  for (uint8_t i = 0; i < TURBO_BTN_COUNT; ++i) {
    uint8_t sanitized = static_cast<uint8_t>(sanitizeTurboRate(turbo_rates[i]));
    if (!allowed[i]) {
      sanitized = TURBO_OFF;
    }
    if (turbo_rates[i] != sanitized) {
      turbo_rates[i] = sanitized;
      changed = true;
    }
  }
  return changed;
}

void selectPerModeRemapSlot(DeviceEnum mode) {
  g_eeprom_remap_index = getPerModeRemapAddress(mode);
}

void saveTurboSettingsForMode(DeviceEnum mode, const uint8_t* rates) {
  if (!isConcreteModeForPerSettings(mode)) {
    return;
  }

  PerModeSettingsRecord settings = loadSettingsOrDefault(mode);
  for (uint8_t i = 0; i < TURBO_BTN_COUNT; ++i) {
    settings.turbo_rates[i] = static_cast<uint8_t>(sanitizeTurboRate(rates[i]));
  }
  sanitizePerModeSettings(mode, settings);
  writePerModeSettings(mode, settings);
}

void loadStoredTurboRatesForMode(DeviceEnum mode, uint8_t* turbo_rates) {
  PerModeSettingsRecord settings = loadSettingsOrDefault(mode);
  for (uint8_t i = 0; i < TURBO_BTN_COUNT; ++i) {
    turbo_rates[i] = settings.turbo_rates[i];
  }
  sanitizeTurboRatesForMode(mode, turbo_rates);
}

bool loadTurboRatesForMode(DeviceEnum mode, uint8_t* turbo_rates) {
  bool found = false;
  PerModeSettingsRecord settings = loadSettingsOrDefault(mode, &found);

  bool changed = !found;
  for (uint8_t i = 0; i < TURBO_BTN_COUNT; ++i) {
    turbo_rates[i] = settings.turbo_rates[i];
  }
  if (sanitizeTurboRatesForMode(mode, turbo_rates)) {
    changed = true;
  }
  if (changed && isConcreteModeForPerSettings(mode)) {
    for (uint8_t i = 0; i < TURBO_BTN_COUNT; ++i) {
      settings.turbo_rates[i] = turbo_rates[i];
    }
    sanitizePerModeSettings(mode, settings);
    writePerModeSettings(mode, settings);
  }
  return changed;
}

bool loadRemapsForMode(DeviceEnum mode) {
#ifdef PRODUCT_MODERN2JVS_BENCH
  if (mode == RZORD_USB) {
    readRemapsForPair(mode, configuredOutputMode, active_remaps);
    noteActiveRemapPair(mode, remapPairOutputFor(configuredOutputMode));
    return false;
  }
#endif
  bool found = false;
  PerModeSettingsRecord settings = loadSettingsOrDefault(mode, &found);

  bool changed = !found;
  // The record holds the 19 button entries; its directions stay themselves.
  uint8_t legacy[REMAP_MAX_BUTTONS];
  remapTableFromRecord(legacy, settings.remaps);
  if (sanitizeRemapValuesForMode(mode, legacy)) {
    changed = true;
  }
  bool legacyIsIdentity = true;
  for (uint8_t i = 0; i < REMAP_MAX_BUTTONS; ++i) {
    if (legacy[i] != i) legacyIsIdentity = false;
  }

  // Remaps belong to the input+output pair. A non-identity record copy is
  // newer than any pair (every pair save retires it): pre-pair firmware's
  // per-input set, or a direct record write. It applies, and once the output
  // is resolved it moves into the output in use and the copy is retired.
  const outputMode_t output = remapPairOutputFor(configuredOutputMode);
  const bool concrete = ADAPT_REMAPS_PER_OUTPUT && isConcreteModeForPerSettings(mode);
  if (!legacyIsIdentity || !concrete || !remapPairRead(mode, output, active_remaps)) {
    if (!legacyIsIdentity) {
      for (uint8_t i = 0; i < REMAP_MAX_BUTTONS; ++i) {
        active_remaps[i] = legacy[i];
      }
    } else {
      fillDefaultRemapsForOutput(output, active_remaps);
    }
  } else {
    sanitizeRemapValuesForMode(mode, active_remaps);
  }
#ifdef ENABLE_INPUT_DREAMCAST
  applyConnectedDreamcastTwinStickDefaults(mode, output, active_remaps);
#endif
  const bool moveLegacy = concrete && !legacyIsIdentity &&
                          remapPairOutputResolved(configuredOutputMode) &&
                          remapPairWrite(mode, output, legacy);
  for (uint8_t i = 0; i < REMAP_RECORD_BUTTONS; ++i) {
    settings.remaps[i] = moveLegacy ? i : legacy[i];
  }
  changed = changed || moveLegacy;
  noteActiveRemapPair(mode, output);

  if (changed && isConcreteModeForPerSettings(mode)) {
    sanitizePerModeSettings(mode, settings);
    writePerModeSettings(mode, settings);
  }
  return changed;
}
