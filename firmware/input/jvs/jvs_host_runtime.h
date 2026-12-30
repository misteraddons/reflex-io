#pragma once

#include <stdint.h>

#include "jvsio/JVSIO_c.h"

constexpr uint8_t kJvsMaxPlayers = 4;
constexpr uint8_t kJvsMaxAnalogChannels = JVSIO_MAX_ANALOG_CHANNELS;

struct JvsHostState {
  uint8_t players;
  uint8_t coin_state;
  uint8_t sw_state0[4];
  uint8_t sw_state1[4];
  uint16_t analog_values[kJvsMaxAnalogChannels];
  uint8_t player_devices[kJvsMaxPlayers];
  uint8_t analog_devices[kJvsMaxAnalogChannels];
  uint8_t analog_channels;
  uint32_t last_sync_at_ms;
  bool connected;
  bool ready;
};

struct JvsBoardInfo {
  char io_id[64];
  uint8_t players;
  uint8_t buttons;
  uint8_t coins;
  uint8_t analog_channels;
  uint8_t analog_bits;
  bool id_received;
  bool function_check_received;
};

constexpr uint8_t kJvsNonPanelInputsPerPlayer = 6;

inline uint8_t getJvsReportedInputsPerPlayer(const JvsBoardInfo& board) {
  return board.function_check_received ? board.buttons : 0;
}

inline uint8_t getJvsPhysicalButtonsPerPlayer(const JvsBoardInfo& board) {
  if (!board.function_check_received || board.buttons <= kJvsNonPanelInputsPerPlayer) {
    return 0;
  }
  const uint8_t physicalButtons = (uint8_t)(board.buttons - kJvsNonPanelInputsPerPlayer);
  return physicalButtons > 10 ? 10 : physicalButtons;
}

struct JvsDebugSnapshot {
  uint32_t service_count;
  uint32_t host_ready_count;
  uint32_t sync_request_count;
  uint32_t donor_set_input_count;
  uint32_t donor_set_output_count;
  uint32_t donor_transaction_count;
  uint32_t donor_drain_count;
  uint32_t synced_count;
  uint32_t uart_rx_error_count;
  uint32_t transport_recovery_count;
  uint32_t reply_timeout_count;
  uint32_t bad_reply_count;
  uint32_t bus_reset_count;
  uint32_t uart_rx_byte_count;
  uint32_t uart_tx_byte_count;
  uint32_t last_sync_at_ms;
  uint32_t last_service_at_us;
  uint16_t sense_mv;
  uint8_t machine_state;
  uint8_t fault_step;  // Where startup last failed, in machine_state numbers.
  uint8_t last_uart_rx_error_flags;
  uint8_t last_rx_byte;
  uint8_t last_tx_size;
  uint8_t last_rx_debug[8];
  uint8_t last_tx_debug[8];
  bool tx_active;
  bool rx_available;
  bool wires_swapped;  // The board answers with D+ and D- swapped.
  bool no_answer;  // The last start failed at the first thing a board is asked.
};

void initJvsHostRuntime();
void serviceJvsHostRuntime();
bool runJvsHostRuntime();
void requestJvsHostSync();
const JvsHostState& getJvsHostState();
const JvsBoardInfo& getJvsBoardInfo();
const JvsBoardInfo& getJvsBoardInfoForPlayer(uint8_t player);
JvsDebugSnapshot getJvsDebugSnapshot();
void clearJvsDebugCounters();
uint8_t getJvsHostMachineState();
uint32_t getJvsHostSyncedCount();
bool isJvsHostSyncedRecently(uint32_t staleAfterMs);
