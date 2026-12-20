#pragma once

#include <stddef.h>
#include <stdint.h>

inline uint32_t ps4AuthReportCrc32(uint8_t report_id,
                                  const uint8_t* payload,
                                  size_t payload_len) {
  uint32_t crc = 0xFFFFFFFFu;
  const auto update = [&crc](uint8_t byte) {
    crc ^= byte;
    for (uint8_t bit = 0; bit < 8; ++bit) {
      crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
  };

  update(report_id);
  for (size_t index = 0; index < payload_len; ++index) {
    update(payload[index]);
  }
  return ~crc;
}

inline void writePs4AuthReportCrc(uint8_t report_id,
                                  uint8_t* payload,
                                  size_t crc_offset) {
  const uint32_t crc =
      ps4AuthReportCrc32(report_id, payload, crc_offset);
  payload[crc_offset + 0] = static_cast<uint8_t>(crc >> 0);
  payload[crc_offset + 1] = static_cast<uint8_t>(crc >> 8);
  payload[crc_offset + 2] = static_cast<uint8_t>(crc >> 16);
  payload[crc_offset + 3] = static_cast<uint8_t>(crc >> 24);
}

inline int8_t ps4SerialAsciiHexNibble(uint8_t ch) {
  if (ch >= '0' && ch <= '9') return static_cast<int8_t>(ch - '0');
  if (ch >= 'A' && ch <= 'F') return static_cast<int8_t>(ch - 'A' + 10);
  if (ch >= 'a' && ch <= 'f') return static_cast<int8_t>(ch - 'a' + 10);
  return -1;
}

// Decode a stored 16-byte PS4 serial into the 16 raw binary bytes Sony's
// sig.bin verifies. Earlier Adapt.html builds stored 16-char GP2040-CE
// serial.txt hex strings as raw ASCII bytes instead of right-aligned hex
// bytes; decode those in place while leaving real binary serials untouched.
inline bool normalizePs4StoredSerial(const uint8_t stored[16],
                                     uint8_t out[16]) {
  bool allAsciiHex = true;
  for (size_t i = 0; i < 16; ++i) {
    if (ps4SerialAsciiHexNibble(stored[i]) < 0) {
      allAsciiHex = false;
      break;
    }
  }
  if (!allAsciiHex) {
    for (size_t i = 0; i < 16; ++i) {
      out[i] = stored[i];
    }
    return false;
  }
  for (size_t i = 0; i < 8; ++i) {
    out[i] = 0x00u;
  }
  for (size_t i = 0; i < 8; ++i) {
    const uint8_t hi = static_cast<uint8_t>(ps4SerialAsciiHexNibble(stored[i * 2]));
    const uint8_t lo = static_cast<uint8_t>(ps4SerialAsciiHexNibble(stored[i * 2 + 1]));
    out[8 + i] = static_cast<uint8_t>((hi << 4) | lo);
  }
  return true;
}
