#include "../product_config.h"
#include "menu_jvs_analog.h"

#if defined(ADAPT_CAP_JVS_MASTER_INGRESS) && defined(ENABLE_INPUT_JVS) && \
    defined(ADAPT_FEATURE_OLED_DISPLAY)

#include <Arduino.h>
#include <stdio.h>
#include <string.h>

#include "../input/jvs/jvs_analog_config.h"
#include "../input/jvs/jvs_analog_wizard.h"
#include "../input/jvs/jvs_analog_layout.h"
#include "../input/jvs/jvs_analog_range_runtime.h"
#include "../input/jvs/jvs_cabinet_data.h"
#include "../input/jvs/jvs_host_runtime.h"
#include "../input/jvs/jvs_metadata_routing.h"
#include "../input/jvs/jvs_panel_layout.h"
#include "../platform/buzzer.h"
#include "../platform/display_runtime_state.h"
#include "menu_helpers.h"
#include "menu_jvs_driving_home.h"
#include "menu_jvs_panel.h"
#include "menu_ui_state.h"

namespace {

constexpr uint8_t kRootItemCount = 9;
constexpr uint8_t kVisibleRows = 7;
constexpr uint8_t kNeutralSampleCount = 9;
constexpr uint32_t kLiveRefreshMs = 100;

enum JvsAnalogPage : uint8_t {
  JVS_ANALOG_PAGE_ROOT = 0,
  JVS_ANALOG_PAGE_MONITOR,
  JVS_ANALOG_PAGE_NEUTRAL_PROMPT,
  JVS_ANALOG_PAGE_NEUTRAL_CAPTURE,
  JVS_ANALOG_PAGE_SWEEP,
  JVS_ANALOG_PAGE_REVIEW,
  JVS_ANALOG_PAGE_WIZARD,
  JVS_ANALOG_PAGE_SETUP,
  JVS_ANALOG_PAGE_CONTROLS,
  JVS_ANALOG_PAGE_PANEL,
};

JvsAnalogPage page = JVS_ANALOG_PAGE_ROOT;
JvsAnalogConfig workingConfig{};
JvsAnalogConfig beforeLearnConfig{};
uint8_t rootCursor = 0;
uint8_t rootScroll = 0;
uint16_t liveMinimum[JVS_ANALOG_CONFIG_CHANNELS] = {};
uint16_t liveMaximum[JVS_ANALOG_CONFIG_CHANNELS] = {};
uint16_t neutralSamples[JVS_ANALOG_CONFIG_CHANNELS][kNeutralSampleCount] = {};
uint8_t neutralSampleCount = 0;
uint32_t lastSampledSync = 0;
uint32_t lastRenderedAtMs = 0;
bool forceRedraw = true;
char wizardRows[8][22] = {};
uint8_t wizardRowsSeen = 0;
JvsAnalogWizard wizard{};
uint8_t wizardChannelChoice = 0xff;
bool wizardChoosingChannel = false;
bool wizardLostCabinet = false;
bool wizardWaitingForSync = false;
bool wizardNeutralStarted = false;
bool wizardFromQuick = false;
uint8_t setupCursor = 0;
JvsAnalogWizardResult wizardResult = JvsAnalogWizardResult::Accepted;
const char* holdSaveNotice = nullptr;
const char* setupNotice = nullptr;
bool cabinetReady();

uint8_t analogChannelCount() {
  const JvsHostState& state = getJvsHostState();
  return state.analog_channels < JVS_ANALOG_CONFIG_CHANNELS
      ? state.analog_channels
      : JVS_ANALOG_CONFIG_CHANNELS;
}

void clearScreen() {
  display.clear();
  memset(wizardRows, 0, sizeof(wizardRows));
  forceRedraw = true;
  lastRenderedAtMs = 0;
}

void resetLiveExtrema() {
  const JvsHostState& state = getJvsHostState();
  for (uint8_t channel = 0; channel < JVS_ANALOG_CONFIG_CHANNELS; ++channel) {
    const uint16_t value =
        channel < state.analog_channels ? state.analog_values[channel] : 0;
    liveMinimum[channel] = value;
    liveMaximum[channel] = value;
  }
  forceRedraw = true;
}

bool takeFreshSync() {
  const uint32_t syncCount = getJvsDebugSnapshot().synced_count;
  if (syncCount == 0 || syncCount == lastSampledSync) {
    return false;
  }
  lastSampledSync = syncCount;
  return true;
}

void updateLiveExtrema() {
  const JvsHostState& state = getJvsHostState();
  const uint8_t channels = analogChannelCount();
  for (uint8_t channel = 0; channel < channels; ++channel) {
    const uint16_t value = state.analog_values[channel];
    if (value < liveMinimum[channel]) liveMinimum[channel] = value;
    if (value > liveMaximum[channel]) liveMaximum[channel] = value;
  }
}

uint16_t medianSample(uint8_t channel) {
  uint16_t sorted[kNeutralSampleCount] = {};
  memcpy(sorted, neutralSamples[channel], sizeof(sorted));
  for (uint8_t i = 1; i < kNeutralSampleCount; ++i) {
    const uint16_t value = sorted[i];
    uint8_t j = i;
    while (j > 0 && sorted[j - 1] > value) {
      sorted[j] = sorted[j - 1];
      --j;
    }
    sorted[j] = value;
  }
  return sorted[kNeutralSampleCount / 2];
}

void beginNeutralCapture() {
  beforeLearnConfig = workingConfig;
  neutralSampleCount = 0;
  lastSampledSync = 0;
  memset(neutralSamples, 0, sizeof(neutralSamples));
  page = JVS_ANALOG_PAGE_NEUTRAL_CAPTURE;
  clearScreen();
}

void beginSweepFromNeutralSamples() {
  for (uint8_t channel = 0; channel < JVS_ANALOG_CONFIG_CHANNELS; ++channel) {
    const uint16_t center = medianSample(channel);
    workingConfig.center[channel] = center;
    workingConfig.minimum[channel] = center;
    workingConfig.maximum[channel] = center;
  }
  workingConfig.calibrated_mask = 0;
  workingConfig.expected_channels = getJvsBoardInfo().analog_channels;
  workingConfig.expected_bits = getJvsBoardInfo().analog_bits;
  workingConfig.board_id_crc =
      jvsAnalogBoardIdCrc(getJvsBoardInfo().io_id);
  workingConfig.format_version = JVS_ANALOG_CONFIG_FORMAT_VERSION;
  lastSampledSync = 0;
  page = JVS_ANALOG_PAGE_SWEEP;
  clearScreen();
}

void updateSweep() {
  if (!takeFreshSync()) {
    return;
  }
  const JvsHostState& state = getJvsHostState();
  const uint8_t channels = analogChannelCount();
  for (uint8_t channel = 0; channel < channels; ++channel) {
    const uint16_t value = state.analog_values[channel];
    if (value < workingConfig.minimum[channel]) {
      workingConfig.minimum[channel] = value;
    }
    if (value > workingConfig.maximum[channel]) {
      workingConfig.maximum[channel] = value;
    }
  }
}

void finalizeLearnedRanges() {
  const uint16_t minimumTravel =
      jvsAnalogMinimumTravel(workingConfig.expected_bits);
  workingConfig.calibrated_mask = 0;
  for (uint8_t channel = 0; channel < JVS_ANALOG_CONFIG_CHANNELS; ++channel) {
    const JvsAnalogTarget target =
        static_cast<JvsAnalogTarget>(workingConfig.target[channel]);
    if (target == JVS_ANALOG_TARGET_LT ||
        target == JVS_ANALOG_TARGET_RT) {
      const uint32_t lowTravel =
          static_cast<uint32_t>(workingConfig.center[channel]) -
          workingConfig.minimum[channel];
      const uint32_t highTravel =
          static_cast<uint32_t>(workingConfig.maximum[channel]) -
          workingConfig.center[channel];
      if (lowTravel > highTravel) {
        workingConfig.invert_mask |= static_cast<uint8_t>(1u << channel);
      } else {
        workingConfig.invert_mask &=
            static_cast<uint8_t>(~(1u << channel));
      }
    }

    if (jvsAnalogCapturedRangeUsable(
            target,
            (workingConfig.invert_mask & (1u << channel)) != 0,
            workingConfig.minimum[channel],
            workingConfig.center[channel],
            workingConfig.maximum[channel],
            minimumTravel)) {
      workingConfig.calibrated_mask |=
          static_cast<uint8_t>(1u << channel);
    }
  }
  page = JVS_ANALOG_PAGE_REVIEW;
  clearScreen();
}

uint8_t routeVariant(const JvsAnalogConfig& config, uint8_t channel) {
  const JvsAnalogTarget target =
      static_cast<JvsAnalogTarget>(config.target[channel]);
  if (target == JVS_ANALOG_TARGET_OFF ||
      target >= JVS_ANALOG_TARGET_COUNT) {
    return 0;
  }
  return static_cast<uint8_t>(
      1u + (static_cast<uint8_t>(target) - 1u) * 2u +
      ((config.invert_mask & (1u << channel)) != 0 ? 1u : 0u));
}

void setRouteVariant(uint8_t channel, uint8_t variant) {
  constexpr uint8_t kVariantCount =
      1u + (JVS_ANALOG_TARGET_COUNT - 1u) * 2u;
  variant %= kVariantCount;

  JvsAnalogTarget target = JVS_ANALOG_TARGET_OFF;
  bool inverted = false;
  if (variant != 0) {
    target = static_cast<JvsAnalogTarget>(1u + (variant - 1u) / 2u);
    inverted = ((variant - 1u) & 1u) != 0;
  }

  const JvsAnalogTarget previousTarget =
      static_cast<JvsAnalogTarget>(workingConfig.target[channel]);
  const bool previouslyInverted =
      (workingConfig.invert_mask & (1u << channel)) != 0;
  if (target != JVS_ANALOG_TARGET_OFF) {
    for (uint8_t other = 0; other < JVS_ANALOG_CONFIG_CHANNELS; ++other) {
      if (other != channel && workingConfig.target[other] == target) {
        workingConfig.target[other] = JVS_ANALOG_TARGET_OFF;
        workingConfig.calibrated_mask &=
            static_cast<uint8_t>(~(1u << other));
        workingConfig.invert_mask &=
            static_cast<uint8_t>(~(1u << other));
      }
    }
  }

  if (target != previousTarget || inverted != previouslyInverted) {
    workingConfig.calibrated_mask &=
        static_cast<uint8_t>(~(1u << channel));
  }
  workingConfig.target[channel] = static_cast<uint8_t>(target);
  if (inverted) {
    workingConfig.invert_mask |= static_cast<uint8_t>(1u << channel);
  } else {
    workingConfig.invert_mask &=
        static_cast<uint8_t>(~(1u << channel));
  }
  workingConfig.profile = JVS_ANALOG_PROFILE_CUSTOM;
  forceRedraw = true;
}

void cycleRoute(uint8_t channel, bool previous) {
  constexpr uint8_t kVariantCount =
      1u + (JVS_ANALOG_TARGET_COUNT - 1u) * 2u;
  uint8_t variant = routeVariant(workingConfig, channel);
  variant = previous
      ? static_cast<uint8_t>((variant + kVariantCount - 1u) % kVariantCount)
      : static_cast<uint8_t>((variant + 1u) % kVariantCount);
  setRouteVariant(channel, variant);
}

void exitWithoutSaving() {
  if (wizardFromQuick) {
    workingConfig = jvsAnalogGetConfig();
    page = JVS_ANALOG_PAGE_SETUP;
    clearScreen();
    return;
  }
  analogTestActive = false;
  analogTestInitialized = false;
  page = JVS_ANALOG_PAGE_ROOT;
  clearScreen();
  buzzer.playError();
}

const char* analogSaveProblem(const JvsAnalogConfig& config) {
  if (config.profile == JVS_ANALOG_PROFILE_LEGACY ||
      jvsAnalogLayout(config) == JvsAnalogLayout::Off) return nullptr;
  const auto& board = getJvsBoardInfo();
  const auto& state = getJvsHostState();
  const bool bound = config.calibrated_mask != 0 || config.expected_channels != 0 ||
      config.expected_bits != 0 || config.board_id_crc != 0;
  if (bound && (!cabinetReady() || config.expected_bits != board.analog_bits ||
      !jvsAnalogConfigMatchesBoard(config, board.io_id,
                                  state.analog_channels, board.analog_bits)))
    return "Need fresh JVS data";
  return nullptr;
}

bool saveAndExit() {
  if (const char* problem = analogSaveProblem(workingConfig)) {
    holdSaveNotice = problem;
    clearScreen();
    buzzer.playError();
    return false;
  }
  const JvsHostState& state = getJvsHostState();
  const JvsBoardInfo& board = getJvsBoardInfo();
  if (workingConfig.profile != JVS_ANALOG_PROFILE_LEGACY &&
      jvsAnalogLayout(workingConfig) != JvsAnalogLayout::Off &&
      cabinetReady() &&
      state.analog_channels != 0) {
    // The board's own channels, not the bus total (jvsAnalogConfigMatchesBoard).
    workingConfig.expected_channels = board.analog_channels;
    workingConfig.expected_bits = board.analog_bits;
    workingConfig.board_id_crc = jvsAnalogBoardIdCrc(board.io_id);
  }
  workingConfig.format_version = JVS_ANALOG_CONFIG_FORMAT_VERSION;
  jvsAnalogSanitize(workingConfig);
  jvsAnalogSaveConfig(workingConfig);
  if (wizardFromQuick) {
    page = JVS_ANALOG_PAGE_SETUP;
    setupCursor = jvsAnalogLayout(workingConfig) == JvsAnalogLayout::Joystick ? 2 : 1;
  } else {
    analogTestActive = false;
    analogTestInitialized = false;
    page = JVS_ANALOG_PAGE_ROOT;
  }
  clearScreen();
  buzzer.playSave();
  return true;
}

void initializeMenu() {
  holdSaveNotice = nullptr;
  setupNotice = nullptr;
  workingConfig = jvsAnalogGetConfig();
  jvsAnalogSanitize(workingConfig);
  rootCursor = 0;
  rootScroll = 0;
  page = JVS_ANALOG_PAGE_ROOT;
  lastSampledSync = 0;
  resetLiveExtrema();
  analogTestInitialized = true;
  clearScreen();
}

bool shouldRenderNow() {
  const uint32_t now = millis();
  if (!forceRedraw && now - lastRenderedAtMs < kLiveRefreshMs) {
    return false;
  }
  forceRedraw = false;
  lastRenderedAtMs = now;
  return true;
}

void printRootItem(uint8_t item, uint8_t row, bool selected) {
  char line[24] = {};
  if (item < 4) {
    const uint8_t channel = item;
    const JvsAnalogTarget target =
        static_cast<JvsAnalogTarget>(workingConfig.target[channel]);
    snprintf(line, sizeof(line), "A%u %s%s",
             channel, jvsAnalogTargetName(target),
             ((workingConfig.invert_mask & (1u << channel)) != 0 &&
              target != JVS_ANALOG_TARGET_OFF)
                 ? " Rev"
                 : "");
  } else {
    static const char* const actions[] = {
      "Monitor", "Learn Range", "Clear Range", "Cancel", "Save"
    };
    snprintf(line, sizeof(line), "%s", actions[item - 4]);
  }
  clearRow(row);
  printMenuCursorLine(display, row, selected, line);
}

void renderRoot() {
  if (!shouldRenderNow()) return;
  display.setFont(System5x7);
  display.set1X();
  printLeftMenuTitle(display, "Axis Diagnostics");
  for (uint8_t row = 0; row < kVisibleRows; ++row) {
    const uint8_t item = rootScroll + row;
    if (item < kRootItemCount) {
      printRootItem(item, row + 1, item == rootCursor);
    } else {
      clearRow(row + 1);
    }
  }
}

void renderMonitor() {
  updateLiveExtrema();
  if (!shouldRenderNow()) return;
  const JvsHostState& state = getJvsHostState();
  const JvsBoardInfo& board = getJvsBoardInfo();
  char line[24] = {};
  display.setFont(System5x7);
  display.set1X();
  snprintf(line, sizeof(line), "JVS Analog %u-bit", board.analog_bits);
  printLeftMenuTitle(display, line);
  display.setRow(1);
  display.setCol(0);
  clearRow(1);
  display.print(F("   NOW  MIN  MAX"));
  for (uint8_t channel = 0; channel < JVS_ANALOG_CONFIG_CHANNELS; ++channel) {
    display.setRow(channel + 2);
    display.setCol(0);
    clearRow(channel + 2);
    if (channel < state.analog_channels) {
      snprintf(line, sizeof(line), "A%u %04X %04X %04X",
               channel, state.analog_values[channel],
               liveMinimum[channel], liveMaximum[channel]);
      display.print(line);
    } else {
      snprintf(line, sizeof(line), "A%u ---- ---- ----", channel);
      display.print(line);
    }
  }
  display.setRow(6);
  display.setCol(0);
  clearRow(6);
  display.print(F("Nav=Reset"));
  display.setRow(7);
  display.setCol(0);
  clearRow(7);
  display.print(F("Select/Back=Exit"));
}

void renderNeutralPrompt() {
  if (!shouldRenderNow()) return;
  display.clear();
  display.setFont(System5x7);
  display.set1X();
  printLeftMenuTitle(display, "-- Range Learn --");
  display.setRow(2);
  display.print(F("Center wheel/sticks"));
  display.setRow(3);
  display.print(F("Release all pedals"));
  display.setRow(5);
  display.print(F("Keep controls still"));
  display.setRow(6);
  display.print(F("Select = sample"));
  display.setRow(7);
  display.print(F("Back = cancel"));
}

void renderNeutralCapture() {
  if (takeFreshSync() && neutralSampleCount < kNeutralSampleCount) {
    const JvsHostState& state = getJvsHostState();
    for (uint8_t channel = 0; channel < JVS_ANALOG_CONFIG_CHANNELS; ++channel) {
      neutralSamples[channel][neutralSampleCount] =
          channel < state.analog_channels ? state.analog_values[channel] : 0;
    }
    ++neutralSampleCount;
    forceRedraw = true;
    if (neutralSampleCount >= kNeutralSampleCount) {
      beginSweepFromNeutralSamples();
      return;
    }
  }

  if (!shouldRenderNow()) return;
  char line[24] = {};
  display.clear();
  display.setFont(System5x7);
  display.set1X();
  printLeftMenuTitle(display, "-- Range Learn --");
  display.setRow(2);
  display.print(F("Hold controls still"));
  display.setRow(4);
  snprintf(line, sizeof(line), "Samples %u/%u",
           neutralSampleCount, kNeutralSampleCount);
  display.print(line);
  display.setRow(7);
  display.print(F("Back = cancel"));
}

void renderSweep() {
  updateSweep();
  if (!shouldRenderNow()) return;
  char line[24] = {};
  display.setFont(System5x7);
  display.set1X();
  printLeftMenuTitle(display, "Sweep full travel");
  for (uint8_t channel = 0; channel < JVS_ANALOG_CONFIG_CHANNELS; ++channel) {
    display.setRow(channel + 1);
    display.setCol(0);
    clearRow(channel + 1);
    snprintf(line, sizeof(line), "A%u %04X - %04X",
             channel, workingConfig.minimum[channel],
             workingConfig.maximum[channel]);
    display.print(line);
  }
  display.setRow(6);
  display.setCol(0);
  clearRow(6);
  display.print(F("Select = review"));
  display.setRow(7);
  display.setCol(0);
  clearRow(7);
  display.print(F("Back = discard"));
}

void renderReview() {
  if (!shouldRenderNow()) return;
  char line[24] = {};
  display.clear();
  display.setFont(System5x7);
  display.set1X();
  printLeftMenuTitle(display, "-- Range Review --");
  for (uint8_t channel = 0; channel < JVS_ANALOG_CONFIG_CHANNELS; ++channel) {
    const JvsAnalogTarget target =
        static_cast<JvsAnalogTarget>(workingConfig.target[channel]);
    const bool calibrated =
        (workingConfig.calibrated_mask & (1u << channel)) != 0;
    snprintf(line, sizeof(line), "A%u %-3s %s",
             channel, jvsAnalogTargetName(target),
             target == JVS_ANALOG_TARGET_OFF
                 ? "Off"
                 : (calibrated ? "OK" : "Low travel"));
    display.setRow(channel + 1);
    display.print(line);
  }
  display.setRow(6);
  display.print(F("Select = use ranges"));
  display.setRow(7);
  display.print(F("Back = discard"));
}

void cancelWizard() {
  if (wizardFromQuick) {
    exitWithoutSaving();
    return;
  }
  workingConfig = beforeLearnConfig;
  page = JVS_ANALOG_PAGE_ROOT;
  clearScreen();
  buzzer.playMenuNav();
}

bool cabinetReady() {
  return jvsCabinetDataFresh(getJvsBoardInfo(), isJvsHostSyncedRecently(250));
}

bool wizardCabinetReady() {
  const auto& state = getJvsHostState();
  const auto& board = getJvsBoardInfo();
  return cabinetReady() && state.analog_channels >= 2 &&
         JvsAnalogWizard::supportsPrecision(board.analog_bits);
}

void wizardLine(uint8_t row, const char* text) {
  wizardRowsSeen |= static_cast<uint8_t>(1u << row);
  if (strcmp(wizardRows[row], text) == 0) return;
  if (row == 0) {
    printLeftMenuTitle(display, text);
    snprintf(wizardRows[row], sizeof(wizardRows[row]), "%s", text);
    return;
  }
  const size_t previousLength = strlen(wizardRows[row]);
  const size_t length = strlen(text);
  if (text[0] == kMenuCursorMark || wizardRows[row][0] == kMenuCursorMark) {
    // A selected row is a full-width bar; redraw the whole row.
    clearRow(row);
    printMenuCursorLine(display, row, text[0] == kMenuCursorMark, text + 1);
    snprintf(wizardRows[row], sizeof(wizardRows[row]), "%s", text);
    return;
  }
  display.setRow(row);
  display.setCol(0);
  display.print(text);
  // Erase only the old text's tail, without blanking the panel between frames.
  for (size_t column = length; column < previousLength; ++column) display.print(' ');
  snprintf(wizardRows[row], sizeof(wizardRows[row]), "%s", text);
}

void beginWizardFrame() {
  wizardRowsSeen = 0;
  display.setFont(System5x7);
  display.set1X();
}

void endWizardFrame() {
  for (uint8_t row = 0; row < 8; ++row) {
    if (!(wizardRowsSeen & (1u << row))) wizardLine(row, "");
  }
}

bool beginAnalogWizard(JvsAnalogLayout layout) {
  const auto& board = getJvsBoardInfo();
  if (layout == JvsAnalogLayout::Off) {
    wizard = {};
    wizard.layout = JvsAnalogLayout::Off;
    wizard.config = jvsAnalogDefaultConfig();
    jvsAnalogApplyPreset(wizard.config, JVS_ANALOG_PROFILE_DIGITAL);
    wizard.phase = JvsAnalogWizardPhase::Review;
  } else if (!wizardCabinetReady() || !wizard.begin(layout, board.io_id,
                 board.analog_channels, board.analog_bits)) return false;
  wizardChoosingChannel = wizardLostCabinet = false;
  wizardWaitingForSync = false;
  wizardNeutralStarted = false;
  wizardResult = JvsAnalogWizardResult::Accepted;
  lastSampledSync = getJvsDebugSnapshot().synced_count;
  page = JVS_ANALOG_PAGE_WIZARD;
  clearScreen();
  buzzer.playMenuEnter();
  return true;
}

void renderWizard(bool select, bool next, bool back) {
  const auto& state = getJvsHostState();
  const auto& board = getJvsBoardInfo();
  const bool off = wizard.layout == JvsAnalogLayout::Off;
  bool waiting = !off && !cabinetReady();
  if (waiting) {
    if (!wizardWaitingForSync) {
      // Retain completed controls, but never combine a pending capture across
      // a data gap or let a stale channel choice survive transport recovery.
      wizard.samples = wizard.candidates = 0;
      wizard.resetExtrema();
      wizardChoosingChannel = false;
      wizardResult = JvsAnalogWizardResult::Accepted;
      forceRedraw = true;
    }
    wizardWaitingForSync = true;
    lastSampledSync = getJvsDebugSnapshot().synced_count;
  } else if (!off && wizardWaitingForSync) {
    waiting = getJvsDebugSnapshot().synced_count == lastSampledSync;
    if (!waiting) {
      wizardWaitingForSync = false;
      forceRedraw = true;
    }
  }
  if (!off && !waiting && (wizard.config.expected_bits != board.analog_bits ||
      !jvsAnalogConfigMatchesBoard(
        wizard.config, board.io_id, state.analog_channels, board.analog_bits))) {
    wizardLostCabinet = true;
  }
  if (back || (next && !wizardChoosingChannel) ||
      (wizardLostCabinet && (select || next))) {
    cancelWizard();
    return;
  }
  const auto previousPhase = wizard.phase;
  if (!wizardLostCabinet && !waiting &&
      (wizard.phase != JvsAnalogWizardPhase::Neutral || wizardNeutralStarted) &&
      takeFreshSync()) wizard.sample(state.analog_values);
  if (previousPhase != wizard.phase) {
    // The event finishing rest capture cannot also confirm its next screen.
    select = false;
    wizardResult = JvsAnalogWizardResult::Accepted;
    clearScreen();
  }
  if (!wizardLostCabinet && !waiting && wizardChoosingChannel) {
    if (next) {
      do { wizardChannelChoice = (wizardChannelChoice + 1u) % 5u; }
      while (wizardChannelChoice < 4 &&
             !(wizard.candidates & (1u << wizardChannelChoice)));
      forceRedraw = true;
    }
    if (select && wizardChannelChoice == 4) {
      cancelWizard();
      return;
    }
  }
  if (!wizardLostCabinet && !waiting && select) {
    if (wizard.phase == JvsAnalogWizardPhase::Neutral && !wizardNeutralStarted) {
      wizardNeutralStarted = true;
      lastSampledSync = getJvsDebugSnapshot().synced_count;
      forceRedraw = true;
    }
    if (wizard.phase == JvsAnalogWizardPhase::Review) {
      workingConfig = wizard.config;
      saveAndExit();
      return;
    }
    if (wizard.phase == JvsAnalogWizardPhase::Control) {
      wizardResult = wizard.accept(state.analog_values,
          wizardChoosingChannel ? wizardChannelChoice : 0xff);
      if (wizardResult == JvsAnalogWizardResult::Accepted) {
        wizardChoosingChannel = false;
        buzzer.playMenuEnter();
      } else if (wizardResult == JvsAnalogWizardResult::Ambiguous) {
        wizardChoosingChannel = true;
        wizardChannelChoice = 0;
        while (!(wizard.candidates & (1u << wizardChannelChoice))) ++wizardChannelChoice;
        buzzer.playError();
      } else {
        wizardChoosingChannel = false;
        buzzer.playError();
      }
      clearScreen();
    }
  }
  if (!shouldRenderNow()) return;
  beginWizardFrame();
  wizardLine(0, "-- Analog Setup --");
  if (wizardLostCabinet) {
    wizardLine(2, "Cabinet data changed");
    wizardLine(3, "Setup discarded");
    wizardLine(7, "Select/Nav = back");
  } else if (waiting) {
    wizardLine(2, "Waiting for JVS data");
    wizardLine(3, "Check JVS connection");
    wizardLine(7, "Nav = cancel");
  } else if (wizardChoosingChannel) {
    wizardLine(1, "Multiple axes: choose");
    char line[24];
    for (uint8_t i = 0; i < 4; ++i) {
      if (!(wizard.candidates & (1u << i))) continue;
      snprintf(line, sizeof(line), "%cA%u %04X", wizardChannelChoice == i ? kMenuCursorMark : ' ',
               i, state.analog_values[i]);
      wizardLine(i + 2, line);
    }
    wizardLine(6, wizardChannelChoice == 4 ? "\x1f" "Cancel" : " Cancel");
    wizardLine(7, "Nav=next Select=use");
  } else if (wizard.phase == JvsAnalogWizardPhase::Neutral) {
    wizardLine(2, wizard.layout == JvsAnalogLayout::WheelPedals ? "Center wheel" : "Center stick");
    wizardLine(3, wizard.layout == JvsAnalogLayout::WheelPedals ? "Release both pedals" : "Keep stick still");
    wizardLine(5, wizardNeutralStarted ? "Reading rest position" : "Select = continue");
    wizardLine(7, "Nav = cancel");
  } else if (wizard.phase == JvsAnalogWizardPhase::Review) {
    wizardLine(1, off ? "Auto ready" :
        wizard.layout == JvsAnalogLayout::WheelPedals ? "Wheel + Pedals ready" : "Joystick X/Y ready");
    char line[24];
    for (uint8_t i = 0; !off && i < 4; ++i) {
      const auto target = static_cast<JvsAnalogTarget>(wizard.config.target[i]);
      const char* role = target == JVS_ANALOG_TARGET_LX
          ? (wizard.layout == JvsAnalogLayout::WheelPedals ? "Wheel" : "Stick X")
          : target == JVS_ANALOG_TARGET_LY ? "Stick Y"
          : target == JVS_ANALOG_TARGET_RT ? "Gas"
          : target == JVS_ANALOG_TARGET_LT ? "Brake" : "Unused";
      snprintf(line, sizeof(line), "A%u %s", i, role);
      wizardLine(i + 2, line);
    }
    if (off) {
      wizardLine(2, "Home finds the panel");
      wizardLine(3, "Digital inputs work");
      wizardLine(4, "Analog axes centered");
    }
    wizardLine(6, "Select = save");
    wizardLine(7, "Nav = discard");
  } else {
    wizardLine(2, wizard.prompt());
    wizardLine(3, "Sweep full travel");
    if (wizardResult == JvsAnalogWizardResult::NoMovement) wizardLine(5, "Move control farther");
    if (wizardResult == JvsAnalogWizardResult::AlreadyUsed) wizardLine(5, "Use a different axis");
    if (wizardResult == JvsAnalogWizardResult::WrongDirection) wizardLine(5, "Sweep both directions");
    wizardLine(6, "Select = done");
    wizardLine(7, "Nav = cancel");
  }
  endWizardFrame();
}

constexpr uint8_t kSetupItemCount = 6;

void saveLearnedRanges() {
  const auto& saved = jvsAnalogGetConfig();
  const auto& state = getJvsHostState();
  const auto& source = getJvsBoardInfoForPlayer(0);
  uint8_t buses[4] = {0xff, 0xff, 0xff, 0xff};
  bool sourceMatches = source.id_received && source.function_check_received &&
      source.io_id[0] && source.analog_bits == saved.expected_bits &&
      jvsAnalogConfigMatchesBoard(saved, source.io_id, state.analog_channels, source.analog_bits) &&
      state.player_devices[0] < JVS_ROUTING_MAX_DEVICES;
  for (uint8_t channel = 0; channel < analogChannelCount(); ++channel) {
    buses[channel] = jvsRoutingConfiguredAnalogChannel(0, channel,
        state.player_devices, state.players, state.analog_devices, state.analog_channels);
    if (saved.target[channel] != JVS_ANALOG_TARGET_OFF &&
        (buses[channel] == JVS_ROUTING_INVALID_SOURCE ||
         state.analog_devices[buses[channel]] != state.player_devices[0]))
      sourceMatches = false;
  }
  JvsAnalogConfig learned{};
  if (saved.profile == JVS_ANALOG_PROFILE_LEGACY ||
      jvsAnalogLayout(saved) == JvsAnalogLayout::Off) {
    setupNotice = "No new learned ranges";
    buzzer.playMenuNav();
  } else if (!cabinetReady() || analogSaveProblem(saved) || !sourceMatches) {
    setupNotice = "Need fresh JVS data";
    buzzer.playError();
  } else if (!jvsCopyLearnedAnalogRanges(0, source, buses, learned)) {
    setupNotice = "No new learned ranges";
    buzzer.playMenuNav();
  } else {
    jvsAnalogSaveConfig(learned);
    workingConfig = learned;
    setupNotice = "Learned ranges saved";
    buzzer.playSave();
  }
  forceRedraw = true;
}

void renderAnalogSetup(bool select, bool next, bool back) {
  if (next) {
    setupNotice = nullptr;
    setupCursor = (setupCursor + 1u) % kSetupItemCount;
    forceRedraw = true;
    buzzer.playMenuNav();
  }
  if (back || (select && setupCursor == kSetupItemCount - 1)) {
    closeJvsAnalogWizard();
    clearScreen();
    return;
  }
  if (select) {
    if (setupCursor < 3) {
      const auto layout = setupCursor == 0 ? JvsAnalogLayout::Off :
          setupCursor == 1 ? JvsAnalogLayout::WheelPedals : JvsAnalogLayout::Joystick;
      if (beginAnalogWizard(layout)) return;
      buzzer.playError();
      forceRedraw = true;
    } else if (setupCursor == 3) {
      page = JVS_ANALOG_PAGE_CONTROLS;
      clearScreen();
      return;
    } else saveLearnedRanges();
  }
  if (!shouldRenderNow()) return;
  beginWizardFrame();
  wizardLine(0, "-- Analog Setup --");
  const auto& config = jvsAnalogGetConfig();
  const auto& state = getJvsHostState();
  const auto& board = getJvsBoardInfo();
  const auto layout = jvsAnalogLayout(config);
  char line[24];
  snprintf(line, sizeof(line), "Now: %s", jvsAnalogLayoutName(layout));
  const bool selectedAnalog = setupCursor == 1 || setupCursor == 2;
  if (setupNotice) wizardLine(1, setupNotice);
  else if (selectedAnalog && !cabinetReady()) wizardLine(1, "No cabinet data");
  else if (selectedAnalog && !JvsAnalogWizard::supportsPrecision(board.analog_bits)) {
    snprintf(line, sizeof(line), "Unsupported ADC: %u", board.analog_bits);
    wizardLine(1, line);
  }
  else if (selectedAnalog && state.analog_channels < (setupCursor == 1 ? 3 : 2))
    wizardLine(1, "Not enough axes");
  else if (layout != JvsAnalogLayout::Off && config.profile != JVS_ANALOG_PROFILE_LEGACY &&
      jvsCabinetRejectsMapping(board, isJvsHostSyncedRecently(250), jvsAnalogConfigMatchesBoard(
          config, board.io_id, state.analog_channels, board.analog_bits)))
    wizardLine(1, "Recalibrate axes");
  else wizardLine(1, line);
  static const char* const labels[kSetupItemCount] = {
    "Auto", "Wheel + Pedals", "Joystick X/Y", "Test Controls", "Save learned ranges", "Back"
  };
  const uint8_t first = setupCursor < 5 ? 0 : setupCursor - 4;
  for (uint8_t i = first; i < kSetupItemCount && i < first + 5; ++i) {
    snprintf(line, sizeof(line), "%c%s", i == setupCursor ? kMenuCursorMark : ' ', labels[i]);
    wizardLine(i - first + 2, line);
  }
  wizardLine(7, "Nav=next Select=open");
  endWizardFrame();
}

void renderControls(bool select, bool next) {
  if (next) {
    page = JVS_ANALOG_PAGE_SETUP;
    clearScreen();
    return;
  }
  if (select) {
    openJvsPanelLearning();
    page = JVS_ANALOG_PAGE_PANEL;
    clearScreen();
    return;
  }
  if (!shouldRenderNow()) return;
  beginWizardFrame();
  wizardLine(0, "-- Test Controls --");
  const auto& state = getJvsHostState();
  const auto& board = getJvsBoardInfo();
  const auto& config = jvsEffectiveAnalogConfig(0);
  if (!cabinetReady()) wizardLine(2, "No cabinet data");
  else {
    const auto layout = jvsAnalogLayout(config);
    const bool matched = config.profile == JVS_ANALOG_PROFILE_LEGACY || jvsAnalogConfigMatchesBoard(config, board.io_id,
        state.analog_channels, board.analog_bits);
    char line[24];
    wizardLine(1, matched ? jvsAnalogLayoutName(layout) : "Setup needed");
    for (uint8_t player = 0; player < state.players && player < 2; ++player) {
      snprintf(line, sizeof(line), "P%u Dir:%X Btn:%03X", player + 1,
          (state.sw_state0[player] >> 2) & 0xf,
          jvsPanelPushMask(state.sw_state0[player], state.sw_state1[player]));
      wizardLine(2 + player, line);
    }
    if (matched && layout == JvsAnalogLayout::WheelPedals) {
      jvs_driving_home::Values values;
      if (jvs_driving_home::read(config, board.io_id, state.analog_channels,
                               board.analog_bits, state.analog_values, values)) {
        snprintf(line, sizeof(line), "Wheel %+d%%", jvs_driving_home::steeringPercent(values.steering));
        wizardLine(4, line);
        snprintf(line, sizeof(line), "Gas %u%% Brake %u%%", values.gas * 100u / 255u, values.brake * 100u / 255u);
        wizardLine(5, values.learned ? line : "Calibration needed");
      }
    } else if (matched && layout == JvsAnalogLayout::Joystick) {
      for (uint8_t axis = 0; axis < 2; ++axis) {
        bool valid = false;
        int value = 0;
        for (uint8_t channel = 0; channel < analogChannelCount(); ++channel) {
          if (config.target[channel] != (axis ? JVS_ANALOG_TARGET_LY : JVS_ANALOG_TARGET_LX)) continue;
          valid = jvsAnalogChannelCalibrationUsable(config, channel, jvsAnalogMinimumTravel(board.analog_bits));
          if (valid) value = jvs_driving_home::steeringPercent(jvsAnalogMapBipolar(
              state.analog_values[channel], config.minimum[channel], config.center[channel],
              config.maximum[channel], (config.invert_mask & (1u << channel)) != 0));
        }
        snprintf(line, sizeof(line), "Stick %c %+d%%", axis ? 'Y' : 'X', value);
        wizardLine(4 + axis, valid ? line : "Calibration needed");
      }
    }
    snprintf(line, sizeof(line), "Coin %02X Service %u", state.coin_state,
        (state.sw_state0[0] >> 6) & 1u);
    wizardLine(6, line);
  }
  wizardLine(7, "Select=Learn Nav=Back");
  endWizardFrame();
}

void moveRootCursor(bool previous) {
  rootCursor = previous
      ? static_cast<uint8_t>(
            (rootCursor + kRootItemCount - 1u) % kRootItemCount)
      : static_cast<uint8_t>((rootCursor + 1u) % kRootItemCount);
  if (rootCursor < rootScroll) {
    rootScroll = rootCursor;
  } else if (rootCursor >= rootScroll + kVisibleRows) {
    rootScroll = rootCursor - kVisibleRows + 1u;
  }
  forceRedraw = true;
  buzzer.playMenuNav();
}

void activateRootItem(bool previous) {
  if (rootCursor < 4) {
    cycleRoute(rootCursor, previous);
    buzzer.playMenuNav();
    return;
  }

  switch (rootCursor) {
    case 4:
      resetLiveExtrema();
      page = JVS_ANALOG_PAGE_MONITOR;
      clearScreen();
      buzzer.playMenuEnter();
      break;
    case 5:
      page = JVS_ANALOG_PAGE_NEUTRAL_PROMPT;
      clearScreen();
      buzzer.playMenuEnter();
      break;
    case 6:
      workingConfig.calibrated_mask = 0;
      forceRedraw = true;
      buzzer.playSave();
      break;
    case 7:
      exitWithoutSaving();
      break;
    case 8:
      saveAndExit();
      break;
    default:
      break;
  }
}

}  // namespace

void openJvsAnalogWizard() {
  analogTestActive = true;
  initializeMenu();
  beforeLearnConfig = workingConfig;
  wizardFromQuick = true;
  setupCursor = jvsAnalogLayout(workingConfig) == JvsAnalogLayout::Joystick ? 2 : 1;
  page = JVS_ANALOG_PAGE_SETUP;
}

void openJvsAnalogDiagnostics() {
  analogTestActive = true;
  initializeMenu();
  wizardFromQuick = false;
}

void closeJvsAnalogWizard() {
  holdSaveNotice = nullptr;
  setupNotice = nullptr;
  wizardFromQuick = false;
  analogTestActive = false;
  analogTestInitialized = false;
  jvsPanelActive = false;
  jvsPanelInitialized = false;
}

bool finishJvsAnalogMenuForHold(bool save) {
  if (!analogTestActive) return true;
  if (!save) { closeJvsAnalogWizard(); return true; }
  if (!analogTestInitialized) initializeMenu();
  const char* problem = nullptr;
  if (jvsPanelActive && !finishJvsPanelMenuForHold(true)) return false;
  if (page == JVS_ANALOG_PAGE_WIZARD) {
    const auto& board = getJvsBoardInfo();
    const auto& state = getJvsHostState();
    if (wizard.phase != JvsAnalogWizardPhase::Review)
      problem = "Complete setup first";
    else if (wizardLostCabinet || (wizard.layout != JvsAnalogLayout::Off &&
        (wizardWaitingForSync || !wizardCabinetReady() ||
         wizard.config.expected_bits != board.analog_bits ||
         !jvsAnalogConfigMatchesBoard(wizard.config, board.io_id,
                                     state.analog_channels, board.analog_bits))))
      problem = "Need fresh JVS data";
    if (!problem) {
      workingConfig = wizard.config;
      if (!saveAndExit()) { renderJvsAnalogMenu(false, false, {}); return false; }
    }
  } else if (page == JVS_ANALOG_PAGE_NEUTRAL_PROMPT ||
             page == JVS_ANALOG_PAGE_NEUTRAL_CAPTURE) {
    problem = "Complete range first";
  } else if (page == JVS_ANALOG_PAGE_SWEEP || page == JVS_ANALOG_PAGE_REVIEW) {
    const auto& board = getJvsBoardInfo();
    const auto& state = getJvsHostState();
    if (!cabinetReady() || workingConfig.expected_channels != state.analog_channels ||
        workingConfig.expected_bits != board.analog_bits ||
        workingConfig.board_id_crc != jvsAnalogBoardIdCrc(board.io_id))
      problem = "Need fresh JVS data";
    else {
      if (page == JVS_ANALOG_PAGE_SWEEP) { updateSweep(); finalizeLearnedRanges(); }
      for (uint8_t channel = 0; channel < JVS_ANALOG_CONFIG_CHANNELS; ++channel)
        if (workingConfig.target[channel] != JVS_ANALOG_TARGET_OFF &&
            !jvsAnalogChannelCalibrationUsable(workingConfig, channel,
                jvsAnalogMinimumTravel(workingConfig.expected_bits)))
          problem = "Complete range first";
      if (!problem && !saveAndExit()) { renderJvsAnalogMenu(false, false, {}); return false; }
    }
  } else if (page == JVS_ANALOG_PAGE_ROOT || page == JVS_ANALOG_PAGE_MONITOR) {
    if (!saveAndExit()) { renderJvsAnalogMenu(false, false, {}); return false; }
  }
  if (problem) {
    holdSaveNotice = problem;
    clearScreen();
    renderJvsAnalogMenu(false, false, {});
    buzzer.playError();
    return false;
  }
  closeJvsAnalogWizard();
  return true;
}

void renderJvsAnalogMenu(bool selectJustPressed, bool navigateJustPressed,
                         const MenuControllerInput& controllerInput) {
  if (!analogTestInitialized) {
    initializeMenu();
  }
  if (holdSaveNotice) {
    if (selectJustPressed || controllerInput.aJust) {
      holdSaveNotice = nullptr;
      clearScreen();
      return;
    }
    if (navigateJustPressed || controllerInput.bJust) {
      closeJvsAnalogWizard();
      return;
    }
    beginWizardFrame();
    wizardLine(0, "-- Save paused --");
    wizardLine(2, holdSaveNotice);
    wizardLine(5, "Select = continue");
    wizardLine(7, "Nav = cancel");
    endWizardFrame();
    return;
  }

  if (page == JVS_ANALOG_PAGE_SETUP) {
    renderAnalogSetup(selectJustPressed || controllerInput.aJust,
                  navigateJustPressed, controllerInput.bJust);
    return;
  }
  if (page == JVS_ANALOG_PAGE_CONTROLS) {
    renderControls(selectJustPressed, navigateJustPressed);
    return;
  }
  if (page == JVS_ANALOG_PAGE_PANEL) {
    renderJvsPanelMenu(selectJustPressed, navigateJustPressed, controllerInput);
    if (!jvsPanelActive) {
      page = JVS_ANALOG_PAGE_CONTROLS;
      clearScreen();
    }
    return;
  }

  // Axis directions can become menu directions while calibrating. Only real
  // confirmation/back buttons and the adapter's Select/Nav buttons control it.
  if (page == JVS_ANALOG_PAGE_WIZARD) {
    renderWizard(selectJustPressed || controllerInput.aJust,
                 navigateJustPressed, controllerInput.bJust);
    return;
  }

  const bool select =
      selectJustPressed || controllerInput.aJust ||
      controllerInput.rightJust;
  const bool back = controllerInput.bJust;
  const bool next = navigateJustPressed || controllerInput.downJust;
  const bool previous = controllerInput.upJust;

  switch (page) {
    case JVS_ANALOG_PAGE_ROOT:
      if (back) {
        exitWithoutSaving();
        return;
      }
      if (next) moveRootCursor(false);
      if (previous) moveRootCursor(true);
      if (select) activateRootItem(false);
      if (controllerInput.leftJust) activateRootItem(true);
      if (holdSaveNotice) { renderJvsAnalogMenu(false, false, {}); return; }
      if (!analogTestActive) return;
      if (page != JVS_ANALOG_PAGE_ROOT) return;
      renderRoot();
      break;

    case JVS_ANALOG_PAGE_MONITOR:
      if (select || back) {
        page = JVS_ANALOG_PAGE_ROOT;
        clearScreen();
        buzzer.playMenuNav();
        return;
      } else if (next || previous || controllerInput.leftJust) {
        resetLiveExtrema();
        buzzer.playMenuNav();
      }
      renderMonitor();
      break;

    case JVS_ANALOG_PAGE_NEUTRAL_PROMPT:
      if (back) {
        page = JVS_ANALOG_PAGE_ROOT;
        clearScreen();
        return;
      } else if (select) {
        beginNeutralCapture();
        return;
      }
      renderNeutralPrompt();
      break;

    case JVS_ANALOG_PAGE_NEUTRAL_CAPTURE:
      if (back) {
        workingConfig = beforeLearnConfig;
        page = JVS_ANALOG_PAGE_ROOT;
        clearScreen();
        return;
      } else {
        renderNeutralCapture();
      }
      break;

    case JVS_ANALOG_PAGE_SWEEP:
      if (back) {
        workingConfig = beforeLearnConfig;
        page = JVS_ANALOG_PAGE_ROOT;
        clearScreen();
        return;
      } else if (select) {
        finalizeLearnedRanges();
        return;
      }
      renderSweep();
      break;

    case JVS_ANALOG_PAGE_REVIEW:
      if (back) {
        workingConfig = beforeLearnConfig;
        page = JVS_ANALOG_PAGE_ROOT;
        clearScreen();
        return;
      } else if (select) {
        page = JVS_ANALOG_PAGE_ROOT;
        rootCursor = kRootItemCount - 1;
        rootScroll = kRootItemCount - kVisibleRows;
        clearScreen();
        buzzer.playSave();
        return;
      }
      renderReview();
      break;
    case JVS_ANALOG_PAGE_WIZARD:
    case JVS_ANALOG_PAGE_SETUP:
    case JVS_ANALOG_PAGE_CONTROLS:
    case JVS_ANALOG_PAGE_PANEL:
      break;  // Dispatched above without analog-axis menu navigation.
  }
}

#else

#include "menu_ui_state.h"

void openJvsAnalogWizard() {}
void openJvsAnalogDiagnostics() {}
void closeJvsAnalogWizard() {}
bool finishJvsAnalogMenuForHold(bool) {
  analogTestActive = analogTestInitialized = false;
  return true;
}
void renderJvsAnalogMenu(bool, bool, const MenuControllerInput&) {
  analogTestActive = false;
  analogTestInitialized = false;
}

#endif
