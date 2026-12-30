#pragma once

#include <stdbool.h>
#include <stdint.h>

// The UART interrupt moves every received byte here with its error flags, so a
// main loop pass longer than the 32-byte RX FIFO lasts (2.8 ms at 115200 baud)
// loses nothing. A sync reply with eight analog channels is 33 bytes and an
// IoId reply up to about 65, so the FIFO alone overran on a slow pass.
//
// One interrupt writes head and one reader writes tail, both on core 0.
// Entries are UARTDR words: data in bits 0-7, then FE, PE, BE and OE in bits
// 8-11, the same order as the UARTRSR bits the host checks.

#define DONOR_JVS_RX_RING_SIZE 512u  // A power of two, several packets long.
#define DONOR_JVS_RX_ERROR_MASK 0x0Fu
#define DONOR_JVS_RX_BREAK 0x04u
#define DONOR_JVS_RX_OVERRUN 0x08u

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
  volatile uint16_t entries[DONOR_JVS_RX_RING_SIZE];
  volatile uint16_t head;
  volatile uint16_t tail;
  // Bytes were lost: the ring was full, or the FIFO overran while the
  // interrupt could not run (a flash write holds interrupts off).
  volatile uint8_t lost;
} donor_jvs_rx_ring_t;

static inline void donor_jvs_rx_ring_reset(donor_jvs_rx_ring_t* ring) {
  ring->head = 0;
  ring->tail = 0;
  ring->lost = 0;
}

static inline uint16_t donor_jvs_rx_ring_count(const donor_jvs_rx_ring_t* ring) {
  return (uint16_t)((ring->head - ring->tail) & (DONOR_JVS_RX_RING_SIZE - 1u));
}

// Interrupt side. A full ring keeps what it holds and records the loss.
static inline void donor_jvs_rx_ring_push(donor_jvs_rx_ring_t* ring, uint16_t word) {
  const uint16_t head = ring->head;
  const uint16_t next = (uint16_t)((head + 1u) & (DONOR_JVS_RX_RING_SIZE - 1u));
  if ((word >> 8) & DONOR_JVS_RX_OVERRUN) ring->lost = 1;
  if (next == ring->tail) {
    ring->lost = 1;
    return;
  }
  ring->entries[head] = (uint16_t)(word & 0x0FFFu);
  ring->head = next;
}

// Reader side. Returns false when empty.
static inline bool donor_jvs_rx_ring_pop(donor_jvs_rx_ring_t* ring, uint16_t* word) {
  const uint16_t tail = ring->tail;
  if (tail == ring->head) return false;
  *word = ring->entries[tail];
  ring->tail = (uint16_t)((tail + 1u) & (DONOR_JVS_RX_RING_SIZE - 1u));
  return true;
}

#ifdef __cplusplus
}
#endif
