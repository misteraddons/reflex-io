#include "sony_usb_association.h"

#include <string.h>

namespace {

uint8_t ps3HostAddress[6] = {};
bool ps3HostAddressValid = false;

bool bytesUsable(const uint8_t* data, size_t length) {
  uint8_t anyNonzero = 0;
  uint8_t anyNotFf = 0;
  for (size_t i = 0; i < length; ++i) {
    anyNonzero |= data[i];
    anyNotFf |= static_cast<uint8_t>(data[i] != 0xFFu);
  }
  return anyNonzero != 0 && anyNotFf != 0;
}

const uint8_t* exactPayload(uint8_t reportId, const uint8_t* buffer,
                            size_t length, size_t payloadLength) {
  if (buffer == nullptr) return nullptr;
  if (length == payloadLength) return buffer;
  if (length == payloadLength + 1u && buffer[0] == reportId) {
    return buffer + 1;
  }
  return nullptr;
}

}  // namespace

extern "C" bool parseSonyUsbAssociationSetReport(
    uint8_t report_id, const uint8_t* buffer, size_t length,
    SonyUsbAssociationCapture* capture) {
  if (capture == nullptr) return false;
  *capture = {};

  const uint8_t* payload = nullptr;
  switch (report_id) {
    case 0xF5:  // DualShock 3: 01 00 + host BD_ADDR.
      payload = exactPayload(report_id, buffer, length, 8);
      if (payload == nullptr || payload[0] != 0x01 || payload[1] != 0x00 ||
          !bytesUsable(payload + 2, 6)) {
        return false;
      }
      capture->console = SONY_USB_ASSOCIATION_PS3;
      memcpy(capture->host_address, payload + 2,
             sizeof(capture->host_address));
      return true;

    case 0x13:  // DualShock 4: host BD_ADDR + BR/EDR link key.
      payload = exactPayload(report_id, buffer, length, 22);
      if (payload == nullptr || !bytesUsable(payload, 6) ||
          !bytesUsable(payload + 6, 16)) {
        return false;
      }
      capture->console = SONY_USB_ASSOCIATION_PS4;
      capture->flags = SONY_USB_ASSOCIATION_HAS_LINK_KEY;
      memcpy(capture->host_address, payload,
             sizeof(capture->host_address));
      memcpy(capture->link_key, payload + 6, sizeof(capture->link_key));
      return true;

    case 0x0A:  // DualSense: 22-byte link info + optional 4-byte CRC.
      // The USB descriptor declares 26 payload bytes. Captures also exist
      // without the optional CRC trailer, so accept only those two exact
      // shapes (with or without the report ID) and never a truncated middle.
      payload = exactPayload(report_id, buffer, length, 26);
      if (payload == nullptr) {
        payload = exactPayload(report_id, buffer, length, 22);
      }
      if (payload == nullptr || !bytesUsable(payload, 6) ||
          !bytesUsable(payload + 6, 16)) {
        return false;
      }
      capture->console = SONY_USB_ASSOCIATION_PS5;
      capture->flags = SONY_USB_ASSOCIATION_HAS_LINK_KEY;
      memcpy(capture->host_address, payload,
             sizeof(capture->host_address));
      memcpy(capture->link_key, payload + 6, sizeof(capture->link_key));
      return true;

    default:
      return false;
  }
}

extern "C" void rememberSonyUsbAssociationCapture(
    const SonyUsbAssociationCapture* capture) {
  if (capture == nullptr ||
      capture->console != SONY_USB_ASSOCIATION_PS3 ||
      !bytesUsable(capture->host_address,
                   sizeof(capture->host_address))) {
    return;
  }
  memcpy(ps3HostAddress, capture->host_address, sizeof(ps3HostAddress));
  ps3HostAddressValid = true;
}

extern "C" bool copySonyUsbAssociationPs3HostAddress(uint8_t address[6]) {
  if (address == nullptr || !ps3HostAddressValid) return false;
  memcpy(address, ps3HostAddress, sizeof(ps3HostAddress));
  return true;
}
