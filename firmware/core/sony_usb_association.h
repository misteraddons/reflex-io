#pragma once

#include <stddef.h>
#include <stdint.h>

enum SonyUsbAssociationConsole : uint8_t {
  SONY_USB_ASSOCIATION_NONE = 0,
  SONY_USB_ASSOCIATION_PS3 = 1,
  SONY_USB_ASSOCIATION_PS4 = 2,
  SONY_USB_ASSOCIATION_PS5 = 3,
  SONY_USB_ASSOCIATION_COUNT,
};

constexpr uint8_t SONY_USB_ASSOCIATION_HAS_LINK_KEY = 1u << 0;

struct SonyUsbAssociationCapture {
  uint8_t console;
  uint8_t flags;
  uint8_t host_address[6];
  uint8_t link_key[16];
};

// Parses only the documented wired association SET_FEATURE payloads. TinyUSB
// normally strips the report ID, but the parser also accepts an exact
// report-ID-prefixed form for deterministic replay/capture tools.
#ifdef __cplusplus
extern "C" {
#endif
bool parseSonyUsbAssociationSetReport(
    uint8_t report_id, const uint8_t* buffer, size_t length,
    SonyUsbAssociationCapture* capture);
void rememberSonyUsbAssociationCapture(
    const SonyUsbAssociationCapture* capture);
bool copySonyUsbAssociationPs3HostAddress(uint8_t address[6]);
#ifdef __cplusplus
}
#endif
