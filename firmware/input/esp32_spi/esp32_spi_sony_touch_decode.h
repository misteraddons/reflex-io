#pragma once

#include <stdint.h>

#include "../../core/touch_contact.h"
#include "esp32_spi_protocol.h"

// RP2040-side decode of the transport touch points packed by
// esp32_spi_sony_touch.h. It lives apart from that header because it needs
// the neutral-frame touch contact type, and the closed ESP32 sources may
// include only esp32_spi_sony_touch.h (see esp32/LICENSE.md).
inline ControllerTouchContact decodeEsp32SpiSonyTouchPointIfSafe(
    const Esp32SpiBridgeTouchPoint& point,
    uint8_t wireFlags) {
  if ((wireFlags & ESP32_SPI_WIRE_CAP_TOUCH_SANITIZED) == 0) {
    return {};
  }
  return decodeSonyTouchPoint(point.data, 4095, 4095);
}
