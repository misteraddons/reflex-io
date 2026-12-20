#pragma once

#include "../../../core/sony_usb_association.h"
#include "../../../input/esp32_spi/esp32_spi_protocol.h"
#include "../../../input/esp32_spi/esp32_spi_sony_association_bridge.h"

static inline void productCaptureSonyUsbAssociationSetReport(
    uint8_t report_id, hid_report_type_t report_type,
    const uint8_t* buffer, uint16_t bufsize,
    outputMode_t mode, bool detectionActive) {
  if (report_type != HID_REPORT_TYPE_FEATURE) return;
  const bool expectedForMode =
      (report_id == 0xF5 && (mode == OUTPUT_PS3 || detectionActive)) ||
      (report_id == 0x13 && mode == OUTPUT_PS4) ||
      (report_id == 0x0A && mode == OUTPUT_PS5);
  if (!expectedForMode) return;

  SonyUsbAssociationCapture capture = {};
  if (!parseSonyUsbAssociationSetReport(
          report_id, buffer, bufsize, &capture)) {
    return;
  }
  static_assert(static_cast<uint8_t>(SONY_USB_ASSOCIATION_PS3) ==
                    static_cast<uint8_t>(ESP32_SPI_SONY_ASSOCIATION_PS3) &&
                static_cast<uint8_t>(SONY_USB_ASSOCIATION_PS4) ==
                    static_cast<uint8_t>(ESP32_SPI_SONY_ASSOCIATION_PS4) &&
                static_cast<uint8_t>(SONY_USB_ASSOCIATION_PS5) ==
                    static_cast<uint8_t>(ESP32_SPI_SONY_ASSOCIATION_PS5),
                "Sony association console values must match SPI protocol");
  const bool hasLinkKey =
      (capture.flags & SONY_USB_ASSOCIATION_HAS_LINK_KEY) != 0;
  if (!esp32SpiQueueSonyAssociation(
          capture.console, capture.host_address,
          capture.link_key, hasLinkKey)) {
    return;
  }
  rememberSonyUsbAssociationCapture(&capture);
}

static inline bool productSonyPs3LocalAddressRequired() {
  return true;
}

static inline bool productCopySonyPs3LocalAddress(uint8_t address[6]) {
  return esp32SpiCopyLocalBdAddress(address);
}

static inline bool productCopySonyPs3HostAddress(uint8_t address[6]) {
  return copySonyUsbAssociationPs3HostAddress(address);
}
