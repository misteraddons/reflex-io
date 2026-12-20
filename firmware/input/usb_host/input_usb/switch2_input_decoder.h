/*
 * SPDX-License-Identifier: MIT
 * SPDX-FileCopyrightText: Copyright (c) 2026 amccomb
 */

#pragma once

#include <stdint.h>

#include "input_usb.h"

// Switch 2 Pro Controller wired USB input uses a 64-byte Nintendo report with
// report ID 0x09 after the controller has been woken over its vendor interface.
bool inputusb_is_switch2_input_report(const uint8_t* report, uint16_t len);
bool inputusb_decode_switch2_input_report(const uint8_t* report, uint16_t len,
                                          usb_input_report_t* out);
