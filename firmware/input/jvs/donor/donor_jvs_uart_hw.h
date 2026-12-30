#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void donor_jvs_uart_init(void);
// Select the polarity applied by the next UART initialization.
void donor_jvs_uart_set_startup_polarity(bool inverted);
// Swap the roles of D+ and D- at once. Call it while the bus is idle.
void donor_jvs_uart_set_polarity(bool inverted);
bool donor_jvs_uart_is_inverted(void);
void donor_jvs_uart_set_tx_mode(void);
bool donor_jvs_uart_set_rx_mode(void);
bool donor_jvs_uart_write(uint8_t data);
bool donor_jvs_uart_readable(void);
// One received byte in bits 0-7, with its framing, parity, break and overrun
// flags in bits 8-11 (UARTDR's layout). False when nothing is waiting.
bool donor_jvs_uart_read_entry(uint16_t* word);
uint8_t donor_jvs_uart_read(void);
void donor_jvs_uart_drain_rx(void);
bool donor_jvs_uart_tx_empty(void);

uint32_t donor_jvs_uart_get_tx_count(void);
uint32_t donor_jvs_uart_get_rx_count(void);     // Intact bytes, drained ones too.
uint32_t donor_jvs_uart_get_drain_count(void);  // Entries dropped unread.
void donor_jvs_uart_get_rx_debug(uint8_t* buf);
void donor_jvs_uart_get_tx_debug(uint8_t* buf);

uint32_t donor_jvs_uart_get_flags(void);
uint8_t donor_jvs_uart_get_rx_errors(void);
void donor_jvs_uart_clear_rx_errors(void);
bool donor_jvs_uart_is_busy(void);

void donor_jvs_uart_force_rx_enabled(void);
void donor_jvs_uart_set_tx_mode_with_echo(void);
void donor_jvs_uart_clear_debug_counters(void);

#ifdef __cplusplus
}
#endif
