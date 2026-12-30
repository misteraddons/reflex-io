/*
 * SPDX-License-Identifier: MIT
 * SPDX-FileCopyrightText: Copyright (c) 2026 amccomb
 */

#pragma once

#include <stdint.h>

#include "input_usb.h"
#include "switch_pro_stick_calib.h"

// Official Nintendo Switch Online controllers normally use Nintendo's 0x30
// full-input report after USB initialization and can expose the standard 0x3F
// simple-HID fallback while initialization settles. Both formats need
// controller-specific SNES, Genesis, and N64 translation. The N64 stick uses its
// own calibration where the pad gave one.
bool inputusb_is_switch_nso_input_report(const uint8_t* report, uint16_t len);
bool inputusb_decode_switch_nso_input_report(const uint8_t* report,
                                             uint16_t len,
                                             uint16_t pid,
                                             const SwitchProStickCalibration& calib,
                                             usb_input_report_t* out);
