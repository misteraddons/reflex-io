#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct bt_dev;
struct bt_hci_pkt;
struct Esp32SpiBtOutputFrame;
struct Esp32SpiBtOutputStatus;
struct Esp32SpiBtOutputDiagnostics;
struct Esp32SpiBtOutputRadioDiagnostics;

#define ADAPT_BT_OUTPUT_HCI_ACL_UNTRACKED 0u
#define ADAPT_BT_OUTPUT_HCI_ACL_DROP 0xFFFFFFFEu
#define ADAPT_BT_OUTPUT_HCI_ACL_DEFER 0xFFFFFFFFu
#define ADAPT_BT_OUTPUT_TRACE_DEPTH 8u

#define ADAPT_BT_OUTPUT_TRACE_SET_FRAME (1u << 0)
#define ADAPT_BT_OUTPUT_TRACE_QUEUED (1u << 1)
#define ADAPT_BT_OUTPUT_TRACE_DEQUEUED (1u << 2)
#define ADAPT_BT_OUTPUT_TRACE_PRE_VHCI (1u << 3)
#define ADAPT_BT_OUTPUT_TRACE_POST_VHCI (1u << 4)
#define ADAPT_BT_OUTPUT_TRACE_COMPLETED (1u << 5)

struct AdaptBtOutputTraceEntry {
  uint32_t trace_id;
  uint32_t connection_generation;
  uint32_t frame_revision;
  uint32_t hci_completion_target;
  uint32_t buttons;
  uint8_t frame_sequence;
  uint8_t flags;
  uint16_t reserved;
  uint64_t set_frame_us;
  uint64_t queued_us;
  uint64_t dequeued_us;
  uint64_t pre_vhci_us;
  uint64_t post_vhci_us;
  uint64_t completed_us;
};

bool adapt_bt_output_enabled(void);
bool adapt_bt_output_ready(void);
bool adapt_bt_output_bonded(void);
void adapt_bt_output_set_enabled(bool enabled);
void adapt_bt_output_set_advertising(bool advertising);
void adapt_bt_output_connection_open(
    struct bt_dev* device, uint16_t handle, const uint8_t peer_addr[6],
    uint16_t interval, uint16_t latency, uint16_t supervision_timeout);
void adapt_bt_output_connection_event(
    uint16_t handle, uint8_t status, uint8_t reason);
void adapt_bt_output_connection_close(uint16_t handle);
uint16_t adapt_bt_output_connection_handle(void);
bool adapt_bt_output_radio_query_context(
    uint16_t* handle, uint32_t* connection_generation);
bool adapt_bt_output_connection_matches(
    uint16_t handle, uint32_t connection_generation);
void adapt_bt_output_radio_set_pending(
    uint16_t handle, uint32_t connection_generation,
    bool rssi_pending, bool channel_map_pending);
void adapt_bt_output_radio_rssi_result(
    uint16_t handle, uint32_t connection_generation,
    uint8_t status, int8_t rssi_dbm);
void adapt_bt_output_radio_channel_map_result(
    uint16_t handle, uint32_t connection_generation,
    uint8_t status, const uint8_t channel_map[5],
    uint16_t query_duration_ms);
void adapt_bt_output_set_encrypted(uint16_t handle, bool encrypted);
bool adapt_bt_output_can_accept_peer(const uint8_t peer_addr[6]);
bool adapt_bt_output_can_pair(const uint8_t peer_addr[6]);
bool adapt_bt_output_link_key_request(
    const uint8_t peer_addr[6], uint8_t link_key[16]);
bool adapt_bt_output_store_link_key(
    const uint8_t peer_addr[6], const uint8_t link_key[16], uint8_t key_type);
void adapt_bt_output_auth_complete(uint16_t handle, uint8_t status);
void adapt_bt_output_ssp_complete(const uint8_t peer_addr[6], uint8_t status);
void adapt_bt_output_mode_change(
    uint16_t handle, uint8_t status, uint8_t mode, uint16_t interval);
bool adapt_bt_output_take_reconnect_target(uint8_t peer_addr[6]);
void adapt_bt_output_set_reconnect_active(bool active);
void adapt_bt_output_note_initiated_connection(bool initiated);
bool adapt_bt_output_take_initiate_auth(uint16_t* handle);
bool adapt_bt_output_take_initiate_encrypt(uint16_t* handle);
bool adapt_bt_output_take_qos_setup(uint16_t* handle);
bool adapt_bt_output_take_security_disconnect(uint16_t* handle);
bool adapt_bt_output_forget_bond(void);
bool adapt_bt_output_set_persona(uint8_t persona);
const char* adapt_bt_output_device_name(void);
void adapt_bt_output_acl_handler(
    struct bt_dev* device, struct bt_hci_pkt* packet, uint32_t len);
void adapt_bt_output_set_frame(const struct Esp32SpiBtOutputFrame* frame);
void adapt_bt_output_copy_status(struct Esp32SpiBtOutputStatus* status);
void adapt_bt_output_copy_diagnostics(
    struct Esp32SpiBtOutputDiagnostics* diagnostics);
void adapt_bt_output_copy_radio_diagnostics(
    struct Esp32SpiBtOutputRadioDiagnostics* diagnostics);
bool adapt_bt_output_tx_dequeued(
    const uint8_t* packet_data, uint32_t packet_length,
    uint32_t connection_generation);
void adapt_bt_output_set_hci_acl_capacity(uint16_t packet_count);
void adapt_bt_output_set_notification_window(uint8_t packet_count);
void adapt_bt_output_trace_configure(bool enabled, bool clear);
size_t adapt_bt_output_copy_trace(
    struct AdaptBtOutputTraceEntry* entries, size_t entry_count,
    bool* enabled, uint32_t* overwritten);
bool adapt_bt_output_hci_acl_will_send(
    const uint8_t* packet_data, uint32_t packet_length,
    uint32_t connection_generation, uint32_t reservation_token);

void adapt_bt_output_hci_acl_cancel(uint32_t reservation_token);
uint32_t adapt_bt_output_hci_acl_reserve(
    const uint8_t* packet_data, uint32_t packet_length,
    uint32_t connection_generation);
void adapt_bt_output_hci_acl_pre_send(uint32_t reservation_token);
void adapt_bt_output_hci_acl_submitted(
    const uint8_t* packet_data, uint32_t packet_length,
    uint32_t connection_generation, uint32_t reservation_token);
void adapt_bt_output_hci_acl_completed(
    uint16_t handle, uint16_t completed_packets);
void adapt_bt_output_hci_reset_epoch(void);
bool adapt_bt_output_hci_reset_required(void);
void adapt_bt_output_task(void);

#ifdef __cplusplus
}
#endif
