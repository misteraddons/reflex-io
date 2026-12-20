/*
 * SPDX-License-Identifier: MIT
 *
 * Windows-only four-player XGIP output. This is deliberately separate from
 * the byte-exact, donor-authenticated Xbox One console personality.
 */
#pragma once

#include <stdint.h>
#include <device/usbd_pvt.h>
#include <tusb_option.h>

#include "out_xboxone.h"

void xboxone_windows_multi_set_enabled(bool enabled);
bool xboxone_windows_multi_enabled();

const uint8_t* xboxone_windows_multi_device_descriptor();
const uint8_t* xboxone_windows_multi_configuration_descriptor();
const uint8_t* xboxone_windows_multi_device_qualifier_descriptor();
uint8_t xboxone_windows_multi_slot_count();
uint16_t xboxone_windows_multi_device_version();
const char* xboxone_windows_multi_serial();
uint16_t xboxone_windows_multi_write_compat_descriptor(
    uint8_t* buffer, uint16_t length);

uint16_t xboxone_windows_multi_interface_descriptor(
    uint8_t itfnum, uint8_t* buf, uint16_t bufsize,
    uint8_t* first_endpoint_in, uint8_t* first_endpoint_out);
void xboxone_windows_multi_init();
void xboxone_windows_multi_reset(uint8_t rhport);
uint16_t xboxone_windows_multi_open(
    uint8_t rhport, const tusb_desc_interface_t* itf_desc, uint16_t max_len);
bool xboxone_windows_multi_xfer(
    uint8_t rhport, uint8_t ep_addr, xfer_result_t result, uint32_t xferred_bytes);
bool xboxone_windows_multi_send_report(uint8_t port);
XboxOneOutputStatus xboxone_windows_multi_status();
XboxOneOutputStatus xboxone_windows_multi_slot_status(uint8_t slot);
