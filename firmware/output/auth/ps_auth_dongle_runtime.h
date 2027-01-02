#pragma once

#include <stddef.h>
#include <stdint.h>

#include "../output_mode.h"

// Mayflash MagicBoots S5 signs PS5 reports as a DualSense on boards with an
// onboard USB hub (root port 1). Explicit -DPS_AUTH_S5_PS5_PROVIDER=0/1 build
// or host-test overrides take precedence over ADAPT_FEATURE_PS5_S5_SIDECAR.
#ifndef PS_AUTH_S5_PS5_PROVIDER
  #ifdef ADAPT_FEATURE_PS5_S5_SIDECAR
    #define PS_AUTH_S5_PS5_PROVIDER 1
  #else
    #define PS_AUTH_S5_PS5_PROVIDER 0
  #endif
#endif

#ifdef ENABLE_USB_AUTH_SERIAL_TRACE
#include <Arduino.h>
#endif

#ifdef ENABLE_PS4_DONOR_ONLY_BENCH
// USB framing diagnostics only. Never retain the rejected report or its CRC.
struct Ps4RejectedFrame {
  uint32_t count;
  uint16_t length;
  uint8_t report_id;
  const char* reason;
};
#endif

struct PsAuthDongleStatus {
  bool supported;
  bool connected;
  bool signature_ready;
  bool busy;
  bool s5_unlocked;
  uint8_t root_port;
  uint8_t dev_addr;
  uint8_t instance;
  uint16_t vid;
  uint16_t pid;
  uint16_t last_vid;
  uint16_t last_pid;
  uint16_t last_desc_len;
  uint8_t last_report_count;
  bool last_descriptor_candidate;
  uint8_t protocol;
  uint8_t last_error;
  uint8_t state;
  uint8_t nonce_part;
  uint8_t signature_part;
  uint32_t get_report_count;
  uint32_t set_report_count;
  uint32_t sent_report_count;
  uint32_t input_report_count;
  uint8_t last_host_get_id;
  uint8_t last_host_set_id;
  uint16_t last_host_get_len;
  uint16_t last_host_set_len;
  uint8_t last_p5_f0_command;
  uint8_t last_p5_f0_detail;
  uint8_t last_dongle_queue_id;
  uint8_t last_dongle_queue_type;
  uint16_t last_dongle_queue_len;
  uint8_t last_dongle_get_done_id;
  uint16_t last_dongle_get_done_len;
  uint8_t last_dongle_set_done_id;
  uint16_t last_dongle_sent_len;
  uint16_t last_dongle_input_len;
  uint8_t ps5_raw_buttons0;
  uint8_t ps5_raw_buttons1;
  uint8_t ps5_raw_buttons2;
  uint8_t ps5_signed_buttons0;
  uint8_t ps5_signed_buttons1;
  uint8_t ps5_signed_buttons2;
  uint8_t ps5_f2_status0;
  uint8_t ps5_f2_status1;
  uint8_t ps5_f2_status2;
  uint8_t ps5_hash_flags;
  uint32_t ps5_hash_mismatch_count;
  uint32_t ps5_prepare_count;
  uint32_t ps5_host_submit_count;
  uint32_t ps5_queue_busy_count;
  uint32_t ps5_hash_timeout_count;
  uint32_t ps5_last_host_delta_us;
  uint32_t ps5_last_dongle_delta_us;
  uint32_t ps5_host_age_us;
  uint32_t ps5_dongle_age_us;
  uint32_t ps5_inflight_age_us;
#if defined(ADAPT_FEATURE_PS4_ARCADE_SIDECAR)
  bool ps4_arcade_reported;
#endif
#ifdef ENABLE_PS4_DONOR_ONLY_BENCH
  Ps4RejectedFrame rejected;
#endif
};

// The Mayflash MagicBoots S5 signs as a DualSense, so the console must see
// the DualSense identity and its feature reads go to the dongle live.
enum PsAuthS5ProxyResult : uint8_t {
  PS_AUTH_S5_PROXY_PENDING = 0,
  PS_AUTH_S5_PROXY_READY = 1,
  PS_AUTH_S5_PROXY_STALLED = 2,
};

#ifdef __cplusplus
extern "C" {
#endif

// The PS5 output should present the DualSense identity: an S5 has unlocked
// and is ready, or is re-enumerating after its unlock reset.
bool ps_auth_dongle_ps5_dualsense_identity();
// Called by the device side with the identity it now presents.
void ps_auth_dongle_ps5_identity_presented(bool dualsense);
// A console feature read for the S5 to answer: false means stall it.
bool ps_auth_dongle_s5_proxy_start(uint8_t report_id, uint16_t len);
uint8_t ps_auth_dongle_s5_proxy_poll(uint8_t* buffer, uint16_t* len);
void ps_auth_dongle_s5_proxy_cancel();
// 0 idle, 1-7 starting up, 8 ready, 9 failed (mayflash_s5_sidecar.inc).
uint8_t ps_auth_dongle_s5_phase();
// Bench-only: unlock, bus-reset, read 0x05/0x20/0x09, and test-sign on port 1
// without requiring OUTPUT_PS5 (keeps USB CDC live on a host PC).
bool ps_auth_dongle_s5_bench_probe();
// One "PSAUTH S5 ..." status line, without the line ending.
size_t ps_auth_dongle_s5_format_status(char* buffer, size_t size);

void ps_auth_dongle_set_output_mode(outputMode_t mode);
void ps_auth_dongle_device_connected(uint8_t dev_addr,
                                     uint8_t instance,
                                     uint16_t vid,
                                     uint16_t pid,
                                     uint8_t root_port,
                                     const uint8_t* report_desc,
                                     uint16_t desc_len);
void ps_auth_dongle_device_disconnected(uint8_t dev_addr, uint8_t instance);
bool ps_auth_dongle_is_auth_device(uint16_t vid, uint16_t pid);
// The PS5 signing dongle's identity, in every output mode: input code uses it
// to keep the dongle out of player slots without naming it.
bool ps_auth_dongle_is_ps5_provider_device(uint16_t vid, uint16_t pid);
bool ps_auth_dongle_is_auth_instance(uint8_t dev_addr, uint8_t instance);
bool ps_auth_dongle_ps5_provider_observed();
#if defined(ADAPT_FEATURE_PS4_ARCADE_SIDECAR)
// A PS4 arcade accessory is never a native PS5 report signer.
bool ps_auth_dongle_arcade_observed();
bool ps_auth_dongle_arcade_session();
bool ps_auth_dongle_arcade_definition_changed();
void ps_auth_dongle_arcade_host_detached();
#endif
// A PS5 signing dongle is mounted: only it signs PS5 input reports.
bool ps_auth_dongle_ps5_signer_connected();
// A signer that has lost an active PS5 session needs one USB reconnect.
bool ps_auth_dongle_take_ps5_usb_reconnect();
void ps_auth_dongle_ps5_usb_host_mounted();
bool ps_auth_dongle_has_provider_for_mode(outputMode_t mode);
void ps_auth_dongle_task();

uint16_t ps_auth_dongle_handle_get_report(uint8_t report_id,
                                          uint8_t* buffer,
                                          uint16_t reqlen);
bool ps_auth_dongle_handle_set_report(uint8_t report_id,
                                      const uint8_t* buffer,
                                      uint16_t reqlen);
void ps_auth_dongle_handle_get_report_response(uint8_t dev_addr,
                                               uint8_t instance,
                                               uint8_t report_id,
                                               const uint8_t* report,
                                               uint16_t len);
void ps_auth_dongle_handle_set_report_complete(uint8_t dev_addr,
                                               uint8_t instance,
                                               uint8_t report_id,
                                               uint16_t len);
void ps_auth_dongle_handle_sent_report_response(uint8_t dev_addr,
                                                uint8_t instance,
                                                const uint8_t* report,
                                                uint16_t len);
void ps_auth_dongle_handle_input_report_received(uint8_t dev_addr,
                                                 uint8_t instance,
                                                 const uint8_t* report,
                                                 uint16_t len);
bool ps_auth_dongle_prepare_ps5_output_report(const uint8_t* report,
                                              uint16_t len,
                                              uint8_t* out,
                                              uint16_t* out_len,
                                              uint16_t out_capacity);
void ps_auth_dongle_complete_ps5_output_report();

bool ps_auth_dongle_has_provider();
PsAuthDongleStatus ps_auth_dongle_status();
// Console feature requests relayed to the dongle; moves on each one.
uint32_t ps_auth_dongle_console_request_count();

#ifdef __cplusplus
}
#endif

#ifdef ENABLE_USB_AUTH_SERIAL_TRACE
void ps_auth_dongle_trace_flush(Print& out);
void ps_auth_dongle_debug_ps5_simulate(Print& out);
#endif
