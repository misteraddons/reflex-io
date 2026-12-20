#include "Input_Jvs.h"

#ifdef ENABLE_INPUT_JVS

#include <Arduino.h>
#include <cstring>

#include "jvs_host_runtime.h"
#include "jvs_analog_config.h"
#include "jvs_analog_range_runtime.h"
#include "jvs_metadata_routing.h"
#include "jvs_panel_layout.h"
#include "jvs_panel_map.h"
#include "../../output/runtime/input_runtime_output_bridge.h"

namespace {

constexpr uint32_t kJvsFreshSyncMs = 250;
constexpr uint32_t kJvsDisconnectGraceMs = 1500;
constexpr uint8_t kJvsSw0Start = 0x80;
constexpr uint8_t kJvsSw0Service = 0x40;
constexpr uint8_t kJvsSw0Up = 0x20;
constexpr uint8_t kJvsSw0Down = 0x10;
constexpr uint8_t kJvsSw0Left = 0x08;
constexpr uint8_t kJvsSw0Right = 0x04;
constexpr uint8_t kJvsSw0Button1 = 0x02;
constexpr uint8_t kJvsSw0Button2 = 0x01;
constexpr uint8_t kJvsSw1Button3 = 0x80;
constexpr uint8_t kJvsSw1Button4 = 0x40;
constexpr uint8_t kJvsSw1Button5 = 0x20;
constexpr uint8_t kJvsSw1Button6 = 0x10;
constexpr uint8_t kJvsSw1Button7 = 0x08;
constexpr uint8_t kJvsSw1Button8 = 0x04;
constexpr uint8_t kJvsSw1Button9 = 0x02;
constexpr uint8_t kJvsSw1Button10 = 0x01;
static_assert(MAX_USB_OUT >= kJvsMaxPlayers,
              "JVS players must fit the neutral-frame array");
uint32_t last_jvs_digital_state[MAX_USB_OUT] = {};
// Whether the learned panel map drives the main board, refreshed each poll.
bool main_board_panel_learned = false;

uint8_t getJvsDeclaredPlayers(const JvsHostState& state, const JvsBoardInfo& board) {
  uint8_t players = state.players;
  if (players == 0 && board.function_check_received && isJvsHostSyncedRecently(kJvsDisconnectGraceMs)) {
    players = board.players;
  }
  if (players == 0) {
    return 0;
  }
  return min(players, min(kJvsMaxPlayers, (uint8_t)MAX_USB_OUT));
}

uint8_t getJvsDeclaredButtons(const JvsBoardInfo& board) {
  const uint8_t physicalButtons = getJvsPhysicalButtonsPerPlayer(board);
  if (physicalButtons > 0) {
    return physicalButtons;
  }
  return 8;
}

uint8_t getJvsDeclaredCoinSlots(const JvsBoardInfo& board) {
  if (board.function_check_received) {
    return min(board.coins, kJvsMaxPlayers);
  }
  return kJvsMaxPlayers;
}

bool boardHasButton(const JvsBoardInfo& board, uint8_t buttonIndex) {
  return buttonIndex > 0 && buttonIndex <= getJvsDeclaredButtons(board);
}

bool boardHasCoinSlot(const JvsBoardInfo& board, uint8_t index) {
  return index < getJvsDeclaredCoinSlots(board);
}

bool jvsButtonPressed(const JvsBoardInfo& board,
                      uint8_t buttonIndex,
                      uint8_t sw0,
                      uint8_t sw1) {
  if (!boardHasButton(board, buttonIndex)) {
    return false;
  }

  switch (buttonIndex) {
    case 1: return (sw0 & kJvsSw0Button1) != 0;
    case 2: return (sw0 & kJvsSw0Button2) != 0;
    case 3: return (sw1 & kJvsSw1Button3) != 0;
    case 4: return (sw1 & kJvsSw1Button4) != 0;
    case 5: return (sw1 & kJvsSw1Button5) != 0;
    case 6: return (sw1 & kJvsSw1Button6) != 0;
    case 7: return (sw1 & kJvsSw1Button7) != 0;
    case 8: return (sw1 & kJvsSw1Button8) != 0;
    case 9: return (sw1 & kJvsSw1Button9) != 0;
    case 10: return (sw1 & kJvsSw1Button10) != 0;
    default: return false;
  }
}

uint16_t cachedBoardIdCrc(const char* boardId) {
  static char cachedId[sizeof(JvsBoardInfo::io_id)] = {};
  static uint16_t cachedCrc = 0;
  if (strncmp(cachedId, boardId, sizeof(cachedId)) != 0) {
    strncpy(cachedId, boardId, sizeof(cachedId) - 1);
    cachedCrc = jvsAnalogBoardIdCrc(cachedId);
  }
  return cachedCrc;
}

bool panelLearnedForBoard(const JvsBoardInfo& board) {
  const JvsPanelMap& map = jvsPanelGetMap();
  return map.button_count != 0 && board.id_received &&
         jvsPanelMapMatchesBoard(map, cachedBoardIdCrc(board.io_id));
}

// A linked board takes the learned map only if it is the same model.
bool panelLearnedForPlayer(const JvsBoardInfo& board,
                           const JvsBoardInfo& playerBoard) {
  if (strncmp(board.io_id, playerBoard.io_id, sizeof(board.io_id)) == 0) {
    return main_board_panel_learned;
  }
  const JvsPanelMap& map = jvsPanelGetMap();
  return map.button_count != 0 && playerBoard.id_received &&
         jvsPanelMapMatchesBoard(map, jvsAnalogBoardIdCrc(playerBoard.io_id));
}

bool boardLooksConnected(const JvsHostState& state, const JvsBoardInfo& board) {
  return isJvsHostSyncedRecently(kJvsFreshSyncMs) && getJvsDeclaredPlayers(state, board) > 0;
}

bool boardLooksConnectedDuringGrace(const JvsHostState& state, const JvsBoardInfo& board) {
  return isJvsHostSyncedRecently(kJvsDisconnectGraceMs) && getJvsDeclaredPlayers(state, board) > 0;
}

int16_t jvsAnalogToSignedAxis(uint16_t value) {
  return (int16_t)(value ^ 0x8000u);
}

void clearJvsAnalogFrame(controller_state_t& frame) {
  frame.HAS_ANALOG_STICK_MAIN = 0;
  frame.HAS_ANALOG_STICK_AUX = 0;
  frame.HAS_ANALOG_TRIGGERS = 0;
  frame.LX = 0;
  frame.LY = 0;
  frame.RX = 0;
  frame.RY = 0;
  frame.ANALOG_L2 = 0;
  frame.ANALOG_R2 = 0;
  frame.sticks_precision_bits = ANALOG_STICK_PRECISION_16;
}

void applyLegacyJvsAnalogAxes(uint8_t index,
                              uint8_t declaredPlayers,
                              const JvsHostState& state,
                              controller_state_t& frame) {
  clearJvsAnalogFrame(frame);

  if (declaredPlayers == 0 || state.analog_channels < 2) {
    return;
  }

  const uint8_t source = state.player_devices[index];
  uint8_t sourcePlayers = jvsRoutingPlayerCountForSource(
      source, state.player_devices, declaredPlayers);
  uint8_t sourceOrdinal = jvsRoutingPlayerOrdinal(
      index, state.player_devices, declaredPlayers);
  uint8_t sourceChannelCount = 0;
  if (source < JVS_ROUTING_MAX_DEVICES) {
    for (uint8_t channel = 0; channel < state.analog_channels; ++channel) {
      if (state.analog_devices[channel] == source) ++sourceChannelCount;
    }
  }
  if (sourcePlayers == 0 || sourceChannelCount == 0 ||
      sourceOrdinal == JVS_ROUTING_INVALID_SOURCE) {
    sourcePlayers = declaredPlayers;
    sourceOrdinal = index;
    sourceChannelCount = state.analog_channels;
  }

  uint8_t channelsPerPlayer = sourceChannelCount / sourcePlayers;
  if (channelsPerPlayer < 2) {
    channelsPerPlayer = 2;
  }
  const uint8_t base = sourceOrdinal * channelsPerPlayer;
  if (base + 1 >= sourceChannelCount) {
    return;
  }

  const uint8_t lx = source < JVS_ROUTING_MAX_DEVICES
                         ? jvsRoutingChannelForSourceOrdinal(
                               source, base, state.analog_devices,
                               state.analog_channels)
                         : base;
  const uint8_t ly = source < JVS_ROUTING_MAX_DEVICES
                         ? jvsRoutingChannelForSourceOrdinal(
                               source, (uint8_t)(base + 1), state.analog_devices,
                               state.analog_channels)
                         : (uint8_t)(base + 1);
  if (lx == JVS_ROUTING_INVALID_SOURCE || ly == JVS_ROUTING_INVALID_SOURCE) {
    return;
  }
  frame.LX = jvsAnalogToSignedAxis(state.analog_values[lx]);
  frame.LY = jvsAnalogToSignedAxis(state.analog_values[ly]);
  frame.HAS_ANALOG_STICK_MAIN = 1;
  if (channelsPerPlayer >= 4 && base + 3 < sourceChannelCount) {
    const uint8_t rx = source < JVS_ROUTING_MAX_DEVICES
                           ? jvsRoutingChannelForSourceOrdinal(
                                 source, (uint8_t)(base + 2), state.analog_devices,
                                 state.analog_channels)
                           : (uint8_t)(base + 2);
    const uint8_t ry = source < JVS_ROUTING_MAX_DEVICES
                           ? jvsRoutingChannelForSourceOrdinal(
                                 source, (uint8_t)(base + 3), state.analog_devices,
                                 state.analog_channels)
                           : (uint8_t)(base + 3);
    if (rx == JVS_ROUTING_INVALID_SOURCE || ry == JVS_ROUTING_INVALID_SOURCE) {
      return;
    }
    frame.RX = jvsAnalogToSignedAxis(state.analog_values[rx]);
    frame.RY = jvsAnalogToSignedAxis(state.analog_values[ry]);
    frame.HAS_ANALOG_STICK_AUX = 1;
  }
}

uint8_t jvsPlayerOrdinalOnSource(uint8_t index, const JvsHostState& state) {
  const uint8_t ordinal = jvsRoutingPlayerOrdinal(
      index, state.player_devices, kJvsMaxPlayers);
  return ordinal == JVS_ROUTING_INVALID_SOURCE ? index : ordinal;
}

void applyConfiguredJvsAnalogAxes(uint8_t index,
                                  uint8_t declaredPlayers,
                                  const JvsHostState& state,
                                  const JvsBoardInfo& board,
                                  const JvsBoardInfo& playerBoard,
                                  controller_state_t& frame) {
  clearJvsAnalogFrame(frame);
  const JvsAnalogConfig& saved = jvsAnalogGetConfig();
  const uint16_t minimumTravel = jvsAnalogMinimumTravel(board.analog_bits);
  const uint8_t channelCount =
      min(state.analog_channels, JVS_ANALOG_CONFIG_CHANNELS);

  uint8_t buses[4] = {0xff, 0xff, 0xff, 0xff};
  uint16_t samples[4] = {};
  for (uint8_t channel = 0; channel < channelCount; ++channel) {
    buses[channel] = jvsRoutingConfiguredAnalogChannel(
        index, channel, state.player_devices, declaredPlayers,
        state.analog_devices, state.analog_channels);
    if (buses[channel] != JVS_ROUTING_INVALID_SOURCE)
      samples[channel] = state.analog_values[buses[channel]];
  }
  // Transport freshness and identified board metadata are authoritative;
  // sense/ready flags can be false while valid replies continue arriving.
  if (isJvsHostSyncedRecently(kJvsFreshSyncMs) && board.id_received &&
      board.function_check_received && board.io_id[0] &&
      playerBoard.id_received && playerBoard.function_check_received &&
      playerBoard.io_id[0]) {
    jvsObserveAnalogRange(index, saved, playerBoard, buses, samples, getJvsHostSyncedCount());
  } else {
    jvsResetAnalogRange(index);
  }
  const JvsAnalogConfig& config = jvsEffectiveAnalogConfig(index);
  for (uint8_t channel = 0; channel < channelCount; ++channel) {
    const uint8_t busChannel = jvsRoutingConfiguredAnalogChannel(
        index, channel, state.player_devices, declaredPlayers,
        state.analog_devices, state.analog_channels);
    if (busChannel == JVS_ROUTING_INVALID_SOURCE) continue;
    const JvsAnalogTarget target =
        static_cast<JvsAnalogTarget>(config.target[channel]);
    const bool inverted = (config.invert_mask & (1u << channel)) != 0;
    const bool calibrated =
        jvsAnalogChannelCalibrationUsable(config, channel, minimumTravel);
    const uint16_t sample = state.analog_values[busChannel];

    int16_t axis = jvsAnalogToSignedAxis(sample);
    // An uncalibrated pedal's rest is unknown, and most pots rest well above
    // zero (Crazy Taxi's gas at 0x6D00), so a raw reading would be a constant
    // press. It reads released until Learn Range captures its travel.
    uint8_t trigger = 0;
    if (calibrated) {
      axis = jvsAnalogMapBipolar(
          sample, config.minimum[channel], config.center[channel],
          config.maximum[channel], inverted);
      trigger = jvsAnalogMapTrigger(
          sample, config.minimum[channel], config.center[channel],
          config.maximum[channel], inverted);
    } else if (inverted) {
      axis = jvsAnalogMapBipolar(sample, 0, 0, 0, true);
    }

    switch (target) {
      case JVS_ANALOG_TARGET_LX:
        frame.LX = axis;
        frame.HAS_ANALOG_STICK_MAIN = 1;
        break;
      case JVS_ANALOG_TARGET_LY:
        frame.LY = axis;
        frame.HAS_ANALOG_STICK_MAIN = 1;
        break;
      case JVS_ANALOG_TARGET_RX:
        frame.RX = axis;
        frame.HAS_ANALOG_STICK_AUX = 1;
        break;
      case JVS_ANALOG_TARGET_RY:
        frame.RY = axis;
        frame.HAS_ANALOG_STICK_AUX = 1;
        break;
      case JVS_ANALOG_TARGET_LT:
        frame.ANALOG_L2 = trigger;
        frame.HAS_ANALOG_TRIGGERS = 1;
        break;
      case JVS_ANALOG_TARGET_RT:
        frame.ANALOG_R2 = trigger;
        frame.HAS_ANALOG_TRIGGERS = 1;
        break;
      case JVS_ANALOG_TARGET_OFF:
      default:
        break;
    }
  }
}

void applyJvsAnalogAxes(uint8_t index,
                        uint8_t declaredPlayers,
                        const JvsHostState& state,
                        const JvsBoardInfo& board,
                        const JvsBoardInfo& playerBoard,
                        controller_state_t& frame) {
  const JvsAnalogConfig& config = jvsAnalogGetConfig();
  if (config.format_version == JVS_ANALOG_CONFIG_FORMAT_VERSION &&
      config.profile == JVS_ANALOG_PROFILE_LEGACY) {
    // Preserve the explicitly saved legacy mapper, which does not use targets.
    jvsResetAnalogRange(index);
    applyLegacyJvsAnalogAxes(index, declaredPlayers, state, frame);
    return;
  }
  if (config.profile == JVS_ANALOG_PROFILE_DIGITAL) {
    jvsResetAnalogRange(index);
    clearJvsAnalogFrame(frame);
    return;
  }
  if (jvsAnalogConfigMatchesBoard(
          config, board.io_id, state.analog_channels, board.analog_bits)) {
    // A linked cabinet must be the same board model to share the profile.
    if (index == 0 ||
        jvsAnalogConfigMatchesBoard(config, playerBoard.io_id,
                                    state.analog_channels,
                                    playerBoard.analog_bits)) {
      applyConfiguredJvsAnalogAxes(index, declaredPlayers, state, board, playerBoard, frame);
    } else {
      jvsResetAnalogRange(index);
      clearJvsAnalogFrame(frame);
    }
    return;
  }
  jvsResetAnalogRange(index);
  // A configured mapping belongs to its board; never interpret a mismatch
  // (or an invalid record) as permission to expose raw analog inputs.
  clearJvsAnalogFrame(frame);
}

bool clearJvsLiveState(controller_state_t& frame) {
  const bool changed = frame.digital_buttons != 0 || frame.PAD_U ||
                       frame.PAD_D || frame.PAD_L || frame.PAD_R ||
                       frame.LX != 0 || frame.LY != 0 || frame.RX != 0 ||
                       frame.RY != 0 || frame.ANALOG_L2 != 0 ||
                       frame.ANALOG_R2 != 0;
  frame.digital_buttons = 0;
  frame.PAD_U = 0;
  frame.PAD_D = 0;
  frame.PAD_L = 0;
  frame.PAD_R = 0;
  clearJvsAnalogFrame(frame);
  return changed;
}

void syncJvsInputPortCount(const JvsHostState& state, const JvsBoardInfo& board) {
  uint8_t declaredPlayers = getJvsDeclaredPlayers(state, board);
  if (declaredPlayers == 0) {
    // Preserve the boot-time visible player count until the board has
    // finished its first usable sync/function-check pass. Otherwise JVS boot
    // polling collapses back to 1 player before USB finalizes the MiSTer/HID
    // interface count.
    declaredPlayers = inputPortCount();
  }
  if (declaredPlayers == 0) {
    declaredPlayers = 1;
  }
  if (declaredPlayers != inputPortCount()) {
    setInputPortCount(declaredPlayers);
  }
}

void updateJvsFrame(uint8_t index, const JvsHostState& state, const JvsBoardInfo& board) {
  controller_state_t& frame = inputFrame(index);
  const JvsBoardInfo& playerBoard = getJvsBoardInfoForPlayer(index);
  const int16_t previousLx = frame.LX;
  const int16_t previousLy = frame.LY;
  const int16_t previousRx = frame.RX;
  const int16_t previousRy = frame.RY;
  const uint8_t previousL2 = frame.ANALOG_L2;
  const uint8_t previousR2 = frame.ANALOG_R2;
  const uint8_t declaredPlayers = getJvsDeclaredPlayers(state, board);
  // A bus reset clears every board's ID and feature data at once, but the last
  // switch states and player count stay until the next sync. Decoding them
  // then would read a held Push switch with the guessed layout instead of the
  // learned map for up to the 250 ms the last sync stays fresh.
  const bool boardEnumerated =
      playerBoard.id_received && playerBoard.function_check_received;
  const bool freshConnected = boardLooksConnected(state, board) &&
                              index < declaredPlayers && boardEnumerated;
  const bool graceConnected = frame.connected &&
                              boardLooksConnectedDuringGrace(state, board) &&
                              index < declaredPlayers;
  const bool connected = freshConnected || graceConnected;
  if (!connected) {
    jvsResetAnalogRange(index);
    if (frame.connected) {
      clearJvsLiveState(frame);
      setInputFrameConnected(frame, false);
      clearInputFrameTypeName(frame);
      last_jvs_digital_state[index] = 0;
      markInputFrameUpdated(index);
    }
    return;
  }

  if (!freshConnected) {
    jvsResetAnalogRange(index);
    // JVS boards can pause briefly while settling after detection. Keep the USB
    // player and OLED pad visible, but do not replay stale button state.
    if (clearJvsLiveState(frame)) {
      last_jvs_digital_state[index] = 0;
      markInputFrameUpdated(index);
    }
    setInputFrameConnected(frame, true);
    return;
  }

  const bool wasConnected = frame.connected;
  clearInputFrameButtons(index);
  setInputFrameConnected(frame, true);

  uint8_t sw0 = state.sw_state0[index];
  uint8_t sw1 = state.sw_state1[index];
  uint8_t coin_mask = boardHasCoinSlot(playerBoard,
                                       jvsPlayerOrdinalOnSource(index, state)) &&
                      (state.coin_state & (1u << index)) ? 1u : 0u;

  frame.PAD_U = (sw0 & kJvsSw0Up) != 0;
  frame.PAD_D = (sw0 & kJvsSw0Down) != 0;
  frame.PAD_L = (sw0 & kJvsSw0Left) != 0;
  frame.PAD_R = (sw0 & kJvsSw0Right) != 0;

  // JVS function-check button counts include the fixed per-player inputs
  // (start, service, and directions), so the real panel cluster is
  // buttons_per_player - 6. jvs_panel_layout.h places each Push button on
  // the shared Reflex MiSTer P/K order; a learned panel names the Push
  // switch of each role instead of that guess.
  if (panelLearnedForPlayer(board, playerBoard)) {
    frame.digital_buttons |=
        jvsPanelMapButtons(jvsPanelGetMap(), jvsPanelPushMask(sw0, sw1));
  } else {
    const uint8_t panelButtons = getJvsDeclaredButtons(playerBoard);
    for (uint8_t push = 1; push <= 10; ++push) {
      const uint8_t bit = jvsPanelButtonBit(panelButtons, push);
      if (bit != kJvsPanelNoBit && jvsButtonPressed(playerBoard, push, sw0, sw1)) {
        frame.digital_buttons |= 1u << bit;
      }
    }
  }
  // Coin is Select/Back/Credit. Service is Home/Guide for the corresponding
  // player. The cabinet-wide Test input is exposed once on P1 as Capture.
  frame.SELECT = coin_mask != 0;
  frame.START = (sw0 & kJvsSw0Start) != 0;
  frame.HOME = (sw0 & kJvsSw0Service) != 0;
  frame.CAPTURE = index == 0 && (state.coin_state & 0x80) != 0;

  frame.HAS_BTN_HOME = 1;
  frame.HAS_BTN_SELECT = 1;
  frame.HAS_BTN_START = 1;
  if (index == 0) jvsObservePanelDetector(state, board, getJvsHostSyncedCount());
  applyJvsAnalogAxes(index, declaredPlayers, state, board, playerBoard, frame);
  const bool analogChanged = previousLx != frame.LX || previousLy != frame.LY ||
                             previousRx != frame.RX || previousRy != frame.RY ||
                             previousL2 != frame.ANALOG_L2 ||
                             previousR2 != frame.ANALOG_R2;
  frame.HAS_ANALOG_MAIN_BUTTONS = 0;
  frame.HAS_ANALOG_DPAD = 0;

  if (board.id_received && board.io_id[0]) {
    formatInputFrameTypeName(frame, "JVS P%u", (unsigned)(index + 1));
  } else {
    setInputFrameTypeName(frame, "JVS");
  }

  uint32_t current_digital =
      frame.digital_buttons |
      ((uint32_t)frame.PAD_U << 28) |
      ((uint32_t)frame.PAD_D << 29) |
      ((uint32_t)frame.PAD_L << 30) |
      ((uint32_t)frame.PAD_R << 31);

  if (current_digital != last_jvs_digital_state[index] || analogChanged) {
    last_jvs_digital_state[index] = current_digital;
    markInputFrameUpdated(index);
  } else if (!wasConnected) {
    markInputFrameUpdated(index);
  }
}

}  // namespace

uint8_t jvsHotkeyPanelButtons() {
  return main_board_panel_learned
             ? jvsPanelMapLayoutButtons(jvsPanelGetMap())
             : getJvsDeclaredButtons(getJvsBoardInfo());
}

bool jvsPanelLearnedActive() {
  return main_board_panel_learned;
}

uint8_t jvsPanelLayoutButtons() {
  return main_board_panel_learned
             ? jvsPanelMapLayoutButtons(jvsPanelGetMap())
             : getJvsPhysicalButtonsPerPlayer(getJvsBoardInfo());
}

bool RZInputJvs::poll() {
  beginPollCycle();

  const JvsHostState& state = getJvsHostState();
  const JvsBoardInfo& board = getJvsBoardInfo();
  constexpr uint8_t kWebhidJvsAnalogChannels = (WEBHID_RAW_DATA_SIZE - 4) / 2;
  const uint8_t rawChannels =
      min(state.analog_channels, kWebhidJvsAnalogChannels);
  uint8_t rawAnalog[WEBHID_RAW_DATA_SIZE] = {
      0x4a, 0x56, rawChannels, board.analog_bits};
  for (uint8_t index = 0; index < rawChannels; ++index) {
    rawAnalog[4 + index * 2] = (uint8_t)(state.analog_values[index] & 0xff);
    rawAnalog[5 + index * 2] = (uint8_t)(state.analog_values[index] >> 8);
  }
  webhid_store_raw_data(rawAnalog,
      (uint8_t)(4 + rawChannels * 2));
  syncJvsInputPortCount(state, board);
  main_board_panel_learned = panelLearnedForBoard(board);

  for (uint8_t i = 0; i < MAX_USB_OUT; ++i) {
    updateJvsFrame(i, state, board);
  }

  return endPollCycle();
}

#endif
