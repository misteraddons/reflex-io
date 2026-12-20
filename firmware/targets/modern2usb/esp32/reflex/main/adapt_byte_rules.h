#pragma once

#include <stddef.h>
#include <stdint.h>

// Byte-field rules shared by the closed ESP32 sources.
namespace adapt_bytes {

// An address or key is unusable when every byte holds the same blank value:
// all 0x00 (never written) or all 0xFF (erased flash). Anything else,
// including a mix of those two values, is a real value.
inline bool usable(const uint8_t* data, size_t length) {
  if (data == nullptr || length == 0) return false;
  const uint8_t first = data[0];
  if (first != 0x00u && first != 0xFFu) return true;
  for (size_t index = 1; index < length; ++index) {
    if (data[index] != first) return true;
  }
  return false;
}

inline bool zero(const uint8_t* data, size_t length) {
  for (size_t index = 0; index < length; ++index) {
    if (data[index] != 0) return false;
  }
  return true;
}

}  // namespace adapt_bytes
