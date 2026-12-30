#pragma once
#include <stdint.h>

// maple_in shifts the first wire bit into the high side of its DMA word;
// readPacket byte-swaps that word, putting the first wire byte in bits 7:0.
// A frame ends with the XOR of all its bytes, padded by the PIO with 24 zero
// bits, and then the end mark. Without the mark that byte never arrived.
inline bool maplePacketChecksumValid(const uint32_t* words, uint32_t received,
                                     bool ended) {
  const uint32_t last = (words[0] & 0xff) + 1;
  if (!ended || received != last + 1 || (words[last] & 0xffffff00u) != 0) return false;
  uint32_t sum = 0;
  for (uint32_t i = 0; i <= last; ++i) sum ^= words[i];
  sum ^= sum >> 16;
  return uint8_t(sum ^ (sum >> 8)) == 0;
}
