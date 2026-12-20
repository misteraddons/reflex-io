#pragma once

#include <stddef.h>
#include <stdint.h>

// Checksums shared by the closed ESP32 sources. Written from the published
// parameter sets (Rocksoft model), four bits per step from 16-entry tables
// that are derived from the polynomials at compile time.
//
// CRC-16/CCITT-FALSE: width 16, poly 0x1021, init 0xFFFF, refin/refout
//   false, xorout 0x0000, check("123456789") = 0x29B1.
// CRC-32 (ISO-HDLC): width 32, poly 0x04C11DB7 reflected (0xEDB88320),
//   init 0xFFFFFFFF, refin/refout true, xorout 0xFFFFFFFF,
//   check("123456789") = 0xCBF43926. crc32ReflectedUpdate() applies neither
//   the init nor the xorout, so callers can chain segments.
namespace adapt_checksum {

struct NibbleTable16 {
  uint16_t value[16];
};

struct NibbleTable32 {
  uint32_t value[16];
};

constexpr NibbleTable16 makeCrc16CcittNibbles() {
  NibbleTable16 table{};
  for (uint32_t nibble = 0; nibble < 16; ++nibble) {
    uint32_t remainder = nibble << 12;
    for (int step = 0; step < 4; ++step) {
      remainder <<= 1;
      if ((remainder & 0x10000u) != 0) remainder ^= 0x11021u;
    }
    table.value[nibble] = static_cast<uint16_t>(remainder);
  }
  return table;
}

constexpr NibbleTable32 makeCrc32ReflectedNibbles() {
  NibbleTable32 table{};
  for (uint32_t nibble = 0; nibble < 16; ++nibble) {
    uint32_t remainder = nibble;
    for (int step = 0; step < 4; ++step) {
      const bool carry = (remainder & 1u) != 0;
      remainder >>= 1;
      if (carry) remainder ^= 0xEDB88320u;
    }
    table.value[nibble] = remainder;
  }
  return table;
}

inline constexpr NibbleTable16 kCrc16CcittNibbles = makeCrc16CcittNibbles();
inline constexpr NibbleTable32 kCrc32ReflectedNibbles =
    makeCrc32ReflectedNibbles();

static_assert(kCrc16CcittNibbles.value[1] == 0x1021u,
              "CRC-16 nibble table must start from the polynomial");
static_assert(kCrc32ReflectedNibbles.value[8] == 0xEDB88320u,
              "CRC-32 nibble table must start from the polynomial");

inline uint16_t crc16CcittFalseUpdate(
    uint16_t crc, const void* data, size_t length) {
  const uint8_t* bytes = static_cast<const uint8_t*>(data);
  for (size_t index = 0; index < length; ++index) {
    const uint8_t byte = bytes[index];
    crc = static_cast<uint16_t>(
        (crc << 4) ^ kCrc16CcittNibbles.value[(crc >> 12) ^ (byte >> 4)]);
    crc = static_cast<uint16_t>(
        (crc << 4) ^ kCrc16CcittNibbles.value[(crc >> 12) ^ (byte & 0x0Fu)]);
  }
  return crc;
}

inline uint16_t crc16CcittFalse(const void* data, size_t length) {
  return crc16CcittFalseUpdate(0xFFFFu, data, length);
}

inline uint32_t crc32ReflectedUpdate(
    uint32_t crc, const void* data, size_t length) {
  const uint8_t* bytes = static_cast<const uint8_t*>(data);
  for (size_t index = 0; index < length; ++index) {
    crc ^= bytes[index];
    crc = (crc >> 4) ^ kCrc32ReflectedNibbles.value[crc & 0x0Fu];
    crc = (crc >> 4) ^ kCrc32ReflectedNibbles.value[crc & 0x0Fu];
  }
  return crc;
}

inline uint32_t crc32IsoHdlc(const void* data, size_t length) {
  return ~crc32ReflectedUpdate(0xFFFFFFFFu, data, length);
}

}  // namespace adapt_checksum
