#include "jvs_host_runtime.h"

#include "../../product_config.h"

#ifdef ENABLE_INPUT_JVS

#include <cstring>

#include "donor/donor_jvs_host.h"
#include "donor/donor_jvs_uart_hw.h"
#include "hardware/watchdog.h"
#include "pico/stdlib.h"

#include "../../platform/runtime/platform_feedback_runtime.h"
#include "../../platform/runtime/platform_menu_runtime.h"

namespace {

constexpr uint32_t kJvsServiceIntervalUs = 3000;
constexpr uint32_t kJvsWatchdogTimeoutMs = 4000;

JvsHostState g_state = {};
JvsBoardInfo g_board = {};
JvsDebugSnapshot g_debug = {};
uint32_t g_last_service_at_us = 0;
uint32_t g_service_count = 0;
uint32_t g_host_ready_count = 0;
uint32_t g_sync_request_count = 0;
uint32_t g_last_observed_synced_count = 0;
bool g_watchdog_armed = false;

uint32_t jvsNowMs() {
  return to_ms_since_boot(get_absolute_time());
}

void copyBoardInfo(char* destination, size_t destinationSize, const char* source) {
  if (destinationSize == 0) {
    return;
  }

  size_t index = 0;
  while (index + 1 < destinationSize && source[index] != '\0') {
    destination[index] = source[index];
    ++index;
  }
  destination[index] = '\0';
}

void refreshRuntimeCaches() {
  const donor_jvs_host_state_t* donorState = donor_jvs_host_get_state();
  const donor_jvs_board_info_t* donorBoard = donor_jvs_host_get_board_info();
  const uint32_t previousLastSyncAtMs = g_state.last_sync_at_ms;

  memset(&g_state, 0, sizeof(g_state));
  g_state.last_sync_at_ms = previousLastSyncAtMs;
  if (donorState) {
    g_state.players = donorState->players;
    g_state.coin_state = donorState->coin_state;
    g_state.connected = donorState->connected;
    g_state.ready = donorState->ready;
    for (uint8_t index = 0; index < 4; ++index) {
      g_state.sw_state0[index] = donorState->sw_state0[index];
      g_state.sw_state1[index] = donorState->sw_state1[index];
      g_state.player_devices[index] = donorState->player_devices[index];
    }
    g_state.analog_channels = donorState->analog_channels;
    for (uint8_t index = 0; index < kJvsMaxAnalogChannels; ++index) {
      g_state.analog_values[index] = donorState->analog_values[index];
      g_state.analog_devices[index] = donorState->analog_devices[index];
    }
  }

  memset(&g_board, 0, sizeof(g_board));
  if (donorBoard) {
    copyBoardInfo(g_board.io_id, sizeof(g_board.io_id), donorBoard->io_id);
    g_board.players = donorBoard->players;
    g_board.buttons = donorBoard->buttons;
    g_board.coins = donorBoard->coins;
    g_board.analog_channels = donorBoard->analog_ch;
    g_board.analog_bits = donorBoard->analog_bits;
    g_board.id_received = donorBoard->id_received;
    g_board.function_check_received = donorBoard->func_received;
  }

  const uint32_t syncedCount = donor_jvs_host_get_synced_count();
  if (syncedCount != g_last_observed_synced_count) {
    g_last_observed_synced_count = syncedCount;
    g_state.last_sync_at_ms = jvsNowMs();
  }

  memset(&g_debug, 0, sizeof(g_debug));
  g_debug.service_count = g_service_count;
  g_debug.host_ready_count = g_host_ready_count;
  g_debug.sync_request_count = g_sync_request_count;
  g_debug.donor_set_input_count = donor_jvs_host_get_set_input_count();
  g_debug.donor_set_output_count = donor_jvs_host_get_set_output_count();
  g_debug.donor_transaction_count = donor_jvs_host_get_transaction_count();
  g_debug.donor_drain_count = donor_jvs_uart_get_drain_count();
  g_debug.synced_count = syncedCount;
  g_debug.uart_rx_error_count = donor_jvs_host_get_uart_rx_error_count();
  g_debug.transport_recovery_count = donor_jvs_host_get_transport_recovery_count();
  g_debug.reply_timeout_count = donor_jvs_host_get_reply_timeout_count();
  g_debug.bad_reply_count = donor_jvs_host_get_bad_reply_count();
  g_debug.bus_reset_count = donor_jvs_host_get_bus_reset_count();
  g_debug.uart_rx_byte_count = donor_jvs_uart_get_rx_count();
  g_debug.uart_tx_byte_count = donor_jvs_uart_get_tx_count();
  g_debug.last_sync_at_ms = g_state.last_sync_at_ms;
  g_debug.last_service_at_us = g_last_service_at_us;
  g_debug.sense_mv = donor_jvs_host_get_sense_mv();
  g_debug.machine_state = donor_jvs_host_get_jvsio_state();
  g_debug.fault_step = donor_jvs_host_get_fault_step();
  g_debug.last_uart_rx_error_flags = donor_jvs_host_get_last_uart_rx_error_flags();
  g_debug.last_rx_byte = donor_jvs_host_get_last_rx_byte();
  g_debug.last_tx_size = donor_jvs_host_get_last_tx_size();
  donor_jvs_uart_get_rx_debug(g_debug.last_rx_debug);
  donor_jvs_uart_get_tx_debug(g_debug.last_tx_debug);
  g_debug.tx_active = donor_jvs_host_is_tx_active();
  g_debug.rx_available = donor_jvs_host_has_rx_available();
  g_debug.wires_swapped = donor_jvs_host_wires_swapped();
  g_debug.no_answer = donor_jvs_host_no_answer();
}

void resetRuntimeDebugCounters() {
  g_last_service_at_us = 0;
  g_service_count = 0;
  g_host_ready_count = 0;
  g_sync_request_count = 0;
  g_last_observed_synced_count = 0;
  g_state.last_sync_at_ms = 0;
  memset(&g_debug, 0, sizeof(g_debug));
}

}  // namespace

void initJvsHostRuntime() {
  memset(&g_state, 0, sizeof(g_state));
  memset(&g_board, 0, sizeof(g_board));
  resetRuntimeDebugCounters();
  g_watchdog_armed = false;
  donor_jvs_host_init();
  refreshRuntimeCaches();
}

void serviceJvsHostRuntime() {
  if (!g_watchdog_armed) {
    // Arm only after setup reaches the runtime loop. Input initialization can
    // include unrelated USB/AUTO work and must not expire this watchdog.
    watchdog_enable(kJvsWatchdogTimeoutMs, true);
    g_watchdog_armed = true;
  }
  watchdog_update();
  const uint32_t now_us = time_us_32();
  const bool pending_rx = donor_jvs_host_has_rx_available() || donor_jvs_uart_readable();
  if (g_last_service_at_us != 0 &&
      !pending_rx &&
      (uint32_t)(now_us - g_last_service_at_us) < kJvsServiceIntervalUs) {
    return;
  }
  g_last_service_at_us = now_us;
  ++g_service_count;

  const bool ready = runJvsHostRuntime();
  if (ready) {
    ++g_host_ready_count;
  }
  if (ready || donor_jvs_host_is_display_safe()) {
    // Draw only after a complete reply or while the JVS state machine is in
    // an explicit no-response-pending state.
#if defined(ADAPT_CAP_JVS_INPUT_STATUS)
    serviceJvsSafeWindowMenuUi();
#endif
    runJvsSafeWindowDisplayIfNeeded();
  }
  if (ready) {
    requestJvsHostSync();
  }
  refreshRuntimeCaches();
}

bool runJvsHostRuntime() {
  const bool ready = donor_jvs_host_run();
  refreshRuntimeCaches();
  return ready;
}

void requestJvsHostSync() {
  ++g_sync_request_count;
  donor_jvs_host_sync();
  refreshRuntimeCaches();
}

const JvsHostState& getJvsHostState() {
  return g_state;
}

const JvsBoardInfo& getJvsBoardInfo() {
  return g_board;
}

const JvsBoardInfo& getJvsBoardInfoForPlayer(uint8_t player) {
  static JvsBoardInfo playerBoard = {};
  const donor_jvs_board_info_t* donorBoard =
      donor_jvs_host_get_board_info_for_player(player);
  memset(&playerBoard, 0, sizeof(playerBoard));
  if (!donorBoard) {
    return playerBoard;
  }
  copyBoardInfo(playerBoard.io_id, sizeof(playerBoard.io_id), donorBoard->io_id);
  playerBoard.players = donorBoard->players;
  playerBoard.buttons = donorBoard->buttons;
  playerBoard.coins = donorBoard->coins;
  playerBoard.analog_channels = donorBoard->analog_ch;
  playerBoard.analog_bits = donorBoard->analog_bits;
  playerBoard.id_received = donorBoard->id_received;
  playerBoard.function_check_received = donorBoard->func_received;
  return playerBoard;
}

JvsDebugSnapshot getJvsDebugSnapshot() {
  refreshRuntimeCaches();
  return g_debug;
}

void clearJvsDebugCounters() {
  donor_jvs_host_clear_debug_counters();
  resetRuntimeDebugCounters();
  refreshRuntimeCaches();
}

uint8_t getJvsHostMachineState() {
  return donor_jvs_host_get_jvsio_state();
}

uint32_t getJvsHostSyncedCount() {
  return donor_jvs_host_get_synced_count();
}

bool isJvsHostSyncedRecently(uint32_t staleAfterMs) {
  return g_state.last_sync_at_ms != 0 &&
         (jvsNowMs() - g_state.last_sync_at_ms) <= staleAfterMs;
}

#else

void initJvsHostRuntime() {}
void serviceJvsHostRuntime() {}
bool runJvsHostRuntime() { return false; }
void requestJvsHostSync() {}
const JvsHostState& getJvsHostState() {
  static const JvsHostState empty = {};
  return empty;
}
const JvsBoardInfo& getJvsBoardInfo() {
  static const JvsBoardInfo empty = {};
  return empty;
}
const JvsBoardInfo& getJvsBoardInfoForPlayer(uint8_t) {
  static const JvsBoardInfo empty = {};
  return empty;
}
JvsDebugSnapshot getJvsDebugSnapshot() {
  JvsDebugSnapshot empty = {};
  return empty;
}
void clearJvsDebugCounters() {}
uint8_t getJvsHostMachineState() { return 0; }
uint32_t getJvsHostSyncedCount() { return 0; }
bool isJvsHostSyncedRecently(uint32_t) { return false; }

#endif
