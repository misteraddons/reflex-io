#pragma once

#include <stdint.h>

#include "input_usb.h"

bool inputusb_is_sonik_dinput_device(uint16_t vid, uint16_t pid);

const char* inputusb_sonik_dinput_device_name(uint16_t vid, uint16_t pid);

bool inputusb_decode_sonik_dinput_report(uint16_t vid, uint16_t pid,
                                         const uint8_t* report, uint16_t len,
                                         usb_input_report_t* out);
