#pragma once

#include <stdint.h>

// Shared with the closed ESP32 sources, so it must stay self-contained: only
// the wire protocol, no other GPL-tree header. The RP2040 decode is in
// esp32_spi_sony_touch_decode.h.
#include "esp32_spi_protocol.h"

// Pack a native Sony touch point into the fixed 12-bit ESP32/RP2040
// transport. Active coordinates outside the controller's physical surface
// are malformed; publish them as inactive instead of scaling and truncating
// them into a plausible but dangerous cursor position.
inline bool packEsp32SpiSonyTouchPoint(
    const uint8_t source[4],
    uint16_t sourceMaxX,
    uint16_t sourceMaxY,
    Esp32SpiBridgeTouchPoint& output) {
  output = {};
  output.data[0] = 0x80;
  if (source == nullptr || sourceMaxX == 0 || sourceMaxY == 0) {
    return false;
  }

  output.data[0] = source[0];
  if ((source[0] & 0x80u) != 0) {
    return true;
  }

  const uint16_t sourceX =
      static_cast<uint16_t>(source[1]) |
      (static_cast<uint16_t>(source[2] & 0x0Fu) << 8);
  const uint16_t sourceY =
      (static_cast<uint16_t>(source[2] >> 4) & 0x0Fu) |
      (static_cast<uint16_t>(source[3]) << 4);
  if (sourceX > sourceMaxX || sourceY > sourceMaxY) {
    output.data[0] = static_cast<uint8_t>(source[0] | 0x80u);
    return false;
  }

  const uint16_t x = static_cast<uint16_t>(
      (static_cast<uint32_t>(sourceX) * 4095u + sourceMaxX / 2u) /
      sourceMaxX);
  const uint16_t y = static_cast<uint16_t>(
      (static_cast<uint32_t>(sourceY) * 4095u + sourceMaxY / 2u) /
      sourceMaxY);
  output.data[1] = static_cast<uint8_t>(x & 0xFFu);
  output.data[2] = static_cast<uint8_t>(
      ((x >> 8) & 0x0Fu) | ((y & 0x0Fu) << 4));
  output.data[3] = static_cast<uint8_t>((y >> 4) & 0xFFu);
  return true;
}

inline uint8_t packEsp32SpiSonyTouchReportPoint(
    const uint8_t source[4],
    uint16_t sourceMaxX,
    uint16_t sourceMaxY,
    Esp32SpiBridgeTouchPoint& output) {
  if (source == nullptr) {
    output = {};
    output.data[0] = 0x80;
    return ESP32_SPI_WIRE_TOUCH_LENGTH_ERROR;
  }
  const bool sourceActive = (source[0] & 0x80u) == 0;
  const bool valid = packEsp32SpiSonyTouchPoint(
      source, sourceMaxX, sourceMaxY, output);
  if (sourceActive && !valid) {
    return ESP32_SPI_WIRE_TOUCH_REJECTED;
  }
  return sourceActive ? ESP32_SPI_WIRE_TOUCH_ACTIVE : 0;
}

// Extract the two native contacts from the exact BlueRetro payload passed to
// adapt_blueretro_publish(). BlueRetro strips the HID report ID but preserves
// the DS4 two-byte or DualSense one-byte Bluetooth transport header.
//
// Keeping this as a pure helper lets host tests exercise the same raw-report
// parser used by the production ESP32 rather than checking source strings.
inline uint8_t parseEsp32SpiBlueRetroSonyTouchReport(
    uint8_t controllerType,
    uint32_t reportId,
    const uint8_t* raw,
    uint32_t length,
    Esp32SpiBridgeTouchPoint output[2]) {
  if (output == nullptr) return 0;
  output[0] = {};
  output[1] = {};
  output[0].data[0] = 0x80;
  output[1].data[0] = 0x80;

  if (controllerType == ESP32_SPI_CONTROLLER_DUALSHOCK4 &&
      reportId == 0x11) {
    uint8_t flags = ESP32_SPI_WIRE_TOUCH_LAYOUT_SEEN;
    if (raw == nullptr || length < 44u) {
      return flags | ESP32_SPI_WIRE_TOUCH_LENGTH_ERROR;
    }
    const uint32_t available = (length - 35u) / 9u;
    const uint32_t count = raw[34];
    if (count == 0u) return flags;
    if (count > available) {
      return flags | ESP32_SPI_WIRE_TOUCH_LENGTH_ERROR;
    }
    const uint32_t latest = 35u + (count - 1u) * 9u;
    if (latest + 9u > length) {
      return flags | ESP32_SPI_WIRE_TOUCH_LENGTH_ERROR;
    }
    flags |= packEsp32SpiSonyTouchReportPoint(
        &raw[latest + 1u], 1919, 941, output[0]);
    flags |= packEsp32SpiSonyTouchReportPoint(
        &raw[latest + 5u], 1919, 941, output[1]);
    return flags;
  }

  if (controllerType == ESP32_SPI_CONTROLLER_DUALSENSE &&
      reportId == 0x31) {
    uint8_t flags = ESP32_SPI_WIRE_TOUCH_LAYOUT_SEEN;
    if (raw == nullptr || length < 41u) {
      return flags | ESP32_SPI_WIRE_TOUCH_LENGTH_ERROR;
    }
    flags |= packEsp32SpiSonyTouchReportPoint(
        &raw[33], 1919, 1079, output[0]);
    flags |= packEsp32SpiSonyTouchReportPoint(
        &raw[37], 1919, 1079, output[1]);
    return flags;
  }

  return 0;
}
