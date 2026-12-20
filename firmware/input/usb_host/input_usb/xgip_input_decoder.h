#pragma once

#include <stdint.h>

#include "input_usb.h"

// Decode the standard Xbox One/Series GIP gamepad packet (command 0x20) into
// the transport-independent USB input frame.
bool inputusb_decode_xgip_input_report(const uint8_t* report, uint16_t len,
                                       uint16_t vid, uint16_t pid,
                                       usb_input_report_t* out);

// Apply a GIP virtual-key packet (command 0x07). Returns true only for a
// recognized Guide-key state packet.
bool inputusb_apply_xgip_virtual_key(const uint8_t* report, uint16_t len,
                                     usb_input_report_t* in_out);

// Merge one GIP packet into a pad's current report: a gamepad packet replaces
// the state but keeps Guide, which only virtual-key packets press and
// release. Guide stays down however long it is held, as Linux xpad treats it.
// Returns true when the packet was a gamepad or Guide packet.
bool inputusb_merge_xgip_report(const uint8_t* report, uint16_t len,
                                uint16_t vid, uint16_t pid,
                                usb_input_report_t* in_out);
