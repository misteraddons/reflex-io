#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "../jvsio/JVSIO_c.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
  uint8_t players;
  uint8_t coin_state;
  uint8_t sw_state0[4];
  uint8_t sw_state1[4];
  uint8_t analog_channels;
  uint16_t analog_values[JVSIO_MAX_ANALOG_CHANNELS];
  uint8_t player_devices[4];
  uint8_t analog_devices[JVSIO_MAX_ANALOG_CHANNELS];
  bool connected;
  bool ready;
} donor_jvs_host_state_t;

typedef struct {
  char io_id[128];
  uint8_t players;
  uint8_t buttons;
  uint8_t coins;
  uint8_t analog_ch;
  uint8_t analog_bits;
  bool id_received;
  bool func_received;
} donor_jvs_board_info_t;

void donor_jvs_host_init(void);
void donor_jvs_host_observe_coins(JVSIO_CoinObserver observer);
bool donor_jvs_host_run(void);
void donor_jvs_host_sync(void);

const donor_jvs_host_state_t* donor_jvs_host_get_state(void);
const donor_jvs_board_info_t* donor_jvs_host_get_board_info(void);
const donor_jvs_board_info_t* donor_jvs_host_get_board_info_for_player(uint8_t player);
uint8_t donor_jvs_host_get_jvsio_state(void);
uint8_t donor_jvs_host_get_fault_step(void);
// Startup last failed at the address, the first thing a board is asked.
bool donor_jvs_host_no_answer(void);
// A board answers with D+ and D- swapped.
bool donor_jvs_host_wires_swapped(void);

uint32_t donor_jvs_host_get_set_input_count(void);
uint32_t donor_jvs_host_get_set_output_count(void);
uint32_t donor_jvs_host_get_transaction_count(void);
uint32_t donor_jvs_host_get_synced_count(void);
uint32_t donor_jvs_host_get_uart_rx_error_count(void);
uint32_t donor_jvs_host_get_transport_recovery_count(void);
uint8_t donor_jvs_host_get_last_uart_rx_error_flags(void);
uint32_t donor_jvs_host_get_reply_timeout_count(void);
uint32_t donor_jvs_host_get_bad_reply_count(void);
uint32_t donor_jvs_host_get_bus_reset_count(void);
uint16_t donor_jvs_host_get_sense_mv(void);
bool donor_jvs_host_is_tx_active(void);
bool donor_jvs_host_has_rx_available(void);
bool donor_jvs_host_is_display_safe(void);
uint8_t donor_jvs_host_get_last_rx_byte(void);
uint8_t donor_jvs_host_get_last_tx_size(void);
void donor_jvs_host_clear_debug_counters(void);

#define DONOR_JVS_SW0_START    0x80
#define DONOR_JVS_SW0_SERVICE  0x40
#define DONOR_JVS_SW0_UP       0x20
#define DONOR_JVS_SW0_DOWN     0x10
#define DONOR_JVS_SW0_LEFT     0x08
#define DONOR_JVS_SW0_RIGHT    0x04
#define DONOR_JVS_SW0_BUTTON1  0x02
#define DONOR_JVS_SW0_BUTTON2  0x01

#define DONOR_JVS_SW1_BUTTON3  0x80
#define DONOR_JVS_SW1_BUTTON4  0x40
#define DONOR_JVS_SW1_BUTTON5  0x20
#define DONOR_JVS_SW1_BUTTON6  0x10
#define DONOR_JVS_SW1_BUTTON7  0x08
#define DONOR_JVS_SW1_BUTTON8  0x04
#define DONOR_JVS_SW1_BUTTON9  0x02
#define DONOR_JVS_SW1_BUTTON10 0x01

#define DONOR_JVS_COIN_TEST    0x80
#define DONOR_JVS_COIN_P1      0x01
#define DONOR_JVS_COIN_P2      0x02
#define DONOR_JVS_COIN_P3      0x04
#define DONOR_JVS_COIN_P4      0x08

#ifdef __cplusplus
}
#endif
