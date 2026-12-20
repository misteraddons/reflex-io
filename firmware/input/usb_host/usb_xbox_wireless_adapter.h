/*
 * SPDX-License-Identifier: MIT
 * SPDX-FileCopyrightText: Copyright (c) 2026 amccomb
 */

#pragma once

#include <stdint.h>
#include <tusb.h>

enum XboxWirelessFirmwarePhase : uint8_t {
  XBOX_WIRELESS_FW_DISABLED = 0,
  XBOX_WIRELESS_FW_OPEN = 1,
  XBOX_WIRELESS_FW_CHECK = 2,
  XBOX_WIRELESS_FW_RESET_PATCH_READ = 3,
  XBOX_WIRELESS_FW_RESET_PATCH_WRITE = 4,
  XBOX_WIRELESS_FW_RESET_IVB = 5,
  XBOX_WIRELESS_FW_RESET_POLL = 6,
  XBOX_WIRELESS_FW_DMA_INIT = 7,
  XBOX_WIRELESS_FW_CHUNK_ADDR = 8,
  XBOX_WIRELESS_FW_CHUNK_LEN = 9,
  XBOX_WIRELESS_FW_CHUNK_BULK = 10,
  XBOX_WIRELESS_FW_CHUNK_POLL = 11,
  XBOX_WIRELESS_FW_FINAL_ZERO = 12,
  XBOX_WIRELESS_FW_FINAL_IVB = 13,
  XBOX_WIRELESS_FW_FINAL_POLL = 14,
  XBOX_WIRELESS_FW_READY = 15,
  XBOX_WIRELESS_FW_FAILED = 16,
};

struct XboxWirelessAdapterStatus {
  bool enabled;
  bool opened;
  bool mounted;
  bool firmware_present;
  bool firmware_ready;
  uint8_t dev_addr;
  uint8_t itf_num;
  uint8_t ep_command_in;
  uint8_t ep_wlan_in;
  uint8_t ep_firmware_out;
  uint8_t phase;
  uint8_t error;
  uint8_t poll_attempt;
  uint32_t firmware_bytes;
  uint32_t firmware_total;
  uint32_t control_submit_count;
  uint32_t control_success_count;
  uint32_t control_fail_count;
  uint32_t bulk_submit_count;
  uint32_t bulk_success_count;
  uint32_t bulk_fail_count;
  uint8_t last_bulk_result;
  uint32_t last_bulk_actual;
  uint32_t last_bulk_expected;
  uint32_t last_bulk_payload;
  uint32_t radio_read_submit_count;
  uint32_t radio_read_success_count;
  uint32_t radio_read_fail_count;
  uint8_t last_radio_result;
  uint8_t last_radio_ep;
  uint16_t last_radio_len;
  uint8_t last_radio_head[64];
  uint32_t radio_command_success_count;
  uint16_t last_command_len;
  uint8_t last_command_head[32];
  uint32_t radio_wlan_success_count;
  uint16_t last_wlan_len;
  uint8_t last_wlan_head[64];
  uint32_t radio_event_done_count;
  uint32_t radio_event_packet_count;
  uint32_t radio_event_button_count;
  uint32_t radio_event_lost_count;
  uint32_t radio_association_request_count;
  uint32_t radio_data_packet_count;
  uint32_t radio_association_response_count;
  uint32_t radio_pair_request_count;
  uint32_t radio_pair_response_count;
  uint32_t radio_client_error_count;
  uint8_t radio_client_phase;
  uint8_t radio_client_wcid;
  uint8_t radio_client_address[6];
  bool pairing_active;
  bool pairing_requested;
  uint8_t pairing_update_phase;
  uint32_t pairing_request_count;
  uint32_t pairing_cancel_count;
  uint32_t pairing_timeout_count;
  uint32_t pairing_beacon_update_count;
  uint32_t pairing_error_count;
  uint8_t radio_last_event_type;
  uint8_t radio_last_wcid;
  uint8_t radio_last_frame_type;
  uint8_t radio_last_frame_subtype;
  uint8_t radio_last_source[6];
  uint8_t radio_last_destination[6];
  uint8_t radio_init_phase;
  uint8_t radio_init_error;
  uint32_t radio_write_submit_count;
  uint32_t radio_write_success_count;
  uint32_t radio_write_fail_count;
  uint32_t radio_efuse_poll_count;
  uint8_t radio_init_context;
  uint8_t radio_channel_index;
  uint8_t radio_channel_power;
  uint8_t radio_mac[6];
  bool radio_mac_corrected;
  uint32_t poll_count;
  uint32_t last_register;
};

void usb_xbox_wireless_adapter_init();
bool usb_xbox_wireless_adapter_open(
    uint8_t dev_addr, const tusb_desc_interface_t* desc_itf,
    uint16_t max_len);
bool usb_xbox_wireless_adapter_set_config(uint8_t dev_addr,
                                           uint8_t itf_num);
bool usb_xbox_wireless_adapter_xfer_cb(uint8_t dev_addr, uint8_t ep_addr,
                                        xfer_result_t result,
                                        uint32_t xferred_bytes);
void usb_xbox_wireless_adapter_task();
void usb_xbox_wireless_adapter_close(uint8_t dev_addr);
bool usb_xbox_wireless_adapter_owns(uint8_t dev_addr);
bool usb_xbox_wireless_adapter_bus_exclusive();
bool usb_xbox_wireless_adapter_transport_ready();
bool usb_xbox_wireless_adapter_set_pairing(bool enable);
uint32_t usb_xbox_wireless_adapter_pairing_remaining_ms();
XboxWirelessAdapterStatus usb_xbox_wireless_adapter_status();
