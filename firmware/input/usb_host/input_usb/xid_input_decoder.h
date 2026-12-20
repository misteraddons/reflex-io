#pragma once

#include <stdint.h>

#include "input_usb.h"

// Decode the Original Xbox/XID 20-byte input report into the shared USB
// controller frame. Original Xbox face and white/black buttons are analog.
bool inputusb_decode_xid_input_report(const uint8_t* report, uint16_t len,
                                      usb_input_report_t* out);
