#include "../product_config.h"
#include "remap_pairs.h"

#include <string.h>

#include "button_remap.h"
#include "device_runtime_state.h"
#ifdef ENABLE_INPUT_DREAMCAST
#include "deferred_mode_saves.h"
#include "../input/runtime/input_frame_runtime.h"
#endif
#include "remap_pair_store.h"
#include "settings_store.h"
#include "../output/output_capabilities.h"
#include "../output/output_runtime_state.h"
#if defined(ADAPT_CAP_ARCADE_MAPPING_SESSION)
#include "../features/usb2db15/usb2db15_action_bindings.h"
#endif

static_assert(REMAP_PAIR_BUTTONS == REMAP_MAX_BUTTONS, "remap pair width");
static_assert(REMAP_RECORD_BUTTONS == PER_MODE_REMAP_SIZE, "legacy remap width");
#if defined(ADAPT_CAP_DPAD_REMAP) && !ADAPT_REMAPS_PER_OUTPUT
#error "D-pad remap entries are stored only in remap pairs"
#endif

namespace {

bool loadedValid = false;
#ifdef PRODUCT_MODERN2JVS_BENCH
// The bench borrows the retail flash layout. Keep its remap profile in RAM
// across menu reopen, mode reload and serial edits, starting fresh at boot.
uint8_t benchRemaps[REMAP_MAX_BUTTONS];
bool benchRemapsSaved = false;
#endif
DeviceEnum loadedInput = RZORD_NONE;
outputMode_t loadedOutput = OUTPUT_MISTER;
#ifdef ENABLE_INPUT_DREAMCAST
bool loadedTwinStick = false;

bool dreamcastTwinStickConnected(DeviceEnum input) {
  if (input != RZORD_DREAMCAST || deviceMode != input) return false;
  for (uint8_t port = 0; port < inputPortCount(); ++port) {
    if (controllerFrameIsDreamcastTwinStick(inputFrameConst(port))) return true;
  }
  return false;
}
#endif

#if !ADAPT_REMAPS_PER_OUTPUT
void writeRecordRemaps(DeviceEnum input, const uint8_t (&remaps)[REMAP_MAX_BUTTONS]) {
  PerModeSettingsRecord settings{};
  readPerModeSettings(input, settings);
  remapTableToRecord(settings.remaps, remaps);
  sanitizePerModeSettings(input, settings);
  writePerModeSettings(input, settings);
}

#else
void retireLegacyRemaps(DeviceEnum input) {
  PerModeSettingsRecord settings{};
  if (!readPerModeSettings(input, settings) || remapRecordIsIdentity(settings.remaps)) return;
  for (uint8_t i = 0; i < REMAP_RECORD_BUTTONS; ++i) settings.remaps[i] = i;
  sanitizePerModeSettings(input, settings);
  writePerModeSettings(input, settings);
}
#endif

}  // namespace

outputMode_t remapPairOutputFor(outputMode_t selected) {
  outputMode_t mode = canonicalizeOutputMode(selected);
  if (mode == OUTPUT_AUTO) {
    mode = autoDetectState == AUTO_STATE_IDLE
        ? canonicalizeOutputMode(auto_detect_probe_output_mode(autoDetectProbeStage))
        : canonicalizeOutputMode(outputMode);
    // Auto never selects a MiSTer peripheral mode; those are PSX promotions.
    if (output_is_specialized_mister_psx_mode(mode)) mode = OUTPUT_MISTER;
  }
  return sanitizeRuntimeOutputMode(mode);
}

bool remapPairOutputResolved(outputMode_t selected) {
  return canonicalizeOutputMode(selected) != OUTPUT_AUTO ||
         autoDetectState != AUTO_STATE_IDLE;
}

bool sanitizeRemapValuesForMode(DeviceEnum mode, uint8_t* remaps) {
  bool changed = false;
  for (uint8_t i = 0; i < REMAP_MAX_BUTTONS; ++i) {
    if (!remapValueAllowed(mode, i, remaps[i])) {
      remaps[i] = i;
      changed = true;
    }
  }
  return changed;
}

#ifdef ENABLE_INPUT_DREAMCAST
void setDreamcastTwinStickDefaults(uint8_t* remaps, outputMode_t output) {
  if (dreamcastTwinStickModeIsEncoded(remaps[DREAMCAST_TWIN_STICK_MODE_SLOT])) return;
  output = remapPairOutputFor(output);
  if (!dreamcastTwinStickOutputSupportsRouting(output)) return;

  remaps[DREAMCAST_TWIN_STICK_MODE_SLOT] = dreamcastTwinStickModeEncoding(DPAD_MODE_BUTTONS);
  if (dreamcastTwinStickXInputOutput(output)) {
    // Keep any existing custom bindings from a pre-Twin Stick remap record.
    if (remaps[16] == 16) remaps[16] = 4;   // Up -> LB
    if (remaps[14] == 14) remaps[14] = 5;   // Down -> RB
    if (remaps[17] == 17) remaps[17] = 8;   // Left -> LS
    if (remaps[18] == 18) remaps[18] = 9;   // Right -> RS
    if (remaps[15] == 15) remaps[15] = 11;  // Pause -> Back
  }
}

void applyConnectedDreamcastTwinStickDefaults(DeviceEnum input, outputMode_t output,
                                               uint8_t* remaps) {
  if (dreamcastTwinStickConnected(input)) setDreamcastTwinStickDefaults(remaps, output);
}
#endif

void readRemapsForPair(DeviceEnum input, outputMode_t selected, uint8_t (&remaps)[REMAP_MAX_BUTTONS]) {
  fillDefaultRemapsForOutput(remapPairOutputFor(selected), remaps);
#ifdef PRODUCT_MODERN2JVS_BENCH
  if (input == RZORD_USB) {
    if (benchRemapsSaved) memcpy(remaps, benchRemaps, sizeof(benchRemaps));
    return;
  }
#endif
  if (!isConcreteModeForPerSettings(input)) return;
  // A non-identity legacy copy is newer than any pair (see loadRemapsForMode).
  PerModeSettingsRecord settings{};
  readPerModeSettings(input, settings);
  if (ADAPT_REMAPS_PER_OUTPUT && remapRecordIsIdentity(settings.remaps)) {
    remapPairRead(input, remapPairOutputFor(selected), remaps);
  } else {
    remapTableFromRecord(remaps, settings.remaps);
  }
  sanitizeRemapValuesForMode(input, remaps);
#ifdef ENABLE_INPUT_DREAMCAST
  applyConnectedDreamcastTwinStickDefaults(input, selected, remaps);
#endif
}

bool remapsFitForPair(DeviceEnum input, outputMode_t selected,
                      const uint8_t (&remaps)[REMAP_MAX_BUTTONS]) {
#if ADAPT_REMAPS_PER_OUTPUT
  if (!isConcreteModeForPerSettings(input)) return true;
  uint8_t sanitized[REMAP_MAX_BUTTONS];
  memcpy(sanitized, remaps, REMAP_MAX_BUTTONS);
  sanitizeRemapValuesForMode(input, sanitized);
  return remapPairCanWrite(input, remapPairOutputFor(selected), sanitized);
#else
  (void)input;
  (void)selected;
  (void)remaps;
  return true;
#endif
}

bool writeRemapsForPair(DeviceEnum input, outputMode_t selected,
                        const uint8_t (&remaps)[REMAP_MAX_BUTTONS]) {
  if (!isConcreteModeForPerSettings(input)) return false;
  uint8_t sanitized[REMAP_MAX_BUTTONS];
  memcpy(sanitized, remaps, REMAP_MAX_BUTTONS);
  sanitizeRemapValuesForMode(input, sanitized);
#ifdef PRODUCT_MODERN2JVS_BENCH
  if (input == RZORD_USB) {
    memcpy(benchRemaps, sanitized, sizeof(benchRemaps));
    benchRemapsSaved = true;
    return true;
  }
#endif
#if ADAPT_REMAPS_PER_OUTPUT
  if (!remapPairWrite(input, remapPairOutputFor(selected), sanitized)) return false;
  retireLegacyRemaps(input);
#else
  (void)selected;
  writeRecordRemaps(input, sanitized);
#endif
  return true;
}

void loadRemapsFromEEPROM() {
  readRemapsForPair(deviceMode, configuredOutputMode, active_remaps);
}

void writeRemapsToEEPROM() {
  (void)writeRemapsForPair(deviceMode, configuredOutputMode, active_remaps);
}

void saveRemapsToEEPROM() {
  writeRemapsToEEPROM();
}

void noteActiveRemapPair(DeviceEnum input, outputMode_t output) {
  loadedValid = true;
  loadedInput = input;
  loadedOutput = output;
#ifdef ENABLE_INPUT_DREAMCAST
  loadedTwinStick = dreamcastTwinStickConnected(input);
#endif
}

bool activeRemapPairIsStale(DeviceEnum input) {
  if (!loadedValid || loadedInput != input) return false;
  if (loadedOutput != remapPairOutputFor(configuredOutputMode)) return true;
#ifdef ENABLE_INPUT_DREAMCAST
  // A deferred single-row write still needs the live table. The same pair can
  // reload on a controller change after that write settles.
  return loadedTwinStick != dreamcastTwinStickConnected(input) && !deferredModeSavesHasPending();
#else
  return false;
#endif
}
