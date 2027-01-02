#include "donor_jvs_host.h"

#include <stdio.h>
#include <string.h>

#include "hardware/adc.h"
#include "pico/stdlib.h"

#include "donor_jvs_pin_config.h"
#include "../../../platform/jvs_sense.h"
#include "donor_jvs_uart_hw.h"

#include "../jvsio/JVSIO_c.h"
#include "../jvs_metadata_routing.h"

static donor_jvs_host_state_t g_state = {0};
static donor_jvs_board_info_t g_board_info = {0};
static donor_jvs_board_info_t g_board_info_by_address[4] = {0};
static struct JVSIO_DataClient g_data_client;
static struct JVSIO_SenseClient g_sense_client;
static struct JVSIO_LedClient g_led_client;
static struct JVSIO_TimeClient g_time_client;
static struct JVSIO_HostClient g_host_client;
static struct JVSIO_Lib* g_jvsio = NULL;

enum {
  kBusQuietUs = 200,  // Two characters at 115200.
  kBusQuietTimeoutUs = 5000,
  kBusQuietPollUs = 20,
  kSwappedStartEvery = 4,
};

static uint8_t g_tx_buffer[256];
static uint16_t g_tx_size = 0;
static volatile bool g_tx_active = false;
static uint8_t g_rx_byte = 0;
static bool g_rx_available = false;
static uint8_t g_last_rx_byte = 0;
static uint8_t g_last_tx_size = 0;
static uint8_t g_silent_starts = 0;  // Starts in a row that nothing answered.
static bool g_wiring_inverted = false;  // Where a board last answered.

static volatile uint32_t g_set_input_count = 0;
static volatile uint32_t g_set_output_count = 0;
static volatile uint32_t g_transaction_count = 0;
static volatile uint32_t g_synced_count = 0;
static volatile uint32_t g_uart_rx_error_count = 0;
static volatile uint32_t g_transport_recovery_count = 0;
static volatile uint8_t g_last_uart_rx_error_flags = 0;
static volatile uint32_t g_reply_timeout_count = 0;
static volatile uint32_t g_bad_reply_count = 0;
static volatile uint32_t g_bus_reset_count = 0;

static void donor_clear_board_metadata(void) {
  memset(&g_board_info, 0, sizeof(g_board_info));
  memset(g_board_info_by_address, 0, sizeof(g_board_info_by_address));
  jvsRoutingClearSources(g_state.player_devices, 4, g_state.analog_devices,
                         JVSIO_MAX_ANALOG_CHANNELS);
}

static donor_jvs_board_info_t* donor_board_info_for_address(uint8_t address) {
  const uint8_t index = jvsRoutingAddressIndex(address);
  if (index == JVS_ROUTING_INVALID_SOURCE)
    return NULL;
  return &g_board_info_by_address[index];
}

#if !ADAPT_JVS_DIGITAL_SENSE
static uint16_t donor_read_sense_adc(void) {
  adc_select_input(JVS_SENSE_ADC);
  return adc_read();
}
#endif

// The reply in progress cannot complete: drop what is left of it.
static void donor_abort_reply(void) {
  ++g_transport_recovery_count;
  donor_jvs_uart_force_rx_enabled();
  donor_jvs_uart_drain_rx();
  g_rx_available = false;
  g_tx_active = false;
  if (g_jvsio) {
    JVSIO_abortTransaction(g_jvsio);
  }
}

static int donor_data_available(struct JVSIO_DataClient* client) {
  (void)client;

  if (g_tx_active) {
    return 0;
  }

  if (g_rx_available) {
    return 1;
  }

  const uint8_t lost_flags = donor_jvs_uart_get_rx_errors();
  if (lost_flags != 0) {
    ++g_uart_rx_error_count;
    g_last_uart_rx_error_flags = lost_flags;
    donor_jvs_uart_clear_rx_errors();
    donor_abort_reply();
    return 0;
  }

  uint16_t word = 0;
  while (donor_jvs_uart_read_entry(&word)) {
    const uint8_t error_flags = (uint8_t)((word >> 8) & 0x0F);
    if (error_flags != 0) {
      ++g_uart_rx_error_count;
      g_last_uart_rx_error_flags = error_flags;
      // The bus has no idle bias, so noise can arrive before a reply starts.
      // It is dropped; only a fault inside a packet loses a reply. A faulty
      // byte never reaches the parser, so noise reading as SYNC starts nothing.
      if (g_jvsio && !JVSIO_isReceivingPacket(g_jvsio)) {
        continue;
      }
      donor_abort_reply();
      return 0;
    }
    g_rx_byte = (uint8_t)word;
    g_last_rx_byte = g_rx_byte;
    g_rx_available = true;
    return 1;
  }

  return 0;
}

static void donor_data_set_input(struct JVSIO_DataClient* client) {
  (void)client;
  ++g_set_input_count;
  if (!donor_jvs_uart_set_rx_mode()) {
    ++g_transport_recovery_count;
  }
  sleep_us(25);
  g_rx_available = false;
  g_tx_active = false;
}

// Bytes arriving now answer an abandoned request. Let the board finish so the
// next request cannot collide with it, and discard them so that request cannot
// read them as its own reply.
static void donor_wait_for_quiet_bus(void) {
  const uint32_t started_at = time_us_32();
  uint32_t quiet_since = started_at;
  for (;;) {
    const uint32_t now = time_us_32();
    if (donor_jvs_uart_readable()) {
      donor_jvs_uart_drain_rx();
      quiet_since = now;
    } else if ((uint32_t)(now - quiet_since) >= kBusQuietUs) {
      break;
    }
    if ((uint32_t)(now - started_at) >= kBusQuietTimeoutUs) {
      break;
    }
    sleep_us(kBusQuietPollUs);
  }
  donor_jvs_uart_clear_rx_errors();
  g_rx_available = false;
}

static void donor_data_set_output(struct JVSIO_DataClient* client) {
  (void)client;
  ++g_set_output_count;
  donor_wait_for_quiet_bus();
  g_tx_active = true;
  donor_jvs_uart_set_tx_mode();
  sleep_us(200);
}

static void donor_data_start_transaction(struct JVSIO_DataClient* client) {
  (void)client;
  ++g_transaction_count;
  g_tx_size = 0;
}

static void donor_data_end_transaction(struct JVSIO_DataClient* client) {
  (void)client;
  g_last_tx_size = g_tx_size > UINT8_MAX ? UINT8_MAX : (uint8_t)g_tx_size;
  for (uint16_t i = 0; i < g_tx_size; ++i) {
    if (!donor_jvs_uart_write(g_tx_buffer[i])) {
      ++g_transport_recovery_count;
      break;
    }
  }
  g_tx_size = 0;
}

static uint8_t donor_data_read(struct JVSIO_DataClient* client) {
  if (!donor_data_available(client)) {
    return 0;
  }
  g_rx_available = false;
  return g_rx_byte;
}

static void donor_data_write(struct JVSIO_DataClient* client, uint8_t data) {
  (void)client;
  if (g_tx_size < sizeof(g_tx_buffer)) {
    g_tx_buffer[g_tx_size++] = data;
  }
}

static bool donor_data_set_comm_sup_mode(struct JVSIO_DataClient* client,
                                         enum JVSIO_CommSupMode mode,
                                         bool dryrun) {
  (void)client;
  (void)mode;
  (void)dryrun;
  return false;
}

static void donor_data_dump(struct JVSIO_DataClient* client,
                            const char* str,
                            uint8_t* data,
                            uint8_t len) {
  (void)client;
  (void)str;
  (void)data;
  (void)len;
}

static void donor_sense_begin(struct JVSIO_SenseClient* client) {
  (void)client;
}

static void donor_sense_set(struct JVSIO_SenseClient* client, bool ready) {
  (void)client;
  (void)ready;
}

static bool donor_sense_is_ready(struct JVSIO_SenseClient* client) {
  (void)client;
  // Low means every node has an address. The host still copes with a board
  // that never pulls it low: it probes one more address and hears nothing.
#if ADAPT_JVS_DIGITAL_SENSE
  g_state.ready = !gpio_get(JVS_SENSE_PIN);
#else
  g_state.ready = jvsSenseV11() ? jvsSenseLow(jvsSenseMv())
                                : donor_read_sense_adc() < SENSE_THRESHOLD_READY;
#endif
  return g_state.ready;
}

static bool donor_sense_is_connected(struct JVSIO_SenseClient* client) {
  (void)client;
#if ADAPT_JVS_DIGITAL_SENSE
  // A high level cannot distinguish an unaddressed device from an open port.
  // Keep polling. Only a complete reply can establish a live input source.
  g_state.connected = !gpio_get(JVS_SENSE_PIN);
#else
  if (jvsSenseV11()) {
    const uint16_t mv = jvsSenseMv();
    g_state.connected = jvsSenseMode() == JVS_SENSE_HOST && jvsSenseConnected(mv);
    return g_state.connected;
  }
  const uint16_t adc_val = donor_read_sense_adc();
  g_state.connected = adc_val < SENSE_THRESHOLD_CONNECTED;
#endif
  return true;
}

static void donor_led_begin(struct JVSIO_LedClient* client) {
  (void)client;
}

static void donor_led_set(struct JVSIO_LedClient* client, bool ready) {
  (void)client;
  g_state.ready = ready;
}

static void donor_time_delay_microseconds(struct JVSIO_TimeClient* client, unsigned int usec) {
  (void)client;
  sleep_us(usec);
}

static void donor_time_delay(struct JVSIO_TimeClient* client, unsigned int msec) {
  (void)client;
  sleep_ms(msec);
}

static uint32_t donor_time_get_tick(struct JVSIO_TimeClient* client) {
  (void)client;
  return to_ms_since_boot(get_absolute_time());
}

static void donor_host_receive_io_id(struct JVSIO_HostClient* client,
                                     uint8_t address,
                                     uint8_t* data,
                                     uint8_t len) {
  (void)client;
  donor_jvs_board_info_t* board = donor_board_info_for_address(address);
  if (!board)
    return;

  const uint8_t copy_len = (len < sizeof(board->io_id) - 1)
                                ? len
                                : (uint8_t)(sizeof(board->io_id) - 1);
  for (uint8_t i = 0; i < copy_len; ++i) {
    board->io_id[i] = (char)data[i];
  }
  board->io_id[copy_len] = '\0';
  board->id_received = true;
  if (address == 1)
    g_board_info = *board;
}

static void donor_host_receive_command_rev(struct JVSIO_HostClient* client,
                                            uint8_t address,
                                            uint8_t rev) {
  (void)client;
  (void)address;
  (void)rev;
}

static void donor_host_receive_jv_rev(struct JVSIO_HostClient* client,
                                      uint8_t address,
                                      uint8_t rev) {
  (void)client;
  (void)address;
  (void)rev;
}

static void donor_host_receive_protocol_ver(struct JVSIO_HostClient* client,
                                            uint8_t address,
                                            uint8_t ver) {
  (void)client;
  (void)address;
  (void)ver;
}

static void donor_host_receive_function_check(struct JVSIO_HostClient* client,
                                              uint8_t address,
                                               uint8_t* data,
                                               uint8_t len) {
  (void)client;
  donor_jvs_board_info_t* board = donor_board_info_for_address(address);
  if (!board)
    return;

  for (uint8_t i = 0; i + 3 < len; i += 4) {
    const uint8_t func = data[i];
    if (func == 0x01) {
      board->players = data[i + 1];
      board->buttons = data[i + 2];
    } else if (func == 0x02) {
      board->coins = data[i + 1];
    } else if (func == 0x03) {
      board->analog_ch = data[i + 1];
      board->analog_bits = data[i + 2];
    } else if (func == 0x00) {
      break;
    }
  }

  board->func_received = true;
  if (address == 1)
    g_board_info = *board;
}

static void donor_host_reset_metadata(struct JVSIO_HostClient* client) {
  (void)client;
  donor_clear_board_metadata();
}

// Some looms have D+ and D- crossed, and such a board hears nothing it can
// read. While no board answers, every fourth start tries the two swapped. An
// answer keeps the wiring it came on, so a lost board is found at once.
static void donor_choose_wiring(void) {
  if (JVSIO_wasHostAnswered(g_jvsio)) {
    g_wiring_inverted = donor_jvs_uart_is_inverted();
    g_silent_starts = 0;
  }
  const bool swap = ++g_silent_starts == kSwappedStartEvery;
  if (swap) g_silent_starts = 0;
  donor_jvs_uart_set_polarity(g_wiring_inverted != swap);
}

static void donor_host_fault(struct JVSIO_HostClient* client,
                             enum JVSIO_HostFault fault) {
  (void)client;
  switch (fault) {
    case kJvsioFaultTimeout: ++g_reply_timeout_count; break;
    case kJvsioFaultBadReply: ++g_bad_reply_count; break;
    case kJvsioFaultBusReset:
      ++g_bus_reset_count;
      donor_choose_wiring();
      break;
  }
}

static void donor_host_synced(struct JVSIO_HostClient* client,
                              uint8_t players,
                              uint8_t coin_state,
                              uint8_t* sw_state0,
                               uint8_t* sw_state1,
                               uint8_t analog_channels,
                               uint16_t* analog_values,
                               const uint8_t* player_devices,
                               const uint8_t* analog_devices) {
  (void)client;
  ++g_synced_count;

  static uint8_t prev_test_raw = 0;
  static uint32_t test_pulse_start = 0;
  static bool test_pulse_active = false;

  g_state.players = players;

  {
    const uint8_t test_raw = coin_state & 0x80;
    if (test_raw && !prev_test_raw) {
      test_pulse_active = true;
      test_pulse_start = to_ms_since_boot(get_absolute_time());
    }
    prev_test_raw = test_raw;
    if (test_pulse_active) {
      const uint32_t now = to_ms_since_boot(get_absolute_time());
      if (now - test_pulse_start >= 200) {
        test_pulse_active = false;
      }
    }
    g_state.coin_state = (coin_state & (uint8_t)~0x80) | (test_pulse_active ? 0x80 : 0);
  }

  for (int i = 0; i < 4; ++i) {
    g_state.sw_state0[i] = 0;
    g_state.sw_state1[i] = 0;
    g_state.player_devices[i] = JVS_ROUTING_INVALID_SOURCE;
  }
  for (int i = 0; i < 4 && i < players; ++i) {
    g_state.sw_state0[i] = sw_state0[i];
    g_state.sw_state1[i] = sw_state1[i];
    g_state.player_devices[i] = player_devices[i];
  }
  g_state.analog_channels = analog_channels < JVSIO_MAX_ANALOG_CHANNELS
                                ? analog_channels
                                : JVSIO_MAX_ANALOG_CHANNELS;
  for (uint8_t i = 0; i < JVSIO_MAX_ANALOG_CHANNELS; ++i) {
    g_state.analog_values[i] =
        i < g_state.analog_channels ? analog_values[i] : 0;
    g_state.analog_devices[i] =
        i < g_state.analog_channels ? analog_devices[i] : JVS_ROUTING_INVALID_SOURCE;
  }
}

void donor_jvs_host_init(void) {
  memset(&g_state, 0, sizeof(g_state));
  donor_clear_board_metadata();
  g_tx_size = 0;
  g_tx_active = false;
  g_rx_byte = 0;
  g_rx_available = false;
  g_last_rx_byte = 0;
  g_last_tx_size = 0;
  g_silent_starts = 0;
  g_wiring_inverted = donor_jvs_uart_is_inverted();
  donor_jvs_host_clear_debug_counters();

  donor_jvs_uart_init();

#if ADAPT_JVS_DIGITAL_SENSE
  gpio_init(JVS_SENSE_PIN);
  gpio_disable_pulls(JVS_SENSE_PIN);
#else
  jvsSenseInit();
  if (jvsSenseV11()) {
    if (jvsSenseAllowHost()) jvsSenseSet(JVS_SENSE_HOST);
  } else {
    adc_init();
    adc_gpio_init(JVS_SENSE_PIN);
  }

  sleep_ms(500);
#endif
  donor_jvs_uart_drain_rx();

  g_data_client.available = donor_data_available;
  g_data_client.setInput = donor_data_set_input;
  g_data_client.setOutput = donor_data_set_output;
  g_data_client.startTransaction = donor_data_start_transaction;
  g_data_client.endTransaction = donor_data_end_transaction;
  g_data_client.read = donor_data_read;
  g_data_client.write = donor_data_write;
  g_data_client.setCommSupMode = donor_data_set_comm_sup_mode;
  g_data_client.dump = donor_data_dump;

  g_sense_client.begin = donor_sense_begin;
  g_sense_client.set = donor_sense_set;
  g_sense_client.isReady = donor_sense_is_ready;
  g_sense_client.isConnected = donor_sense_is_connected;

  g_led_client.begin = donor_led_begin;
  g_led_client.set = donor_led_set;

  g_time_client.delayMicroseconds = donor_time_delay_microseconds;
  g_time_client.delay = donor_time_delay;
  g_time_client.getTick = donor_time_get_tick;

  g_host_client.receiveIoId = donor_host_receive_io_id;
  g_host_client.receiveCommandRev = donor_host_receive_command_rev;
  g_host_client.receiveJvRev = donor_host_receive_jv_rev;
  g_host_client.receiveProtocolVer = donor_host_receive_protocol_ver;
  g_host_client.receiveFunctionCheck = donor_host_receive_function_check;
  g_host_client.resetMetadata = donor_host_reset_metadata;
  g_host_client.fault = donor_host_fault;
  g_host_client.synced = donor_host_synced;

  g_jvsio = JVSIO_open(&g_data_client, &g_sense_client, &g_led_client, &g_time_client, 0);
  if (g_jvsio) {
    g_jvsio->begin(g_jvsio);
  }
}

void donor_jvs_host_observe_coins(JVSIO_CoinObserver observer) {
  if (g_jvsio) JVSIO_setCoinObserver(g_jvsio, observer);
}

bool donor_jvs_host_run(void) {
  if (!g_jvsio) {
    return false;
  }
  return g_jvsio->host(g_jvsio, &g_host_client);
}

void donor_jvs_host_sync(void) {
  if (g_jvsio) {
    g_jvsio->sync(g_jvsio);
  }
}

const donor_jvs_host_state_t* donor_jvs_host_get_state(void) {
  return &g_state;
}

// The main board is the one player 1 plays on, and address 1 until the first
// poll. A board at address 1 with analog channels stays the main board: its
// channels come first on the bus, and saved analog setups name it.
const donor_jvs_board_info_t* donor_jvs_host_get_board_info(void) {
  return g_board_info.analog_ch > 0 ? &g_board_info
                                    : donor_jvs_host_get_board_info_for_player(0);
}

const donor_jvs_board_info_t* donor_jvs_host_get_board_info_for_player(uint8_t player) {
  if (player >= 4)
    return &g_board_info;
  const uint8_t device = g_state.player_devices[player];
  if (device >= JVS_ROUTING_MAX_DEVICES)
    return &g_board_info;
  return &g_board_info_by_address[device];
}

uint8_t donor_jvs_host_get_jvsio_state(void) {
  if (!g_jvsio) {
    return 0;
  }
  return JVSIO_getHostState(g_jvsio);
}

uint8_t donor_jvs_host_get_fault_step(void) {
  return g_jvsio ? JVSIO_getHostFaultStep(g_jvsio) : 0;
}

bool donor_jvs_host_no_answer(void) {
  return g_jvsio && JVSIO_isHostUnanswered(g_jvsio);
}

bool donor_jvs_host_wires_swapped(void) {
  return donor_jvs_uart_is_inverted() && g_jvsio && JVSIO_wasHostAnswered(g_jvsio);
}

uint32_t donor_jvs_host_get_set_input_count(void) { return g_set_input_count; }
uint32_t donor_jvs_host_get_set_output_count(void) { return g_set_output_count; }
uint32_t donor_jvs_host_get_transaction_count(void) { return g_transaction_count; }
uint32_t donor_jvs_host_get_synced_count(void) { return g_synced_count; }
uint32_t donor_jvs_host_get_uart_rx_error_count(void) { return g_uart_rx_error_count; }
uint32_t donor_jvs_host_get_transport_recovery_count(void) {
  return g_transport_recovery_count;
}
uint8_t donor_jvs_host_get_last_uart_rx_error_flags(void) {
  return g_last_uart_rx_error_flags;
}
uint32_t donor_jvs_host_get_reply_timeout_count(void) { return g_reply_timeout_count; }
uint32_t donor_jvs_host_get_bad_reply_count(void) { return g_bad_reply_count; }
uint32_t donor_jvs_host_get_bus_reset_count(void) { return g_bus_reset_count; }

uint16_t donor_jvs_host_get_sense_mv(void) {
#if ADAPT_JVS_DIGITAL_SENSE
  return UINT16_MAX;  // Digital pins cannot measure cable voltage.
#else
  if (jvsSenseV11()) return jvsSenseMv();
  return (uint16_t)((donor_read_sense_adc() * 3300UL) / 4096);
#endif
}

bool donor_jvs_host_is_tx_active(void) { return g_tx_active; }
bool donor_jvs_host_has_rx_available(void) { return g_rx_available; }
bool donor_jvs_host_is_display_safe(void) {
  return g_jvsio && JVSIO_isHostDisplaySafe(g_jvsio);
}
uint8_t donor_jvs_host_get_last_rx_byte(void) { return g_last_rx_byte; }
uint8_t donor_jvs_host_get_last_tx_size(void) { return g_last_tx_size; }

void donor_jvs_host_clear_debug_counters(void) {
  g_set_input_count = 0;
  g_set_output_count = 0;
  g_transaction_count = 0;
  g_synced_count = 0;
  g_uart_rx_error_count = 0;
  g_transport_recovery_count = 0;
  g_last_uart_rx_error_flags = 0;
  g_reply_timeout_count = 0;
  g_bad_reply_count = 0;
  g_bus_reset_count = 0;
  g_last_rx_byte = 0;
  g_last_tx_size = 0;
  donor_jvs_uart_clear_debug_counters();
}
