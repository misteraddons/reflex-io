/*
 * SPDX-License-Identifier: MIT
 * SPDX-FileCopyrightText: Copyright (c) 2024 OpenStickCommunity (gp2040-ce.info)
 *
 * TinyUSB host-side XInput/XGIP driver, ported into Reflex Adapt from the
 * GP2040-CE XInput host implementation for auth sidecar use.
 */

#pragma once

#include <stdint.h>
#include <tusb.h>
#include <host/usbh_pvt.h>

#ifndef CFG_TUH_REFLEX_XINPUT
#define CFG_TUH_REFLEX_XINPUT 4
#endif

#ifndef CFG_TUH_REFLEX_XINPUT_EPIN_BUFSIZE
#define CFG_TUH_REFLEX_XINPUT_EPIN_BUFSIZE 64
#endif

#ifndef CFG_TUH_REFLEX_XINPUT_EPOUT_BUFSIZE
#define CFG_TUH_REFLEX_XINPUT_EPOUT_BUFSIZE 64
#endif

enum UsbXInputHostType : uint8_t {
  USB_XINPUT_HOST_UNKNOWN = 0,
  USB_XINPUT_HOST_XBOX360 = 1,
  USB_XINPUT_HOST_XBOXONE = 2,
  USB_XINPUT_HOST_XBOX_CLASSIC = 3,
  USB_XINPUT_HOST_SWITCH2 = 4,
  USB_XINPUT_HOST_XBOX360_WIRELESS = 5,
  USB_XINPUT_HOST_XBOX_WIRELESS_ADAPTER = 6,
};

#ifndef USB_XINPUT_HOST_PROBE_HISTORY
#define USB_XINPUT_HOST_PROBE_HISTORY 8
#endif

struct UsbXInputHostProbe {
  uint16_t vid;
  uint16_t pid;
  uint8_t dev_addr;
  uint8_t itf_num;
  uint8_t cls;
  uint8_t subclass;
  uint8_t protocol;
  uint8_t endpoints;
  uint8_t match_type;
  uint8_t result;
};

struct UsbXInputHostStatus {
  bool supported;
  bool mounted;
  bool ready;
  uint8_t dev_addr;
  uint8_t instance;
  uint8_t type;
  uint8_t subtype;
  uint8_t itf_num;
  uint8_t ep_in;
  uint8_t ep_out;
  uint16_t ep_in_size;
  uint16_t ep_out_size;
  uint16_t vid;
  uint16_t pid;
  uint32_t probe_count;
  uint8_t last_probe_class;
  uint8_t last_probe_subclass;
  uint8_t last_probe_protocol;
  uint8_t last_probe_endpoints;
  uint8_t probe_history_count;
  uint8_t probe_history_next;
  UsbXInputHostProbe probe_history[USB_XINPUT_HOST_PROBE_HISTORY];
  uint32_t matched_probe_count;
  uint32_t open_fail_count;
  uint8_t last_open_error;
  uint32_t open_count;
  uint32_t close_count;
  uint32_t mount_count;
  uint32_t input_count;
  uint32_t output_count;
  uint32_t output_fail_count;
  uint32_t output_submit_count;
  // 0=none, 1=slot, 2=null report, 3=no OUT, 4=size, 5=not ready,
  // 6=busy, 7=claim rejected, 8=HCD submission rejected.
  uint8_t last_output_fail_reason;
  uint32_t receive_requeue_fail_count;
  uint32_t receive_submit_count;
  uint32_t receive_error_count;
  uint8_t last_receive_result;
  uint32_t magic_submit_count;
  uint32_t magic_success_count;
  uint32_t magic_fail_count;
  uint32_t magic_busy_count;
  uint8_t last_magic_result;
  uint32_t xgip_init_queue_count;
  uint32_t xgip_init_queue_drop_count;
  uint32_t xgip_ack_count;
  uint32_t xgip_rumble_request_count;
  uint32_t xgip_rumble_queue_count;
  uint32_t xgip_rumble_success_count;
  uint32_t xgip_rumble_fail_count;
  uint8_t xgip_rumble_left;
  uint8_t xgip_rumble_right;
  uint32_t wireless_presence_submit_count;
  uint32_t wireless_presence_fail_count;
  uint32_t wireless_input_count;
  uint32_t wireless_disconnect_count;
  bool xbox_wireless_adapter_seen;
  uint16_t xbox_wireless_adapter_vid;
  uint16_t xbox_wireless_adapter_pid;
  uint32_t xbox_wireless_adapter_probe_count;
  uint8_t xbox_wireless_adapter_endpoint_count;
  uint8_t xbox_wireless_adapter_endpoint_addr[8];
  uint8_t xbox_wireless_adapter_endpoint_attr[8];
  uint16_t xbox_wireless_adapter_endpoint_size[8];
  uint8_t xbox_wireless_adapter_endpoint_interval[8];
  bool xbox_wireless_adapter_loader_enabled;
  bool xbox_wireless_adapter_firmware_present;
  bool xbox_wireless_adapter_firmware_ready;
  uint8_t xbox_wireless_adapter_firmware_phase;
  uint8_t xbox_wireless_adapter_firmware_error;
  uint8_t xbox_wireless_adapter_poll_attempt;
  uint32_t xbox_wireless_adapter_firmware_bytes;
  uint32_t xbox_wireless_adapter_firmware_total;
  uint32_t xbox_wireless_adapter_control_submit_count;
  uint32_t xbox_wireless_adapter_control_success_count;
  uint32_t xbox_wireless_adapter_control_fail_count;
  uint32_t xbox_wireless_adapter_bulk_submit_count;
  uint32_t xbox_wireless_adapter_bulk_success_count;
  uint32_t xbox_wireless_adapter_bulk_fail_count;
  uint8_t xbox_wireless_adapter_last_bulk_result;
  uint32_t xbox_wireless_adapter_last_bulk_actual;
  uint32_t xbox_wireless_adapter_last_bulk_expected;
  uint32_t xbox_wireless_adapter_last_bulk_payload;
  uint32_t xbox_wireless_adapter_radio_read_submit_count;
  uint32_t xbox_wireless_adapter_radio_read_success_count;
  uint32_t xbox_wireless_adapter_radio_read_fail_count;
  uint8_t xbox_wireless_adapter_last_radio_result;
  uint8_t xbox_wireless_adapter_last_radio_ep;
  uint16_t xbox_wireless_adapter_last_radio_len;
  uint8_t xbox_wireless_adapter_last_radio_head[64];
  uint32_t xbox_wireless_adapter_radio_command_success_count;
  uint16_t xbox_wireless_adapter_last_command_len;
  uint8_t xbox_wireless_adapter_last_command_head[32];
  uint32_t xbox_wireless_adapter_radio_wlan_success_count;
  uint16_t xbox_wireless_adapter_last_wlan_len;
  uint8_t xbox_wireless_adapter_last_wlan_head[64];
  uint32_t xbox_wireless_adapter_radio_event_done_count;
  uint32_t xbox_wireless_adapter_radio_event_packet_count;
  uint32_t xbox_wireless_adapter_radio_event_button_count;
  uint32_t xbox_wireless_adapter_radio_event_lost_count;
  uint32_t xbox_wireless_adapter_radio_association_request_count;
  uint32_t xbox_wireless_adapter_radio_data_packet_count;
  uint8_t xbox_wireless_adapter_radio_last_event_type;
  uint8_t xbox_wireless_adapter_radio_last_wcid;
  uint8_t xbox_wireless_adapter_radio_last_frame_type;
  uint8_t xbox_wireless_adapter_radio_last_frame_subtype;
  uint8_t xbox_wireless_adapter_radio_last_source[6];
  uint8_t xbox_wireless_adapter_radio_last_destination[6];
  uint8_t xbox_wireless_adapter_radio_init_phase;
  uint8_t xbox_wireless_adapter_radio_init_error;
  uint32_t xbox_wireless_adapter_radio_write_submit_count;
  uint32_t xbox_wireless_adapter_radio_write_success_count;
  uint32_t xbox_wireless_adapter_radio_write_fail_count;
  uint32_t xbox_wireless_adapter_radio_efuse_poll_count;
  uint8_t xbox_wireless_adapter_radio_init_context;
  uint8_t xbox_wireless_adapter_radio_channel_index;
  uint8_t xbox_wireless_adapter_radio_channel_power;
  uint8_t xbox_wireless_adapter_radio_mac[6];
  bool xbox_wireless_adapter_radio_mac_corrected;
  uint32_t xbox_wireless_adapter_poll_count;
  uint32_t xbox_wireless_adapter_last_register;
  uint32_t switch2_wake_submit_count;
  uint32_t switch2_wake_success_count;
  uint32_t switch2_wake_fail_count;
  uint8_t switch2_wake_command;
  bool switch2_wake_ready;
  uint8_t switch2_feedback_init_step;
  uint32_t switch2_feedback_init_success_count;
  uint32_t switch2_feedback_init_fail_count;
  uint32_t switch2_rumble_success_count;
  uint32_t switch2_rumble_fail_count;
  uint8_t last_report_len;
  uint8_t last_report_head[64];
};

#ifdef __cplusplus
extern "C" {
#endif

bool usb_xinput_host_is_xbox_wireless_adapter(uint16_t vid, uint16_t pid);
bool usb_xinput_host_init(void);
void usb_xinput_host_task(void);
bool usb_xinput_host_open(uint8_t rhport, uint8_t dev_addr, tusb_desc_interface_t const* desc_itf, uint16_t max_len);
bool usb_xinput_host_set_config(uint8_t dev_addr, uint8_t itf_num);
bool usb_xinput_host_xfer_cb(uint8_t dev_addr, uint8_t ep_addr, xfer_result_t result, uint32_t xferred_bytes);
void usb_xinput_host_close(uint8_t dev_addr);

bool usb_xinput_host_mounted(uint8_t dev_addr, uint8_t instance);
uint8_t usb_xinput_host_type(uint8_t dev_addr, uint8_t instance);
bool usb_xinput_host_start(uint8_t dev_addr, uint8_t instance);
bool usb_xinput_host_send_xgip_rumble(uint8_t dev_addr, uint8_t instance,
                                      uint8_t left, uint8_t right);
bool usb_xinput_host_send_xid_rumble(uint8_t dev_addr, uint8_t instance,
                                     uint8_t left, uint8_t right);
bool usb_xinput_host_send_switch2_rumble(uint8_t dev_addr, uint8_t instance,
                                         uint8_t low_frequency,
                                         uint8_t high_frequency);
bool usb_xinput_host_send_report(uint8_t dev_addr, uint8_t instance, const uint8_t* report, uint16_t len);
UsbXInputHostStatus usb_xinput_host_status();
const usbh_class_driver_t* usb_xinput_host_driver();

#ifdef __cplusplus
}
#endif
