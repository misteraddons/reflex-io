#include "donor_jvs_uart_hw.h"

#include "hardware/gpio.h"
#include "hardware/irq.h"
#include "hardware/structs/uart.h"
#include "hardware/sync.h"
#include "hardware/uart.h"
#include "pico/stdlib.h"

#include "donor_jvs_pin_config.h"
#include "donor_jvs_rx_ring.h"

static uart_inst_t* const kDonorJvsUart = DONOR_JVS_UART_INST;
static donor_jvs_rx_ring_t g_rx_ring;
static bool g_inverted;

static volatile uint32_t g_tx_count = 0;
static volatile uint32_t g_rx_count = 0;
static volatile uint32_t g_drain_count = 0;

enum {
  kDonorJvsUartWaitTimeoutUs = 5000,
};

static volatile uint8_t g_rx_debug[8] = {0};
static volatile uint8_t g_rx_debug_idx = 0;
static volatile uint8_t g_tx_debug[8] = {0};
static volatile uint8_t g_tx_debug_idx = 0;

static void donor_jvs_uart_rx_irq(void) {
  uart_hw_t* const hw = uart_get_hw(kDonorJvsUart);
  while ((hw->fr & UART_UARTFR_RXFE_BITS) == 0) {
    const uint16_t word = (uint16_t)hw->dr;
    // The pull-up holds RX high while the driver is on. With the wires swapped
    // that reads as a break after every request, which no board sent.
    if (g_inverted && ((word >> 8) & DONOR_JVS_RX_BREAK) != 0) continue;
    donor_jvs_rx_ring_push(&g_rx_ring, word);
  }
  if ((hw->rsr & UART_UARTRSR_OE_BITS) != 0) {
    g_rx_ring.lost = 1;
    hw->rsr = 0;
  }
}

void donor_jvs_uart_set_startup_polarity(bool inverted) {
  g_inverted = inverted;
}

void donor_jvs_uart_set_polarity(bool inverted) {
  g_inverted = inverted;
  const unsigned polarity = inverted ? GPIO_OVERRIDE_INVERT : GPIO_OVERRIDE_NORMAL;
  gpio_set_outover(JVS_TX_PIN, polarity);
  gpio_set_inover(JVS_RX_PIN, polarity);
}

bool donor_jvs_uart_is_inverted(void) { return g_inverted; }

void donor_jvs_uart_init(void) {
  uart_init(kDonorJvsUart, JVS_BAUD_RATE);
  gpio_set_function(JVS_TX_PIN, GPIO_FUNC_UART);
  gpio_set_function(JVS_RX_PIN, GPIO_FUNC_UART);
  donor_jvs_uart_set_polarity(g_inverted);
  gpio_pull_up(JVS_RX_PIN);

  gpio_init(JVS_DE_PIN);
  gpio_set_dir(JVS_DE_PIN, GPIO_OUT);
  gpio_put(JVS_DE_PIN, 0);

  uart_set_format(kDonorJvsUart, 8, 1, UART_PARITY_NONE);
  uart_set_hw_flow(kDonorJvsUart, false, false);
  uart_set_fifo_enabled(kDonorJvsUart, true);

  donor_jvs_rx_ring_reset(&g_rx_ring);
  const unsigned irq = UART_IRQ_NUM(kDonorJvsUart);
  irq_add_shared_handler(irq, donor_jvs_uart_rx_irq,
                         PICO_SHARED_IRQ_HANDLER_DEFAULT_ORDER_PRIORITY);
  irq_set_enabled(irq, true);
  uart_set_irqs_enabled(kDonorJvsUart, true, false);
}

void donor_jvs_uart_set_tx_mode(void) {
  gpio_put(JVS_DE_PIN, 1);
}

bool donor_jvs_uart_set_rx_mode(void) {
  const uint32_t started_at = time_us_32();
  while ((uart_get_hw(kDonorJvsUart)->fr & UART_UARTFR_BUSY_BITS) != 0) {
    if ((uint32_t)(time_us_32() - started_at) >= kDonorJvsUartWaitTimeoutUs) {
      gpio_put(JVS_DE_PIN, 0);
      return false;
    }
    tight_loop_contents();
  }
  gpio_put(JVS_DE_PIN, 0);
  return true;
}

bool donor_jvs_uart_write(uint8_t data) {
  const uint32_t started_at = time_us_32();
  while (!uart_is_writable(kDonorJvsUart)) {
    if ((uint32_t)(time_us_32() - started_at) >= kDonorJvsUartWaitTimeoutUs) {
      return false;
    }
    tight_loop_contents();
  }
  uart_putc_raw(kDonorJvsUart, data);
  g_tx_debug[g_tx_debug_idx] = data;
  g_tx_debug_idx = (uint8_t)((g_tx_debug_idx + 1) & 7);
  ++g_tx_count;
  return true;
}

bool donor_jvs_uart_readable(void) {
  return donor_jvs_rx_ring_count(&g_rx_ring) != 0;
}

// Every intact byte counts as received, also one drained because it came too
// late, so a count of 0 means that the board really sent nothing.
static void donor_jvs_uart_note_rx(uint16_t word) {
  g_rx_debug[g_rx_debug_idx] = (uint8_t)word;
  g_rx_debug_idx = (uint8_t)((g_rx_debug_idx + 1) & 7);
  if (((word >> 8) & DONOR_JVS_RX_ERROR_MASK) == 0) ++g_rx_count;
}

bool donor_jvs_uart_read_entry(uint16_t* word) {
  if (!donor_jvs_rx_ring_pop(&g_rx_ring, word)) {
    return false;
  }
  donor_jvs_uart_note_rx(*word);
  return true;
}

uint8_t donor_jvs_uart_read(void) {
  uint16_t word = 0;
  return donor_jvs_uart_read_entry(&word) ? (uint8_t)word : 0;
}

void donor_jvs_uart_drain_rx(void) {
  uint16_t word = 0;
  while (donor_jvs_rx_ring_pop(&g_rx_ring, &word)) {
    donor_jvs_uart_note_rx(word);
    ++g_drain_count;
  }
}

bool donor_jvs_uart_tx_empty(void) {
  return (uart_get_hw(kDonorJvsUart)->fr & UART_UARTFR_TXFE_BITS) != 0;
}

uint32_t donor_jvs_uart_get_tx_count(void) { return g_tx_count; }
uint32_t donor_jvs_uart_get_rx_count(void) { return g_rx_count; }
uint32_t donor_jvs_uart_get_drain_count(void) { return g_drain_count; }

void donor_jvs_uart_get_rx_debug(uint8_t* buf) {
  for (int i = 0; i < 8; ++i) {
    buf[i] = g_rx_debug[i];
  }
}

void donor_jvs_uart_get_tx_debug(uint8_t* buf) {
  for (int i = 0; i < 8; ++i) {
    buf[i] = g_tx_debug[i];
  }
}

uint32_t donor_jvs_uart_get_flags(void) {
  return uart_get_hw(kDonorJvsUart)->fr;
}

// Each byte carries its own framing, parity and break flags, so this reports
// only that bytes were lost, as an overrun.
uint8_t donor_jvs_uart_get_rx_errors(void) {
  return g_rx_ring.lost ? DONOR_JVS_RX_OVERRUN : 0;
}

void donor_jvs_uart_clear_rx_errors(void) {
  const uint32_t irq_state = save_and_disable_interrupts();
  g_rx_ring.lost = 0;
  uart_get_hw(kDonorJvsUart)->rsr = 0;
  restore_interrupts(irq_state);
}

bool donor_jvs_uart_is_busy(void) {
  return (uart_get_hw(kDonorJvsUart)->fr & UART_UARTFR_BUSY_BITS) != 0;
}

void donor_jvs_uart_force_rx_enabled(void) {
  gpio_put(JVS_DE_PIN, 0);
}

void donor_jvs_uart_set_tx_mode_with_echo(void) {
  donor_jvs_uart_clear_rx_errors();
  donor_jvs_uart_drain_rx();
  gpio_put(JVS_DE_PIN, 1);
}

void donor_jvs_uart_clear_debug_counters(void) {
  g_tx_count = 0;
  g_rx_count = 0;
  g_drain_count = 0;
  g_rx_debug_idx = 0;
  g_tx_debug_idx = 0;
  for (int i = 0; i < 8; ++i) {
    g_rx_debug[i] = 0;
    g_tx_debug[i] = 0;
  }
}
