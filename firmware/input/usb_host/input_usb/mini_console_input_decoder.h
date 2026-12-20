#pragma once

#include <stdint.h>

#include "input_usb.h"

constexpr uint16_t INPUTUSB_VID_SONY = 0x054C;
constexpr uint16_t INPUTUSB_PID_PS_CLASSIC = 0x0CDA;
constexpr uint16_t INPUTUSB_VID_SEGA = 0x0CA3;
constexpr uint16_t INPUTUSB_PID_GENESIS_MINI = 0x0024;

bool inputusb_decode_mini_console_report(uint16_t vid, uint16_t pid,
                                         const uint8_t* report, uint16_t len,
                                         usb_input_report_t* out);
