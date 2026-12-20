#pragma once

#include <stdint.h>

inline bool usbBtIdentityAddressValid(const uint8_t address[6]) {
  if (address == nullptr) return false;
  bool anyNonzero = false;
  bool anyNotFf = false;
  for (uint8_t i = 0; i < 6; ++i) {
    anyNonzero |= address[i] != 0;
    anyNotFf |= address[i] != 0xFF;
  }
  return anyNonzero && anyNotFf;
}

// Sony's USB pairing feature reports and Bluetooth stacks do not all expose
// address octets in the same order. Accept canonical and reversed order.
inline bool usbBtIdentityMatches(const uint8_t lhs[6],
                                 const uint8_t rhs[6]) {
  if (!usbBtIdentityAddressValid(lhs) || !usbBtIdentityAddressValid(rhs)) {
    return false;
  }
  bool exact = true;
  bool reversed = true;
  for (uint8_t i = 0; i < 6; ++i) {
    exact &= lhs[i] == rhs[i];
    reversed &= lhs[i] == rhs[5u - i];
  }
  return exact || reversed;
}

inline bool usbBtExtractDs3UsbIdentity(const uint8_t* report,
                                       uint16_t length,
                                       uint8_t identity[6]) {
  if (report == nullptr || identity == nullptr) return false;
  // hid-sony documents the address at raw F2 report offset four. TinyUSB
  // normally includes F2 in byte zero, but some backends return only the
  // payload after the report ID.
  const uint16_t addressOffset =
      length > 0 && report[0] == 0xF2 ? 4u : 3u;
  if (length < addressOffset + 6u) return false;
  for (uint8_t i = 0; i < 6; ++i) {
    identity[i] = report[addressOffset + i];
  }
  return usbBtIdentityAddressValid(identity);
}
