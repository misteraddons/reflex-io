/* Changed by MiSTer Addons from upstream BlueRetro; see UPSTREAM.md.
 * Copyright (c) 2019-2025, Jacques Gagnon
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdio.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/ringbuf.h>
#include "host.h"
#include "l2cap.h"
#include "mon.h"
#include "hci.h"
#include "att.h"
#include "att_hid.h"
#include "smp.h"
#include "adapt_le_advertisement.h"
#include "tools/util.h"
#include "system/led.h"
#include "adapter/config.h"
#include "wired/wired_bare.h"
#ifdef ADAPT_BLUERETRO_BT_OUTPUT_EXPERIMENTAL
#include "adapt/reflex_bt_output.h"
#endif
#include "zephyr/uuid.h"

#define BT_INQUIRY_MAX 10

#define BT_COD_MAJOR_MASK 0x1F
#define BT_COD_MAJOR_PERIPHERAL 0x05
#define BT_COD_MINOR_MASK 0x3C
#define BT_COD_MINOR_JOYSTICK 0x04
#define BT_COD_MINOR_GAMEPAD 0x08
#define BT_COD_MINOR_REMOTE_CONTROL 0x0C

static bool bt_hci_cod_is_game_controller(const uint8_t cod[3]) {
    if (cod == NULL || (cod[1] & BT_COD_MAJOR_MASK) !=
            BT_COD_MAJOR_PERIPHERAL) {
        return false;
    }

    switch (cod[0] & BT_COD_MINOR_MASK) {
        case BT_COD_MINOR_JOYSTICK:
        case BT_COD_MINOR_GAMEPAD:
        case BT_COD_MINOR_REMOTE_CONTROL:
            return true;
        default:
            return false;
    }
}

static const uint8_t *bt_hci_inquiry_first_cod(
        const struct bt_hci_pkt *packet) {
    if (packet == NULL || packet->evt_hdr.len < 1 ||
            packet->evt_data[0] == 0) {
        return NULL;
    }

    size_t cod_offset = 0;
    switch (packet->evt_hdr.evt) {
        case BT_HCI_EVT_INQUIRY_RESULT:
            /* Standard inquiry groups fields into arrays: address (6), page
             * scan repetition (1), page-scan period/reserved (1), page-scan
             * mode/reserved (1), class-of-device, then clock offset. */
            cod_offset = 1u + (size_t)packet->evt_data[0] * 9u;
            break;
        case BT_HCI_EVT_INQUIRY_RESULT_WITH_RSSI:
        case BT_HCI_EVT_EXTENDED_INQUIRY_RESULT:
            /* RSSI/extended results place the first class after address,
             * page mode, and reserved. */
            cod_offset = 9u;
            break;
        default:
            return NULL;
    }

    if (cod_offset + 3u > packet->evt_hdr.len) {
        return NULL;
    }
    return &packet->evt_data[cod_offset];
}

static bool bt_hci_inquiry_eir_contains_text(
        const struct bt_hci_pkt *packet, const char *text,
        size_t text_length) {
    if (packet == NULL || text == NULL || text_length == 0 ||
            packet->evt_hdr.evt != BT_HCI_EVT_EXTENDED_INQUIRY_RESULT ||
            packet->evt_hdr.len <
                sizeof(struct bt_hci_evt_extended_inquiry_result)) {
        return false;
    }

    const struct bt_hci_evt_extended_inquiry_result *result =
        (const struct bt_hci_evt_extended_inquiry_result *)packet->evt_data;
    size_t offset = 0;
    while (offset < sizeof(result->eir)) {
        const uint8_t field_length = result->eir[offset++];
        if (field_length == 0) break;
        if ((size_t)field_length > sizeof(result->eir) - offset) {
            return false;
        }
        const uint8_t type = result->eir[offset];
        if ((type == BT_DATA_NAME_SHORTENED ||
                type == BT_DATA_NAME_COMPLETE) && field_length > 1 &&
                adapt_le_adv_contains_text(result->eir + offset + 1,
                    (size_t)field_length - 1u, text, text_length)) {
            return true;
        }
        offset += field_length;
    }
    return false;
}

typedef void (*bt_cmd_func_t)(void *param);

struct bt_hci_cmd_cp {
    bt_cmd_func_t cmd;
    void *cp;
};

struct bt_hci_le_cb {
    struct bt_dev *device;
    bt_hci_le_cb_t callback;
};

static const char bt_default_pin[][5] = {
    "0000",
    "1234",
    "1111",
};

static const struct bt_hci_cp_set_event_filter clr_evt_filter = {
    .filter_type = BT_BREDR_FILTER_TYPE_CLEAR,
};

static const struct bt_hci_cp_set_event_filter inquiry_evt_filter = {
    .filter_type = BT_BREDR_FILTER_TYPE_INQUIRY,
    .condition_type = BT_BDEDR_COND_TYPE_CLASS,
    .inquiry_class.dev_class = {0x00, 0x05, 0x00},
    .inquiry_class.dev_class_mask = {0x00, 0x1F, 0x00},
};

static const struct bt_hci_cp_set_event_filter conn_evt_filter = {
    .filter_type = BT_BREDR_FILTER_TYPE_CONN,
    .condition_type = BT_BDEDR_COND_TYPE_CLASS,
    .conn_class.dev_class = {0x00, 0x05, 0x00},
    .conn_class.dev_class_mask = {0x00, 0x1F, 0x00},
    .conn_class.auto_accept_flag =  BT_BREDR_AUTO_OFF,
};

static uint32_t bt_hci_pkt_retry = 0;
static uint32_t bt_nb_inquiry = 0;
static uint8_t local_bdaddr[6];
static uint32_t bt_config_state = 0;
static uint16_t bt_config_expected_opcode = 0;
static bool bt_config_command_pending = false;
/*
 * bt_host_task starts before bt_hci_init() runs. Only bt_hci_init() may start
 * the first configuration pass: a second pass ends in a late HCI Reset, which
 * clears Simple Pairing Mode and makes pads fall back to legacy PIN pairing.
 */
static volatile bool bt_config_service_enabled = false;
static bool bt_config_dispatching = false;
static bool bt_config_ready = false;
static int64_t bt_config_retry_after_us = 0;
static bool bt_config_final_failed = false;
static bool bt_config_final_dispatching = false;
static uint32_t inquiry_state = 0;
static uint32_t inquiry_override = 0;
static bool input_suspend_requested = false;
static bool input_suspended = false;
enum bt_hci_discovery_scan_step {
    BT_HCI_DISCOVERY_SCAN_IDLE = 0,
    BT_HCI_DISCOVERY_SCAN_WAIT_DISABLE,
    BT_HCI_DISCOVERY_SCAN_WAIT_CLASSIC_PAGE,
    BT_HCI_DISCOVERY_SCAN_WAIT_PARAMS,
    BT_HCI_DISCOVERY_SCAN_WAIT_ENABLE,
};
static enum bt_hci_discovery_scan_step discovery_scan_step =
    BT_HCI_DISCOVERY_SCAN_IDLE;
static bool discovery_scan_desired_active = false;
static bool discovery_scan_transition_active = false;
static bool discovery_scan_command_failed = false;
static uint32_t discovery_scan_command_ordinal = 0;
static int64_t discovery_classic_start_due_us = 0;
#define BT_HCI_BLE_ONLY_INQUIRY_US 5000000LL
static portMUX_TYPE input_admission_mux = portMUX_INITIALIZER_UNLOCKED;
static uint32_t input_event_dispatch_depth = 0;
static uint8_t bonded_connect_addr[6];
static int64_t bonded_connect_until_us = 0;
#define BT_HCI_BONDED_CONNECT_TIMEOUT_US 15000000LL

#define BT_HCI_INPUT_TRANSITION_TIMEOUT_US 3500000LL
#define BT_HCI_INPUT_DISCONNECT_DEPTH (BT_MAX_DEV + 2)

enum bt_hci_input_transition_state {
    BT_HCI_INPUT_TRANSITION_IDLE = 0,
    BT_HCI_INPUT_TRANSITION_WAIT_CONFIG,
    BT_HCI_INPUT_TRANSITION_SUSPENDING,
    BT_HCI_INPUT_TRANSITION_RESUMING,
    BT_HCI_INPUT_TRANSITION_FAILED,
};

enum bt_hci_tracked_command {
    BT_HCI_TRACK_BREDR_SCAN = 0,
    BT_HCI_TRACK_PERIODIC_INQUIRY_STOP,
    BT_HCI_TRACK_LE_SCAN,
    BT_HCI_TRACK_LE_CONNECT_CANCEL,
    BT_HCI_TRACK_LE_ADVERTISING,
    BT_HCI_TRACK_LE_SCAN_PARAM,
    BT_HCI_TRACK_CONNECT_CANCEL,
    BT_HCI_TRACK_PERIODIC_INQUIRY_START,
    BT_HCI_TRACK_COUNT,
};

static enum bt_hci_input_transition_state input_transition_state =
    BT_HCI_INPUT_TRANSITION_IDLE;
static uint32_t input_transition_pending_commands = 0;
static uint32_t input_transition_command_first[BT_HCI_TRACK_COUNT];
static uint32_t input_transition_command_targets[BT_HCI_TRACK_COUNT];
static uint32_t bt_hci_tracked_issued[BT_HCI_TRACK_COUNT];
static uint32_t bt_hci_tracked_completed[BT_HCI_TRACK_COUNT];
static uint32_t bt_config_final_pending_commands = 0;
static uint32_t bt_config_final_command_first[BT_HCI_TRACK_COUNT];
static uint32_t bt_config_final_command_targets[BT_HCI_TRACK_COUNT];
static uint16_t input_disconnect_handles[BT_HCI_INPUT_DISCONNECT_DEPTH];
static uint8_t input_disconnect_count = 0;
static int64_t input_transition_started_us = 0;
static bool input_transition_target = false;
static bool input_transition_failed = false;
static bool input_transition_dispatching = false;
#ifdef ADAPT_BLUERETRO_BT_OUTPUT_EXPERIMENTAL
static bool output_mode_enabled = false;
static bool output_mode_teardown = false;
#define BT_OUTPUT_SCAN_COMMAND_DEPTH 16
static uint8_t output_scan_command_targets[BT_OUTPUT_SCAN_COMMAND_DEPTH];
static uint8_t output_scan_command_read = 0;
static uint8_t output_scan_command_write = 0;
static uint8_t output_scan_command_count = 0;
static uint8_t output_scan_desired = BT_BREDR_SCAN_DISABLED;
static uint8_t output_scan_applied = BT_BREDR_SCAN_DISABLED;
static bool output_scan_in_flight = false;
static bool output_reconnect_active = false;
static uint8_t output_reconnect_addr[6] = {0};
static uint16_t output_shared_acl_capacity = 1;

#define BT_OUTPUT_RADIO_SAMPLE_INTERVAL_US 1000000LL
#define BT_OUTPUT_RADIO_COMMAND_TIMEOUT_US 2000000LL
#define BT_OUTPUT_RADIO_LOCAL_FAILURE 0xFF

enum bt_hci_output_radio_stage {
    BT_HCI_OUTPUT_RADIO_IDLE = 0,
    BT_HCI_OUTPUT_RADIO_RSSI_PENDING,
    BT_HCI_OUTPUT_RADIO_CHANNEL_READY,
    BT_HCI_OUTPUT_RADIO_CHANNEL_PENDING,
};

static portMUX_TYPE output_radio_mux = portMUX_INITIALIZER_UNLOCKED;
static enum bt_hci_output_radio_stage output_radio_stage =
    BT_HCI_OUTPUT_RADIO_IDLE;
static uint16_t output_radio_handle = 0;
static uint32_t output_radio_generation = 0;
static int64_t output_radio_cycle_started_us = 0;
static int64_t output_radio_command_started_us = 0;
static int64_t output_radio_last_sample_us = 0;

static void bt_hci_update_output_acl_capacity(void) {
    const uint16_t packet_count =
        output_shared_acl_capacity != 0 ? output_shared_acl_capacity : 1;
    adapt_bt_output_set_hci_acl_capacity(packet_count);
}

static bool bt_hci_output_scan_track(uint8_t scan_enable) {
    if (output_scan_command_count >= BT_OUTPUT_SCAN_COMMAND_DEPTH) {
        printf("# BT output scan command tracker full\n");
        adapt_bt_output_set_advertising(false);
        return false;
    }
    output_scan_command_targets[output_scan_command_write] = scan_enable;
    output_scan_command_write =
        (uint8_t)((output_scan_command_write + 1) % BT_OUTPUT_SCAN_COMMAND_DEPTH);
    output_scan_command_count++;
    output_scan_in_flight = true;
    return true;
}

static bool bt_hci_output_scan_pop(uint8_t *scan_enable) {
    if (scan_enable == NULL || output_scan_command_count == 0) return false;
    *scan_enable = output_scan_command_targets[output_scan_command_read];
    output_scan_command_read =
        (uint8_t)((output_scan_command_read + 1) % BT_OUTPUT_SCAN_COMMAND_DEPTH);
    output_scan_command_count--;
    output_scan_in_flight = output_scan_command_count != 0;
    return true;
}

static void bt_hci_output_scan_rollback_tail(void) {
    if (output_scan_command_count == 0) return;
    output_scan_command_write = (uint8_t)(
        (output_scan_command_write + BT_OUTPUT_SCAN_COMMAND_DEPTH - 1u) %
        BT_OUTPUT_SCAN_COMMAND_DEPTH);
    output_scan_command_count--;
    output_scan_in_flight = output_scan_command_count != 0;
}

static void bt_hci_output_scan_state_reset(void) {
    output_scan_command_read = 0;
    output_scan_command_write = 0;
    output_scan_command_count = 0;
    output_scan_desired = BT_BREDR_SCAN_DISABLED;
    output_scan_applied = BT_BREDR_SCAN_DISABLED;
    output_scan_in_flight = false;
    output_reconnect_active = false;
    memset(output_reconnect_addr, 0, sizeof(output_reconnect_addr));
    adapt_bt_output_set_reconnect_active(false);
    adapt_bt_output_set_advertising(false);
}

static void bt_hci_output_radio_reset(void) {
    portENTER_CRITICAL(&output_radio_mux);
    output_radio_stage = BT_HCI_OUTPUT_RADIO_IDLE;
    output_radio_handle = 0;
    output_radio_generation = 0;
    output_radio_cycle_started_us = 0;
    output_radio_command_started_us = 0;
    output_radio_last_sample_us = 0;
    portEXIT_CRITICAL(&output_radio_mux);
}
#endif
static RingbufHandle_t randq_hdl, encryptq_hdl;
static char local_name[24] = "BlueRetro";

static bool bt_hci_cmd(uint16_t opcode, uint32_t cp_len);
//static void bt_hci_cmd_inquiry(void *cp);
//static void bt_hci_cmd_inquiry_cancel(void *cp);
static void bt_hci_cmd_periodic_inquiry(void *cp);
static void bt_hci_cmd_exit_periodic_inquiry(void *cp);
static bool bt_hci_cmd_connect(const void *bdaddr, uint8_t page_scan_rep_mode);
#ifdef ADAPT_BLUERETRO_BT_OUTPUT_EXPERIMENTAL
static void bt_hci_cmd_connect_cancel(const void *bdaddr);
#endif
static void bt_hci_cmd_disconnect(void *handle, uint8_t reason);
static void bt_hci_cmd_accept_conn_req(void *bdaddr);
static void bt_hci_cmd_reject_conn_req(void *bdaddr, uint8_t reason);
static void bt_hci_cmd_link_key_neg_reply(void *bdaddr);
static void bt_hci_cmd_pin_code_reply(void *cp);
static void bt_hci_cmd_pin_code_neg_reply(void *bdaddr);
static void bt_hci_cmd_auth_requested(void *handle);
static void bt_hci_cmd_set_conn_encrypt(void *handle);
static void bt_hci_cmd_remote_name_request(void *bdaddr);
static void bt_hci_cmd_read_remote_features(void *handle);
static void bt_hci_cmd_read_remote_ext_features(void *handle);
//static void bt_hci_cmd_read_remote_version_info(uint16_t handle);
static void bt_hci_cmd_io_capability_reply(void *bdaddr);
static void bt_hci_cmd_user_confirm_reply(void *bdaddr);
static void bt_hci_cmd_sniff_mode(void *handle, uint16_t interval);
static void bt_hci_cmd_exit_sniff_mode(void *handle);
static void bt_hci_cmd_switch_role(void *cp);
//static void bt_hci_cmd_read_link_policy(void *handle);
//static void bt_hci_cmd_write_link_policy(void *cp);
//static void bt_hci_cmd_read_default_link_policy(void *cp);
static void bt_hci_cmd_write_default_link_policy(void *cp);
static void bt_hci_cmd_set_event_mask(void *cp);
static void bt_hci_cmd_reset(void *cp);
static void bt_hci_cmd_set_event_filter(void *cp);
static void bt_hci_cmd_read_stored_link_key(void *cp);
static void bt_hci_cmd_delete_stored_link_key(void *cp);
static void bt_hci_cmd_write_local_name(void *cp);
static void bt_hci_cmd_read_local_name(void *cp);
static void bt_hci_cmd_write_conn_accept_timeout(void *cp);
static void bt_hci_cmd_write_page_scan_timeout(void *cp);
static void bt_hci_cmd_write_page_scan_activity(void *cp);
static void bt_hci_cmd_write_inquiry_scan_activity(void *cp);
static void bt_hci_cmd_write_auth_enable(void *cp);
static void bt_hci_cmd_read_page_scan_activity(void *cp);
static void bt_hci_cmd_read_class_of_device(void *cp);
static void bt_hci_cmd_write_class_of_device(void *cp);
static void bt_hci_cmd_read_voice_setting(void *cp);
static void bt_hci_cmd_write_hold_mode_act(void *cp);
static void bt_hci_cmd_read_num_supported_iac(void *cp);
static void bt_hci_cmd_read_current_iac_lap(void *cp);
static void bt_hci_cmd_write_inquiry_mode(void *cp);
static void bt_hci_cmd_read_page_scan_type(void *cp);
static void bt_hci_cmd_write_page_scan_type(void *cp);
static void bt_hci_cmd_write_ssp_mode(void *cp);
static void bt_hci_cmd_read_inquiry_rsp_tx_pwr_lvl(void *cp);
static void bt_hci_cmd_write_le_host_supp(void *cp);
static void bt_hci_cmd_read_local_version_info(void *cp);
static void bt_hci_cmd_le_set_event_mask(void *cp);
static void bt_hci_cmd_read_supported_commands(void *cp);
static void bt_hci_cmd_read_local_features(void *cp);
static void bt_hci_cmd_read_local_ext_features(void *cp);
static void bt_hci_cmd_read_buffer_size(void *cp);
static void bt_hci_cmd_read_bd_addr(void *cp);
//static void bt_hci_cmd_read_data_block_size(void *cp);
//static void bt_hci_cmd_read_local_codecs(void *cp);
//static void bt_hci_cmd_read_local_sp_options(void *cp);
#ifdef CONFIG_BLUERETRO_BT_SSP_DBG
static void bt_hci_cmd_write_ssp_dbg_mode(void *cp);
#endif
static void bt_hci_cmd_le_read_buffer_size(void *cp);
static void bt_hci_cmd_le_set_adv_param(void *cp);
static void bt_hci_cmd_le_set_adv_data(void *cp);
static void bt_hci_cmd_le_set_scan_rsp_data(void *cp);
static void bt_hci_cmd_le_set_adv_enable(void *cp);
static void bt_hci_cmd_le_set_scan_param_active(void);
static void bt_hci_cmd_le_set_scan_param_passive(void);
static void bt_hci_cmd_le_set_scan_enable(uint32_t enable);
static void bt_hci_cmd_le_create_conn(void *bdaddr_le);
static void bt_hci_cmd_le_read_wl_size(void *cp);
static void bt_hci_cmd_le_clear_wl(void *cp);
static void bt_hci_cmd_le_add_dev_to_wl(void *bdaddr_le);
static void bt_hci_cmd_le_conn_update(struct hci_cp_le_conn_update *cp);
//static void bt_hci_cmd_le_read_remote_features(uint16_t handle);
static void bt_hci_cmd_le_encrypt(const uint8_t *key, uint8_t *plaintext);
static void bt_hci_cmd_le_rand(void);
static void bt_hci_cmd_le_start_encryption(uint16_t handle, uint64_t rand, uint16_t ediv, uint8_t *ltk);
//static void bt_hci_cmd_le_set_ext_scan_param(void *cp);
//static void bt_hci_cmd_le_set_ext_scan_enable(void *cp);
static void bt_hci_le_meta_evt_hdlr(struct bt_hci_pkt *bt_hci_evt_pkt);
static void bt_hci_q_conf(uint32_t next);
static void bt_hci_start_inquiry_cfg_check(void *cp);
static void bt_hci_load_le_accept_list(void *cp);
static void bt_hci_set_device_name(void);
static void bt_hci_begin_input_transition(void);
static void bt_hci_recover_input_transition(const char *reason);
static bool bt_hci_track_input_disconnect(uint16_t handle);
static bool bt_hci_complete_input_disconnect(uint16_t handle);
static void bt_hci_request_discovery_scan(bool active);
static void bt_hci_service_discovery_scan(void);
static void bt_hci_discovery_scan_command_complete(uint32_t index, uint32_t ordinal, uint8_t status);

static const struct bt_hci_cmd_cp bt_hci_config[] = {
    {bt_hci_cmd_reset, NULL},
    {bt_hci_cmd_read_local_features, NULL},
    {bt_hci_cmd_read_local_version_info, NULL},
    {bt_hci_cmd_read_bd_addr, NULL},
    {bt_hci_cmd_read_buffer_size, NULL},
    {bt_hci_cmd_read_class_of_device, NULL},
    {bt_hci_cmd_read_local_name, NULL},
    {bt_hci_cmd_read_voice_setting, NULL},
    {bt_hci_cmd_read_num_supported_iac, NULL},
    {bt_hci_cmd_read_current_iac_lap, NULL},
    {bt_hci_cmd_set_event_filter, (void *)&clr_evt_filter},
    {bt_hci_cmd_write_conn_accept_timeout, NULL},
    {bt_hci_cmd_read_supported_commands, NULL},
    {bt_hci_cmd_write_ssp_mode, NULL},
    {bt_hci_cmd_write_inquiry_mode, NULL},
    {bt_hci_cmd_read_inquiry_rsp_tx_pwr_lvl, NULL},
    {bt_hci_cmd_read_local_ext_features, NULL},
    {bt_hci_cmd_read_stored_link_key, NULL},
    {bt_hci_cmd_read_page_scan_activity, NULL},
    {bt_hci_cmd_read_page_scan_type, NULL},
    {bt_hci_cmd_write_le_host_supp, NULL},
    {bt_hci_cmd_le_read_wl_size, NULL},
    {bt_hci_cmd_le_clear_wl, NULL},
    {bt_hci_load_le_accept_list, NULL},
    {bt_hci_cmd_delete_stored_link_key, NULL},
    {bt_hci_cmd_write_class_of_device, NULL},
    {bt_hci_cmd_write_local_name, NULL},
    {bt_hci_cmd_le_set_event_mask, NULL},
    {bt_hci_cmd_set_event_filter, (void *)&inquiry_evt_filter},
    {bt_hci_cmd_set_event_filter, (void *)&conn_evt_filter},
    {bt_hci_cmd_write_auth_enable, NULL},
    {bt_hci_cmd_set_event_mask, NULL},
    {bt_hci_cmd_write_page_scan_activity, NULL},
    {bt_hci_cmd_write_inquiry_scan_activity, NULL},
    {bt_hci_cmd_write_page_scan_type, NULL},
    {bt_hci_cmd_write_page_scan_timeout, NULL},
    {bt_hci_cmd_write_hold_mode_act, NULL},
    {bt_hci_cmd_write_default_link_policy, NULL},
#ifdef CONFIG_BLUERETRO_BT_SSP_DBG
    {bt_hci_cmd_write_ssp_dbg_mode, NULL},
#endif
    {bt_hci_cmd_le_read_buffer_size, NULL},
    {bt_hci_cmd_le_set_adv_param, NULL},
    {bt_hci_cmd_le_set_adv_data, NULL},
    {bt_hci_cmd_le_set_scan_rsp_data, NULL},
    {bt_hci_cmd_le_set_adv_enable, NULL},
};

static int32_t bt_hci_tracked_command_index(uint16_t opcode) {
    switch (opcode) {
        case BT_HCI_OP_WRITE_SCAN_ENABLE:
            return BT_HCI_TRACK_BREDR_SCAN;
        case BT_HCI_OP_EXIT_PERIODIC_INQUIRY:
            return BT_HCI_TRACK_PERIODIC_INQUIRY_STOP;
        case BT_HCI_OP_LE_SET_SCAN_ENABLE:
            return BT_HCI_TRACK_LE_SCAN;
        case BT_HCI_OP_LE_CREATE_CONN_CANCEL:
            return BT_HCI_TRACK_LE_CONNECT_CANCEL;
        case BT_HCI_OP_LE_SET_ADV_ENABLE:
            return BT_HCI_TRACK_LE_ADVERTISING;
        case BT_HCI_OP_LE_SET_SCAN_PARAM:
            return BT_HCI_TRACK_LE_SCAN_PARAM;
        case BT_HCI_OP_CONNECT_CANCEL:
            return BT_HCI_TRACK_CONNECT_CANCEL;
        case BT_HCI_OP_PERIODIC_INQUIRY:
            return BT_HCI_TRACK_PERIODIC_INQUIRY_START;
        default:
            return -1;
    }
}

static uint32_t bt_hci_tracked_command_bit(uint32_t index) {
    return 1u << index;
}

static void bt_hci_reset_tracked_command_epoch(void) {
    /*
     * HCI Reset is the only safe epoch boundary: every older controller
     * command has either completed or was discarded by the reset. Rebase both
     * ordinal streams here so a completion lost before recovery cannot leave
     * every later transition target permanently one command ahead.
     */
    portENTER_CRITICAL(&input_admission_mux);
    bonded_connect_until_us = 0;
    portEXIT_CRITICAL(&input_admission_mux);
    memset(bt_hci_tracked_issued, 0, sizeof(bt_hci_tracked_issued));
    memset(bt_hci_tracked_completed, 0, sizeof(bt_hci_tracked_completed));
    input_transition_pending_commands = 0;
    memset(input_transition_command_first, 0,
        sizeof(input_transition_command_first));
    memset(input_transition_command_targets, 0,
        sizeof(input_transition_command_targets));
    bt_config_final_pending_commands = 0;
    memset(bt_config_final_command_first, 0,
        sizeof(bt_config_final_command_first));
    memset(bt_config_final_command_targets, 0,
        sizeof(bt_config_final_command_targets));
}

static void bt_hci_mark_config_ready(void) {
    bt_config_ready = true;
    bt_config_retry_after_us = 0;
    bt_config_final_failed = false;
    bt_hci_start_inquiry_cfg_check(NULL);
    if (input_suspend_requested != input_suspended) {
        bt_hci_begin_input_transition();
    }
}

static void bt_hci_finish_config_final_commands(void) {
    if (bt_config_final_dispatching) return;
    if (bt_config_final_pending_commands != 0) return;
    if (bt_config_final_failed) {
        bt_config_final_failed = false;
        bt_hci_pkt_retry++;
        if (bt_hci_pkt_retry > BT_MAX_RETRY) {
            bt_hci_pkt_retry = 0;
            bt_hci_recover_input_transition(
                "final discovery configuration failed");
        }
        else {
            bt_hci_q_conf(0);
        }
        return;
    }
    bt_hci_pkt_retry = 0;
    bt_hci_mark_config_ready();
}

static void bt_hci_q_conf(uint32_t next) {
    if (next) {
        bt_config_state++;
    }
    bt_config_command_pending = false;
    bt_config_expected_opcode = 0;
    if (bt_config_state >= ARRAY_SIZE(bt_hci_config)) {
        bt_hci_mark_config_ready();
        return;
    }

    /*
     * The final entry starts normal discovery and can emit several runtime
     * commands. Do not publish configuration-ready until every exact command
     * instance emitted by that entry has completed.
     */
    if (bt_config_state == ARRAY_SIZE(bt_hci_config) - 1) {
        bt_config_final_pending_commands = 0;
        bt_config_final_failed = false;
        memset(bt_config_final_command_first, 0,
            sizeof(bt_config_final_command_first));
        memset(bt_config_final_command_targets, 0,
            sizeof(bt_config_final_command_targets));
        bt_config_final_dispatching = true;
        bt_hci_config[bt_config_state].cmd(bt_hci_config[bt_config_state].cp);
        bt_config_final_dispatching = false;
        bt_hci_finish_config_final_commands();
        return;
    }

    bt_config_dispatching = true;
    bt_hci_config[bt_config_state].cmd(bt_hci_config[bt_config_state].cp);
    bt_config_dispatching = false;
    if (!bt_config_command_pending) {
        printf("# BT config step %lu emitted no command; retrying\n",
            (unsigned long)bt_config_state);
        bt_config_retry_after_us = esp_timer_get_time() + 1000;
    }
    else {
        bt_config_retry_after_us = 0;
    }
}

static bool bt_hci_cmd(uint16_t opcode, uint32_t cp_len) {
    uint32_t packet_len = BT_HCI_H4_HDR_SIZE + BT_HCI_CMD_HDR_SIZE + cp_len;
    const bool config_command =
        bt_config_dispatching && !bt_config_ready;
    const int32_t tracked_index = bt_hci_tracked_command_index(opcode);
    uint32_t prior_issued = 0;
    uint32_t prior_transition_first = 0;
    uint32_t prior_transition_target = 0;
    uint32_t prior_transition_pending = input_transition_pending_commands;
    uint32_t prior_config_final_first = 0;
    uint32_t prior_config_final_target = 0;
    uint32_t prior_config_final_pending =
        bt_config_final_pending_commands;

    bt_hci_pkt_tmp.h4_hdr.type = BT_HCI_H4_TYPE_CMD;

    bt_hci_pkt_tmp.cmd_hdr.opcode = opcode;
    bt_hci_pkt_tmp.cmd_hdr.param_len = cp_len;

    /*
     * Publish command identity before placing the packet on the lock-free TX
     * path. The ESP controller can return a completion immediately after the
     * ring-buffer send wakes bt_tx_task.
     */
    if (config_command) {
        bt_config_expected_opcode = opcode;
        bt_config_command_pending = true;
    }

    if (tracked_index >= 0) {
        const uint32_t index = (uint32_t)tracked_index;
        const uint32_t command_bit =
            bt_hci_tracked_command_bit(index);
        prior_issued = bt_hci_tracked_issued[index];
        prior_transition_first = input_transition_command_first[index];
        prior_transition_target = input_transition_command_targets[index];
        prior_config_final_first = bt_config_final_command_first[index];
        prior_config_final_target = bt_config_final_command_targets[index];
        bt_hci_tracked_issued[index]++;
        if (bt_config_final_dispatching) {
            if (!(bt_config_final_pending_commands & command_bit)) {
                bt_config_final_command_first[index] =
                    bt_hci_tracked_issued[index];
            }
            bt_config_final_command_targets[index] =
                bt_hci_tracked_issued[index];
            bt_config_final_pending_commands |= command_bit;
        }
        if (input_transition_state == BT_HCI_INPUT_TRANSITION_SUSPENDING ||
            input_transition_state == BT_HCI_INPUT_TRANSITION_RESUMING) {
            if (!(input_transition_pending_commands & command_bit)) {
                input_transition_command_first[index] =
                    bt_hci_tracked_issued[index];
            }
            input_transition_command_targets[index] =
                bt_hci_tracked_issued[index];
            input_transition_pending_commands |= command_bit;
        }
    }

    if (bt_host_txq_add((uint8_t *)&bt_hci_pkt_tmp, packet_len) != 0) {
        if (config_command) {
            bt_config_expected_opcode = 0;
            bt_config_command_pending = false;
        }
        if (tracked_index >= 0) {
            const uint32_t index = (uint32_t)tracked_index;
            bt_hci_tracked_issued[index] = prior_issued;
            input_transition_command_first[index] =
                prior_transition_first;
            input_transition_command_targets[index] =
                prior_transition_target;
            input_transition_pending_commands =
                prior_transition_pending;
            bt_config_final_command_first[index] =
                prior_config_final_first;
            bt_config_final_command_targets[index] =
                prior_config_final_target;
            bt_config_final_pending_commands =
                prior_config_final_pending;
        }
        return false;
    }
    return true;
}

#ifdef ADAPT_BLUERETRO_BT_OUTPUT_EXPERIMENTAL
static uint16_t bt_hci_output_radio_duration_ms(int64_t now_us) {
    int64_t elapsed_us = now_us - output_radio_cycle_started_us;
    if (output_radio_cycle_started_us == 0 || elapsed_us <= 0) return 0;
    uint64_t elapsed_ms = (uint64_t)elapsed_us / 1000ULL;
    return elapsed_ms > UINT16_MAX ? UINT16_MAX : (uint16_t)elapsed_ms;
}

static bool bt_hci_output_radio_command(uint16_t opcode, uint16_t handle) {
    uint8_t packet[
        BT_HCI_H4_HDR_SIZE + BT_HCI_CMD_HDR_SIZE + sizeof(handle)] = {0};
    packet[0] = BT_HCI_H4_TYPE_CMD;
    packet[1] = (uint8_t)(opcode & 0xFF);
    packet[2] = (uint8_t)(opcode >> 8);
    packet[3] = sizeof(handle);
    packet[4] = (uint8_t)(handle & 0xFF);
    packet[5] = (uint8_t)(handle >> 8);
    return bt_host_txq_try_add(packet, sizeof(packet)) == 0;
}

static void bt_hci_output_radio_fail(uint16_t opcode, uint8_t status) {
    const int64_t now_us = esp_timer_get_time();
    uint16_t handle = 0;
    uint32_t generation = 0;
    uint16_t duration_ms = 0;
    bool rssi_failed = false;

    portENTER_CRITICAL(&output_radio_mux);
    if (opcode == BT_HCI_OP_READ_RSSI &&
            output_radio_stage == BT_HCI_OUTPUT_RADIO_RSSI_PENDING) {
        handle = output_radio_handle;
        generation = output_radio_generation;
        duration_ms = bt_hci_output_radio_duration_ms(now_us);
        output_radio_stage = BT_HCI_OUTPUT_RADIO_IDLE;
        output_radio_command_started_us = 0;
        output_radio_last_sample_us = now_us;
        rssi_failed = true;
    }
    portEXIT_CRITICAL(&output_radio_mux);

    if (!adapt_bt_output_connection_matches(handle, generation)) return;
    if (rssi_failed) {
        adapt_bt_output_radio_rssi_result(
            handle, generation, status, 0);
        adapt_bt_output_radio_channel_map_result(
            handle, generation, status, NULL, duration_ms);
    }
}

static void bt_hci_output_radio_rssi_complete(
        uint16_t handle, uint8_t status, int8_t rssi_dbm) {
    const int64_t now_us = esp_timer_get_time();
    uint32_t generation = 0;
    uint16_t duration_ms = 0;
    bool accepted = false;
    portENTER_CRITICAL(&output_radio_mux);
    if (output_radio_stage == BT_HCI_OUTPUT_RADIO_RSSI_PENDING &&
            handle == output_radio_handle) {
        generation = output_radio_generation;
        duration_ms = bt_hci_output_radio_duration_ms(now_us);
        output_radio_stage = BT_HCI_OUTPUT_RADIO_IDLE;
        output_radio_command_started_us = 0;
        output_radio_last_sample_us = now_us;
        accepted = true;
    }
    portEXIT_CRITICAL(&output_radio_mux);
    if (accepted &&
            adapt_bt_output_connection_matches(handle, generation)) {
        adapt_bt_output_radio_rssi_result(
            handle, generation, status, rssi_dbm);
        adapt_bt_output_radio_channel_map_result(
            handle, generation, 0xFF, NULL, duration_ms);
    }
}
#endif
#if 0
static void bt_hci_cmd_inquiry(void *cp) {
    struct bt_hci_cp_inquiry *inquiry = (struct bt_hci_cp_inquiry *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    inquiry->lap[0] = 0x33;
    inquiry->lap[1] = 0x8B;
    inquiry->lap[2] = 0x9E;
    inquiry->length = 0x20;
    inquiry->num_rsp = 0xFF;

    bt_hci_cmd(BT_HCI_OP_INQUIRY, sizeof(*inquiry));
}

static void bt_hci_cmd_inquiry_cancel(void *cp) {
    printf("# %s\n", __FUNCTION__);

    bt_hci_cmd(BT_HCI_OP_INQUIRY_CANCEL, 0);
}
#endif

static void bt_hci_cmd_periodic_inquiry(void *cp) {
    struct bt_hci_cp_periodic_inquiry *periodic_inquiry = (struct bt_hci_cp_periodic_inquiry *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    periodic_inquiry->max_period_length = 0x0A;
    periodic_inquiry->min_period_length = 0x08;
    periodic_inquiry->lap[0] = 0x33;
    periodic_inquiry->lap[1] = 0x8B;
    periodic_inquiry->lap[2] = 0x9E;
    periodic_inquiry->length = 0x03; /* 0x03 * 1.28 s = 3.84 s */
    periodic_inquiry->num_rsp = 0xFF;

    bt_hci_cmd(BT_HCI_OP_PERIODIC_INQUIRY, sizeof(*periodic_inquiry));
}

static void bt_hci_cmd_exit_periodic_inquiry(void *cp) {
    printf("# %s\n", __FUNCTION__);

    bt_hci_cmd(BT_HCI_OP_EXIT_PERIODIC_INQUIRY, 0);
}

static bool bt_hci_cmd_connect(const void *bdaddr, uint8_t page_scan_rep_mode) {
    struct bt_hci_cp_connect *connect = (struct bt_hci_cp_connect *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    memcpy((void *)&connect->bdaddr, bdaddr, sizeof(connect->bdaddr));
    connect->packet_type = 0xCC18; /* DH5, DM5, DH3, DM3, DH1 & DM1 */
    connect->pscan_rep_mode = page_scan_rep_mode;
    connect->reserved = 0x00;
    connect->clock_offset = 0x0000;
    connect->allow_role_switch = 0x01;

    return bt_hci_cmd(BT_HCI_OP_CONNECT, sizeof(*connect));
}

#ifdef ADAPT_BLUERETRO_BT_OUTPUT_EXPERIMENTAL
static void bt_hci_cmd_connect_cancel(const void *bdaddr) {
    struct bt_hci_cp_connect_cancel *connect_cancel =
        (struct bt_hci_cp_connect_cancel *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    memcpy((void *)&connect_cancel->bdaddr, bdaddr,
        sizeof(connect_cancel->bdaddr));

    bt_hci_cmd(BT_HCI_OP_CONNECT_CANCEL, sizeof(*connect_cancel));
}
#endif

static void bt_hci_cmd_disconnect(void *handle, uint8_t reason) {
    struct bt_hci_cp_disconnect *disconnect = (struct bt_hci_cp_disconnect *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    disconnect->handle = *(uint16_t *)handle;
    disconnect->reason = reason;

    if (bt_hci_cmd(BT_HCI_OP_DISCONNECT, sizeof(*disconnect)) &&
        (input_suspend_requested || input_suspended ||
         input_transition_state == BT_HCI_INPUT_TRANSITION_SUSPENDING)) {
        (void)bt_hci_track_input_disconnect(disconnect->handle);
    }
}

static void bt_hci_cmd_accept_conn_req_with_role(const void *bdaddr, uint8_t role) {
    struct bt_hci_cp_accept_conn_req *accept_conn_req = (struct bt_hci_cp_accept_conn_req *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    memcpy((void *)&accept_conn_req->bdaddr, bdaddr, sizeof(accept_conn_req->bdaddr));
    accept_conn_req->role = role;

    bt_hci_cmd(BT_HCI_OP_ACCEPT_CONN_REQ, sizeof(*accept_conn_req));
}

static void bt_hci_cmd_accept_conn_req(void *bdaddr) {
    bt_hci_cmd_accept_conn_req_with_role(bdaddr, BT_HCI_ROLE_MASTER);
}

static void bt_hci_cmd_reject_conn_req(void *bdaddr, uint8_t reason) {
    struct bt_hci_cp_reject_conn_req *reject_conn_req =
        (struct bt_hci_cp_reject_conn_req *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    memcpy((void *)&reject_conn_req->bdaddr, bdaddr,
        sizeof(reject_conn_req->bdaddr));
    reject_conn_req->reason = reason;

    bt_hci_cmd(BT_HCI_OP_REJECT_CONN_REQ, sizeof(*reject_conn_req));
}

static void bt_hci_cmd_link_key_reply(void *cp) {
    struct bt_hci_cp_link_key_reply *link_key_reply = (struct bt_hci_cp_link_key_reply *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    memcpy((void *)link_key_reply, cp, sizeof(*link_key_reply));

    bt_hci_cmd(BT_HCI_OP_LINK_KEY_REPLY, sizeof(*link_key_reply));
}

static void bt_hci_cmd_link_key_neg_reply(void *bdaddr) {
    struct bt_hci_cp_link_key_neg_reply *link_key_neg_reply = (struct bt_hci_cp_link_key_neg_reply *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    memcpy((void *)&link_key_neg_reply->bdaddr, bdaddr, sizeof(link_key_neg_reply->bdaddr));

    bt_hci_cmd(BT_HCI_OP_LINK_KEY_NEG_REPLY, sizeof(*link_key_neg_reply));
}

static void bt_hci_cmd_pin_code_reply(void *cp) {
    struct bt_hci_cp_pin_code_reply *pin_code_reply = (struct bt_hci_cp_pin_code_reply *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    memcpy((void *)pin_code_reply, cp, sizeof(*pin_code_reply));

    bt_hci_cmd(BT_HCI_OP_PIN_CODE_REPLY, sizeof(*pin_code_reply));
}

static void bt_hci_cmd_pin_code_neg_reply(void *bdaddr) {
    struct bt_hci_cp_pin_code_neg_reply *pin_code_neg_reply = (struct bt_hci_cp_pin_code_neg_reply *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    memcpy((void *)&pin_code_neg_reply->bdaddr, bdaddr, sizeof(pin_code_neg_reply->bdaddr));

    bt_hci_cmd(BT_HCI_OP_PIN_CODE_NEG_REPLY, sizeof(*pin_code_neg_reply));
}

static void bt_hci_cmd_auth_requested(void *handle) {
    struct bt_hci_cp_auth_requested *auth_requested = (struct bt_hci_cp_auth_requested *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    auth_requested->handle = *(uint16_t *)handle;

    bt_hci_cmd(BT_HCI_OP_AUTH_REQUESTED, sizeof(*auth_requested));
}

static void bt_hci_cmd_set_conn_encrypt(void *handle) {
    struct bt_hci_cp_set_conn_encrypt *set_conn_encrypt = (struct bt_hci_cp_set_conn_encrypt *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    set_conn_encrypt->handle = *(uint16_t *)handle;
    set_conn_encrypt->encrypt = 0x01;

    bt_hci_cmd(BT_HCI_OP_SET_CONN_ENCRYPT, sizeof(*set_conn_encrypt));
}

static void bt_hci_cmd_remote_name_request(void *bdaddr) {
    struct bt_hci_cp_remote_name_request *remote_name_request = (struct bt_hci_cp_remote_name_request *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    memcpy((void *)&remote_name_request->bdaddr, bdaddr, sizeof(remote_name_request->bdaddr));
    remote_name_request->pscan_rep_mode = 0x01; /* R1 */
    remote_name_request->reserved = 0x00;
    remote_name_request->clock_offset = 0x0000;

    bt_hci_cmd(BT_HCI_OP_REMOTE_NAME_REQUEST, sizeof(*remote_name_request));
}

static void bt_hci_cmd_read_remote_features(void *handle) {
    struct bt_hci_cp_read_remote_features *read_remote_features = (struct bt_hci_cp_read_remote_features *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    read_remote_features->handle = *(uint16_t *)handle;

    bt_hci_cmd(BT_HCI_OP_READ_REMOTE_FEATURES, sizeof(*read_remote_features));
}

static void bt_hci_cmd_read_remote_ext_features(void *handle) {
    struct bt_hci_cp_read_remote_ext_features *read_remote_ext_features = (struct bt_hci_cp_read_remote_ext_features *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    read_remote_ext_features->handle = *(uint16_t *)handle;
    read_remote_ext_features->page = 0x01;

    bt_hci_cmd(BT_HCI_OP_READ_REMOTE_EXT_FEATURES, sizeof(*read_remote_ext_features));
}

#if 0
static void bt_hci_cmd_read_remote_version_info(uint16_t handle) {
    struct bt_hci_cp_read_remote_version_info *read_remote_version_info = (struct bt_hci_cp_read_remote_version_info *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    read_remote_version_info->handle = handle;

    bt_hci_cmd(BT_HCI_OP_READ_REMOTE_VERSION_INFO, sizeof(*read_remote_version_info));
}
#endif

static void bt_hci_cmd_io_capability_reply_with_auth(
        const void *bdaddr, uint8_t capability, uint8_t oob_data, uint8_t auth) {
    struct bt_hci_cp_io_capability_reply *io_capability_reply = (struct bt_hci_cp_io_capability_reply *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    memcpy((void *)&io_capability_reply->bdaddr, bdaddr, sizeof(io_capability_reply->bdaddr));
    io_capability_reply->capability = capability;
    io_capability_reply->oob_data = oob_data;
    io_capability_reply->authentication = auth;

    bt_hci_cmd(BT_HCI_OP_IO_CAPABILITY_REPLY, sizeof(*io_capability_reply));
}

static void bt_hci_cmd_io_capability_reply(void *bdaddr) {
    bt_hci_cmd_io_capability_reply_with_auth(bdaddr, 0x03, 0x00, 0x00);
}

#ifdef ADAPT_BLUERETRO_BT_OUTPUT_EXPERIMENTAL
static void bt_hci_cmd_io_capability_neg_reply(const void *bdaddr, uint8_t reason) {
    struct bt_hci_cp_io_capability_neg_reply *neg_reply =
        (struct bt_hci_cp_io_capability_neg_reply *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    memcpy((void *)&neg_reply->bdaddr, bdaddr, sizeof(neg_reply->bdaddr));
    neg_reply->reason = reason;

    bt_hci_cmd(BT_HCI_OP_IO_CAPABILITY_NEG_REPLY, sizeof(*neg_reply));
}
#endif

static void bt_hci_cmd_user_confirm_reply(void *bdaddr) {
    struct bt_hci_cp_user_confirm_reply *user_confirm_reply = (struct bt_hci_cp_user_confirm_reply *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    memcpy((void *)&user_confirm_reply->bdaddr, bdaddr, sizeof(user_confirm_reply->bdaddr));

    bt_hci_cmd(BT_HCI_OP_USER_CONFIRM_REPLY, sizeof(*user_confirm_reply));
}

#ifdef ADAPT_BLUERETRO_BT_OUTPUT_EXPERIMENTAL
static void bt_hci_cmd_user_confirm_neg_reply(const void *bdaddr) {
    struct bt_hci_cp_user_confirm_reply *user_confirm_neg =
        (struct bt_hci_cp_user_confirm_reply *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    memcpy((void *)&user_confirm_neg->bdaddr, bdaddr,
        sizeof(user_confirm_neg->bdaddr));

    bt_hci_cmd(BT_HCI_OP_USER_CONFIRM_NEG_REPLY, sizeof(*user_confirm_neg));
}

static void bt_hci_cmd_user_passkey_neg_reply(const void *bdaddr) {
    struct bt_hci_cp_user_passkey_neg_reply *user_passkey_neg =
        (struct bt_hci_cp_user_passkey_neg_reply *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    memcpy((void *)&user_passkey_neg->bdaddr, bdaddr,
        sizeof(user_passkey_neg->bdaddr));

    bt_hci_cmd(BT_HCI_OP_USER_PASSKEY_NEG_REPLY, sizeof(*user_passkey_neg));
}
#endif

static void bt_hci_cmd_sniff_mode(void *handle, uint16_t interval) {
    struct bt_hci_cp_sniff_mode *sniff_mode = (struct bt_hci_cp_sniff_mode *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    sniff_mode->handle = *(uint16_t *)handle;
    sniff_mode->max_interval = interval;
    sniff_mode->min_interval = interval;
    sniff_mode->attempt = 1;
    sniff_mode->timeout = 1;

    bt_hci_cmd(BT_HCI_OP_SNIFF_MODE, sizeof(*sniff_mode));
}

static void bt_hci_cmd_exit_sniff_mode(void *handle) {
    struct bt_hci_cp_exit_sniff_mode *exit_sniff_mode = (struct bt_hci_cp_exit_sniff_mode *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    exit_sniff_mode->handle = *(uint16_t *)handle;

    bt_hci_cmd(BT_HCI_OP_EXIT_SNIFF_MODE, sizeof(*exit_sniff_mode));
}

static void bt_hci_cmd_switch_role(void *cp) {
    struct bt_hci_cp_switch_role *switch_role = (struct bt_hci_cp_switch_role *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    memcpy((void *)switch_role, cp, sizeof(*switch_role));

    bt_hci_cmd(BT_HCI_OP_SWITCH_ROLE, sizeof(*switch_role));
}

#ifdef ADAPT_BLUERETRO_BT_OUTPUT_EXPERIMENTAL
static void bt_hci_cmd_qos_setup(
    uint16_t handle, uint8_t service_type, uint32_t latency_us) {
    struct bt_hci_cp_qos_setup *qos =
        (struct bt_hci_cp_qos_setup *)&bt_hci_pkt_tmp.cp;
    printf("# %s handle=0x%04X type=%u latency=%lu\n",
           __FUNCTION__, handle, service_type, (unsigned long)latency_us);
    qos->handle = handle;
    qos->flags = 0x00;
    qos->service_type = service_type;
    qos->token_rate = 0;
    qos->peak_bandwidth = 0;
    qos->latency = latency_us;
    qos->delay_variation = 0xFFFFFFFFu;
    bt_hci_cmd(BT_HCI_OP_QOS_SETUP, sizeof(*qos));
}
#endif

#if 0
static void bt_hci_cmd_read_link_policy(void *handle) {
    struct bt_hci_cp_read_link_policy *read_link_policy = (struct bt_hci_cp_read_link_policy *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    read_link_policy->handle = *(uint16_t *)handle;

    bt_hci_cmd(BT_HCI_OP_READ_LINK_POLICY, sizeof(*read_link_policy));
}

static void bt_hci_cmd_write_link_policy(void *cp) {
    struct bt_hci_cp_write_link_policy *write_link_policy = (struct bt_hci_cp_write_link_policy *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    memcpy((void *)write_link_policy, cp, sizeof(*write_link_policy));

    bt_hci_cmd(BT_HCI_OP_WRITE_LINK_POLICY, sizeof(*write_link_policy));
}

static void bt_hci_cmd_read_default_link_policy(void *cp) {
    printf("# %s\n", __FUNCTION__);

    bt_hci_cmd(BT_HCI_OP_READ_DEFAULT_LINK_POLICY, 0);
}
#endif

#ifdef ADAPT_BLUERETRO_BT_OUTPUT_EXPERIMENTAL
static void bt_hci_cmd_write_link_policy_val(uint16_t handle, uint16_t policy) {
    struct bt_hci_cp_write_link_policy *write_link_policy =
        (struct bt_hci_cp_write_link_policy *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    write_link_policy->handle = handle;
    write_link_policy->link_policy = policy;

    bt_hci_cmd(BT_HCI_OP_WRITE_LINK_POLICY, sizeof(*write_link_policy));
}
#endif

static void bt_hci_cmd_write_default_link_policy_val(uint16_t policy) {
    struct bt_hci_cp_write_default_link_policy *write_default_link_policy = (struct bt_hci_cp_write_default_link_policy *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    write_default_link_policy->link_policy = policy;

    bt_hci_cmd(BT_HCI_OP_WRITE_DEFAULT_LINK_POLICY, sizeof(*write_default_link_policy));
}

static void bt_hci_cmd_write_default_link_policy(void *cp) {
    const uint16_t policy = cp != NULL ? *(const uint16_t *)cp : 0x000F;
    bt_hci_cmd_write_default_link_policy_val(policy);
}

static void bt_hci_cmd_set_event_mask(void *cp) {
    struct bt_hci_cp_set_event_mask *set_event_mask = (struct bt_hci_cp_set_event_mask *)&bt_hci_pkt_tmp.cp;
    uint8_t events[8] = {0xff, 0xff, 0xfb, 0xff, 0x07, 0xf8, 0xbf, 0x3d};
#ifdef ADAPT_BLUERETRO_BT_OUTPUT_EXPERIMENTAL
    /* Observe Controller-completed ACL packets only in the Adapt build. */
    events[2] |= 0x04;
#endif
    printf("# %s\n", __FUNCTION__);

    memcpy(set_event_mask->events, events, sizeof(*set_event_mask));

    bt_hci_cmd(BT_HCI_OP_SET_EVENT_MASK, sizeof(*set_event_mask));
}

static void bt_hci_cmd_reset(void *cp) {
    printf("# %s\n", __FUNCTION__);

    bt_hci_cmd(BT_HCI_OP_RESET, 0);
}

static void bt_hci_cmd_set_event_filter(void *cp) {
    struct bt_hci_cp_set_event_filter *set_event_filter = (struct bt_hci_cp_set_event_filter *)&bt_hci_pkt_tmp.cp;
    uint32_t len = 1;
    printf("# %s\n", __FUNCTION__);

    memcpy((void *)set_event_filter, cp, sizeof(*set_event_filter));

    if (set_event_filter->filter_type == BT_BREDR_FILTER_TYPE_INQUIRY) {
        len += 1;
    }
    else if (set_event_filter->filter_type == BT_BREDR_FILTER_TYPE_CONN) {
        len += 2;
    }
    if (set_event_filter->condition_type) {
        len += 6;
    }

    bt_hci_cmd(BT_HCI_OP_SET_EVENT_FILTER, len);
}

static void bt_hci_cmd_read_stored_link_key(void *cp) {
    struct bt_hci_cp_read_stored_link_key *read_stored_link_key = (struct bt_hci_cp_read_stored_link_key *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    memset((void *)&read_stored_link_key->bdaddr, 0, sizeof(read_stored_link_key->bdaddr));
    read_stored_link_key->read_all_flag = 0x01;

    bt_hci_cmd(BT_HCI_OP_READ_STORED_LINK_KEY, sizeof(*read_stored_link_key));
}

static void bt_hci_cmd_delete_stored_link_key(void *cp) {
    struct bt_hci_cp_delete_stored_link_key *delete_stored_link_key = (struct bt_hci_cp_delete_stored_link_key *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    memset((void *)&delete_stored_link_key->bdaddr, 0, sizeof(delete_stored_link_key->bdaddr));
    delete_stored_link_key->delete_all_flag = 0x01;

    bt_hci_cmd(BT_HCI_OP_DELETE_STORED_LINK_KEY, sizeof(*delete_stored_link_key));
}

static void bt_hci_cmd_write_local_name_str(const char *name) {
    struct bt_hci_cp_write_local_name *write_local_name = (struct bt_hci_cp_write_local_name *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    memset((void *)write_local_name, 0, sizeof(*write_local_name));
    snprintf((char *)write_local_name->local_name,
        sizeof(write_local_name->local_name), "%s",
        name != NULL ? name : "Nintendo");

    bt_hci_cmd(BT_HCI_OP_WRITE_LOCAL_NAME, sizeof(*write_local_name));
}

static void bt_hci_cmd_write_local_name(void *cp) {
    bt_hci_cmd_write_local_name_str(
        cp != NULL ? (const char *)cp : "Nintendo");
}

#ifdef ADAPT_BLUERETRO_BT_OUTPUT_EXPERIMENTAL
static void bt_hci_cmd_write_ext_inquiry_response(bool for_output) {
    struct bt_hci_cp_write_ext_inquiry_response *eir =
        (struct bt_hci_cp_write_ext_inquiry_response *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    memset(eir, 0, sizeof(*eir));
    eir->fec = 0x00;
    if (for_output) {
        size_t offset = 0;
        const char *name = adapt_bt_output_device_name();
        const size_t uuid_block_len = 6; /* len + type + 2x uint16 UUIDs */
        const size_t max_name_len =
            sizeof(eir->data) - uuid_block_len - 2;
        const size_t name_len =
            name != NULL ? strnlen(name, max_name_len) : 0;
        if (name_len > 0) {
            eir->data[offset++] = (uint8_t)(name_len + 1);
            eir->data[offset++] = BT_DATA_NAME_COMPLETE;
            memcpy(&eir->data[offset], name, name_len);
            offset += name_len;
        }
        eir->data[offset++] = 5;
        eir->data[offset++] = BT_DATA_UUID16_ALL;
        eir->data[offset++] = 0x24; /* 0x1124 Human Interface Device */
        eir->data[offset++] = 0x11;
        eir->data[offset++] = 0x00; /* 0x1200 PnP Information */
        eir->data[offset++] = 0x12;
    }

    bt_hci_cmd(BT_HCI_OP_WRITE_EXT_INQUIRY_RESPONSE, sizeof(*eir));
}
#endif

static void bt_hci_cmd_read_local_name(void *cp) {
    printf("# %s\n", __FUNCTION__);

    bt_hci_cmd(BT_HCI_OP_READ_LOCAL_NAME, 0);
}

static void bt_hci_cmd_write_conn_accept_timeout(void *cp) {
    struct bt_hci_cp_write_conn_accept_timeout *write_conn_accept_timeout = (struct bt_hci_cp_write_conn_accept_timeout *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    write_conn_accept_timeout->conn_accept_timeout = 0x7d00;

    bt_hci_cmd(BT_HCI_OP_WRITE_CONN_ACCEPT_TIMEOUT, sizeof(*write_conn_accept_timeout));
}

static void bt_hci_cmd_write_page_scan_timeout(void *cp) {
    struct bt_hci_cp_write_page_scan_timeout *write_page_scan_timeout = (struct bt_hci_cp_write_page_scan_timeout *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    write_page_scan_timeout->timeout = 0x2000;

    bt_hci_cmd(BT_HCI_OP_WRITE_PAGE_TIMEOUT, sizeof(*write_page_scan_timeout));
}

static bool bt_hci_write_classic_scan(uint8_t scan_enable) {
#ifdef ADAPT_BLUERETRO_BT_OUTPUT_EXPERIMENTAL
    if (!bt_hci_output_scan_track(scan_enable)) return false;
#endif
    struct bt_hci_cp_write_scan_enable *write_scan_enable = (struct bt_hci_cp_write_scan_enable *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);
    write_scan_enable->scan_enable = scan_enable;
    const bool sent = bt_hci_cmd(BT_HCI_OP_WRITE_SCAN_ENABLE, sizeof(*write_scan_enable));
#ifdef ADAPT_BLUERETRO_BT_OUTPUT_EXPERIMENTAL
    if (!sent) {
        bt_hci_output_scan_rollback_tail();
    }
#endif
    return sent;
}

static bool bt_hci_write_classic_page_scan(bool enabled) {
    return bt_hci_write_classic_scan(
        enabled ? BT_BREDR_SCAN_PAGE : BT_BREDR_SCAN_DISABLED);
}

static void bt_hci_cmd_write_page_scan_activity(void *cp) {
    struct bt_hci_cp_write_page_scan_activity *write_page_scan_activity = (struct bt_hci_cp_write_page_scan_activity *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    write_page_scan_activity->interval = 0x50;
    write_page_scan_activity->window = 0x12;

    bt_hci_cmd(BT_HCI_OP_WRITE_PAGE_SCAN_ACTIVITY, sizeof(*write_page_scan_activity));
}

static void bt_hci_cmd_write_inquiry_scan_activity(void *cp) {
    struct bt_hci_cp_write_inquiry_scan_activity *write_inquiry_scan_activity = (struct bt_hci_cp_write_inquiry_scan_activity *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    write_inquiry_scan_activity->interval = 0x50;
    write_inquiry_scan_activity->window = 0x12;

    bt_hci_cmd(BT_HCI_OP_WRITE_INQUIRY_SCAN_ACTIVITY, sizeof(*write_inquiry_scan_activity));
}

static void bt_hci_cmd_write_auth_enable(void *cp) {
    struct bt_hci_cp_write_auth_enable *write_auth_enable = (struct bt_hci_cp_write_auth_enable *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    write_auth_enable->auth_enable = 0x00;

    bt_hci_cmd(BT_HCI_OP_WRITE_AUTH_ENABLE, sizeof(*write_auth_enable));
}

static void bt_hci_cmd_read_page_scan_activity(void *cp) {
    printf("# %s\n", __FUNCTION__);

    bt_hci_cmd(BT_HCI_OP_READ_PAGE_SCAN_ACTIVITY, 0);
}

static void bt_hci_cmd_read_class_of_device(void *cp) {
    printf("# %s\n", __FUNCTION__);

    bt_hci_cmd(BT_HCI_OP_READ_CLASS_OF_DEVICE, 0);
}

static void bt_hci_cmd_write_class_of_device_raw(const uint8_t dev_class[3]) {
    struct bt_hci_cp_write_class_of_device *write_class_of_device = (struct bt_hci_cp_write_class_of_device *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    memcpy((void *)write_class_of_device->dev_class, (const void *)dev_class, 3);

    bt_hci_cmd(BT_HCI_OP_WRITE_CLASS_OF_DEVICE, sizeof(*write_class_of_device));
}

static void bt_hci_cmd_write_class_of_device(void *cp) {
    static const uint8_t local_class[3] = {0x0c, 0x01, 0x1c}; /* Laptop */
    bt_hci_cmd_write_class_of_device_raw(
        cp != NULL ? (const uint8_t *)cp : local_class);
}

static void bt_hci_cmd_read_voice_setting(void *cp) {
    printf("# %s\n", __FUNCTION__);

    bt_hci_cmd(BT_HCI_OP_READ_VOICE_SETTING, 0);
}

static void bt_hci_cmd_write_hold_mode_act(void *cp) {
    struct bt_hci_cp_write_hold_mode_act *write_hold_mode_act = (struct bt_hci_cp_write_hold_mode_act *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    write_hold_mode_act->activity = 0x00;

    bt_hci_cmd(BT_HCI_OP_WRITE_HOLD_MODE_ACT, sizeof(*write_hold_mode_act));
}

static void bt_hci_cmd_write_link_supervision_to(void *handle) {
    struct bt_hci_cp_write_link_supervision_to *cp = (struct bt_hci_cp_write_link_supervision_to *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    cp->handle = *(uint16_t *)handle;
    cp->timeout = 3200;

    bt_hci_cmd(BT_HCI_OP_WRITE_LINK_SUPERVISION_TO, sizeof(*cp));
}

static void bt_hci_cmd_read_num_supported_iac(void *cp) {
    printf("# %s\n", __FUNCTION__);

    bt_hci_cmd(BT_HCI_OP_READ_NUM_SUPPORTED_IAC, 0);
}

static void bt_hci_cmd_read_current_iac_lap(void *cp) {
    printf("# %s\n", __FUNCTION__);

    bt_hci_cmd(BT_HCI_OP_READ_CURRENT_IAC_LAP, 0);
}

static void bt_hci_cmd_write_inquiry_mode(void *cp) {
    struct bt_hci_cp_write_inquiry_mode *write_inquiry_mode = (struct bt_hci_cp_write_inquiry_mode *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    write_inquiry_mode->mode = 0x02;

    bt_hci_cmd(BT_HCI_OP_WRITE_INQUIRY_MODE, sizeof(*write_inquiry_mode));
}

static void bt_hci_cmd_read_page_scan_type(void *cp) {
    printf("# %s\n", __FUNCTION__);

    bt_hci_cmd(BT_HCI_OP_READ_PAGE_SCAN_TYPE, 0);
}

static void bt_hci_cmd_write_page_scan_type(void *cp) {
    struct bt_hci_cp_write_page_scan_type *write_page_scan_type = (struct bt_hci_cp_write_page_scan_type *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    write_page_scan_type->type = 0x01;

    bt_hci_cmd(BT_HCI_OP_WRITE_PAGE_SCAN_TYPE, sizeof(*write_page_scan_type));
}

static void bt_hci_cmd_write_ssp_mode(void *cp) {
    struct bt_hci_cp_write_ssp_mode *write_ssp_mode = (struct bt_hci_cp_write_ssp_mode *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    write_ssp_mode->mode = 0x01;

    bt_hci_cmd(BT_HCI_OP_WRITE_SSP_MODE, sizeof(*write_ssp_mode));
}

static void bt_hci_cmd_read_inquiry_rsp_tx_pwr_lvl(void *cp) {
    printf("# %s\n", __FUNCTION__);

    bt_hci_cmd(BT_HCI_OP_READ_INQUIRY_RSP_TX_PWR_LVL, 0);
}

static void bt_hci_cmd_write_le_host_supp(void *cp) {
    struct bt_hci_cp_write_le_host_supp *write_le_host_supp = (struct bt_hci_cp_write_le_host_supp *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    write_le_host_supp->le = 0x01;
    write_le_host_supp->simul = 0x00;

    bt_hci_cmd(BT_HCI_OP_LE_WRITE_LE_HOST_SUPP, sizeof(*write_le_host_supp));
}

static void bt_hci_cmd_read_local_version_info(void *cp) {
    printf("# %s\n", __FUNCTION__);

    bt_hci_cmd(BT_HCI_OP_READ_LOCAL_VERSION_INFO, 0);
}

static void bt_hci_cmd_read_supported_commands(void *cp) {
    printf("# %s\n", __FUNCTION__);

    bt_hci_cmd(BT_HCI_OP_READ_SUPPORTED_COMMANDS, 0);
}

static void bt_hci_cmd_read_local_features(void *cp) {
    printf("# %s\n", __FUNCTION__);

    bt_hci_cmd(BT_HCI_OP_READ_LOCAL_FEATURES, 0);
}

static void bt_hci_cmd_read_local_ext_features(void *cp) {
    struct bt_hci_cp_read_local_ext_features *read_local_ext_features = (struct bt_hci_cp_read_local_ext_features *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    read_local_ext_features->page = 0x01;

    bt_hci_cmd(BT_HCI_OP_READ_LOCAL_EXT_FEATURES, sizeof(*read_local_ext_features));
}

static void bt_hci_cmd_read_buffer_size(void *cp) {
    printf("# %s\n", __FUNCTION__);

    bt_hci_cmd(BT_HCI_OP_READ_BUFFER_SIZE, 0);
}

static void bt_hci_cmd_read_bd_addr(void *cp) {
    printf("# %s\n", __FUNCTION__);

    bt_hci_cmd(BT_HCI_OP_READ_BD_ADDR, 0);
}

#if 0
static void bt_hci_cmd_read_data_block_size(void *cp) {
    printf("# %s\n", __FUNCTION__);

    bt_hci_cmd(BT_HCI_OP_READ_DATA_BLOCK_SIZE, 0);
}

static void bt_hci_cmd_read_local_codecs(void *cp) {
    printf("# %s\n", __FUNCTION__);

    bt_hci_cmd(BT_HCI_OP_READ_LOCAL_CODECS, 0);
}

static void bt_hci_cmd_read_local_sp_options(void *cp) {
    printf("# %s\n", __FUNCTION__);

    bt_hci_cmd(BT_HCI_OP_READ_LOCAL_SP_OPTIONS, 0);
}
#endif

#ifdef CONFIG_BLUERETRO_BT_SSP_DBG
static void bt_hci_cmd_write_ssp_dbg_mode(void *cp) {
    struct bt_hci_cp_write_ssp_dbg_mode *write_ssp_dbg_mode = (struct bt_hci_cp_write_ssp_dbg_mode *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    write_ssp_dbg_mode->mode = 0x01;

    bt_hci_cmd(BT_HCI_OP_WRITE_SSP_DBG_MODE, sizeof(*write_ssp_dbg_mode));
}
#endif

static void bt_hci_cmd_le_read_buffer_size(void *cp) {
    printf("# %s\n", __FUNCTION__);

    bt_hci_cmd(BT_HCI_OP_LE_READ_BUFFER_SIZE, 0);
}

static void bt_hci_cmd_le_set_event_mask(void *cp) {
    struct bt_hci_cp_le_set_event_mask *set_event_mask =
        (struct bt_hci_cp_le_set_event_mask *)&bt_hci_pkt_tmp.cp;
    /* Enable LE subevents 0x01-0x06, including the connection-parameter
     * request used by BLE HID controllers after a link is established. */
    const uint8_t events[8] = {0x3F, 0, 0, 0, 0, 0, 0, 0};
    printf("# %s\n", __FUNCTION__);
    memcpy(set_event_mask->events, events, sizeof(events));
    bt_hci_cmd(BT_HCI_OP_LE_SET_EVENT_MASK, sizeof(*set_event_mask));
}
static void bt_hci_cmd_le_set_adv_param(void *cp) {
    struct bt_hci_cp_le_set_adv_param *le_set_adv_param = (struct bt_hci_cp_le_set_adv_param *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    le_set_adv_param->min_interval = 0x00A0;
    le_set_adv_param->max_interval = 0x00A0;
    le_set_adv_param->type = 0x00;
    le_set_adv_param->own_addr_type = 0x00;
    memset((void *)&le_set_adv_param->direct_addr, 0, sizeof(le_set_adv_param->direct_addr));
    le_set_adv_param->channel_map = 0x07;
    le_set_adv_param->filter_policy = 0x00;

    bt_hci_cmd(BT_HCI_OP_LE_SET_ADV_PARAM, sizeof(*le_set_adv_param));
}

static void bt_hci_cmd_le_set_adv_data(void *cp) {
    uint8_t adv_data[32] = {
        0x02, BT_DATA_FLAGS, (BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR),
        0x03, BT_DATA_UUID16_SOME, 0x0f, 0x18,
        0x0a, BT_DATA_NAME_COMPLETE, 0x00
    };
    struct bt_hci_cp_le_set_adv_data *le_set_adv_data = (struct bt_hci_cp_le_set_adv_data *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    memset(le_set_adv_data->data, 0, sizeof(le_set_adv_data->data));
    adv_data[7] = strlen(bt_hci_get_device_name()) + 1;
    strncat((char *)adv_data, bt_hci_get_device_name(), 22);
    le_set_adv_data->len = strlen((char *)adv_data);
    memcpy(le_set_adv_data->data, adv_data, le_set_adv_data->len);

    bt_hci_cmd(BT_HCI_OP_LE_SET_ADV_DATA, sizeof(*le_set_adv_data));
}

static void bt_hci_cmd_le_set_scan_rsp_data(void *cp) {
    uint8_t scan_rsp[] = {
        0x11, BT_DATA_UUID128_ALL, 0x56, 0x9a, 0x79, 0x76, 0xa1, 0x2f, 0x4b, 0x31, 0xb0, 0xfa, 0x80, 0x51, 0x56, 0x0f, 0x83, 0x00
    };
    struct bt_hci_cp_le_set_scan_rsp_data *le_set_scan_rsp_data = (struct bt_hci_cp_le_set_scan_rsp_data *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    memset(le_set_scan_rsp_data->data, 0, sizeof(le_set_scan_rsp_data->data));
    le_set_scan_rsp_data->len = sizeof(scan_rsp);
    memcpy(le_set_scan_rsp_data->data, scan_rsp, sizeof(scan_rsp));

    bt_hci_cmd(BT_HCI_OP_LE_SET_SCAN_RSP_DATA, sizeof(*le_set_scan_rsp_data));
}

static void bt_hci_cmd_le_set_adv_enable(void *cp) {
    bool enable = true;
#if defined(ADAPT_DISABLE_BLUERETRO_CONFIG_ADVERTISING)
    /*
     * Adapt.html is hosted on Wi-Fi, so BlueRetro's legacy BLE configuration
     * service is unused and Classic BR/EDR HID output must never emit BLE
     * advertising packets while output mode owns the controller.
     */
    enable = false;
#endif
    struct bt_hci_cp_le_set_adv_enable *le_set_adv_enable = (struct bt_hci_cp_le_set_adv_enable *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    le_set_adv_enable->enable = enable ? 0x01 : 0x00;

    bt_hci_cmd(BT_HCI_OP_LE_SET_ADV_ENABLE, sizeof(*le_set_adv_enable));
}

static void bt_hci_cmd_le_set_adv_disable(void *cp) {
    struct bt_hci_cp_le_set_adv_enable *le_set_adv_enable = (struct bt_hci_cp_le_set_adv_enable *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    le_set_adv_enable->enable = 0x00;

    bt_hci_cmd(BT_HCI_OP_LE_SET_ADV_ENABLE, sizeof(*le_set_adv_enable));
}

static void bt_hci_cmd_le_set_scan_param_active(void) {
    struct bt_hci_cp_le_set_scan_param *le_set_scan_param = (struct bt_hci_cp_le_set_scan_param *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    le_set_scan_param->scan_type = BT_HCI_LE_SCAN_ACTIVE;
    le_set_scan_param->interval = 36;
    le_set_scan_param->window = 18;
    le_set_scan_param->addr_type = 0x00;
    le_set_scan_param->filter_policy = 0x00;

    bt_hci_cmd(BT_HCI_OP_LE_SET_SCAN_PARAM, sizeof(*le_set_scan_param));
}

static void bt_hci_cmd_le_set_scan_param_passive(void) {
    struct bt_hci_cp_le_set_scan_param *le_set_scan_param = (struct bt_hci_cp_le_set_scan_param *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    le_set_scan_param->scan_type = BT_HCI_LE_SCAN_PASSIVE;
    le_set_scan_param->interval = 1024;
    le_set_scan_param->window = 18;
    le_set_scan_param->addr_type = 0x00;
    le_set_scan_param->filter_policy = 0x01;

    bt_hci_cmd(BT_HCI_OP_LE_SET_SCAN_PARAM, sizeof(*le_set_scan_param));
}

static void bt_hci_cmd_le_set_scan_enable(uint32_t enable) {
    struct bt_hci_cp_le_set_scan_enable *le_set_scan_enable = (struct bt_hci_cp_le_set_scan_enable *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    le_set_scan_enable->enable = enable;
    le_set_scan_enable->filter_dup = inquiry_state ? 0x00 : 0x01;

    bt_hci_cmd(BT_HCI_OP_LE_SET_SCAN_ENABLE, sizeof(*le_set_scan_enable));
}

static void bt_hci_cmd_le_create_conn(void *bdaddr_le) {
    struct bt_hci_cp_le_create_conn *le_create_conn = (struct bt_hci_cp_le_create_conn *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    memcpy((void *)&le_create_conn->peer_addr, bdaddr_le, sizeof(le_create_conn->peer_addr));

    le_create_conn->scan_interval = 18;
    le_create_conn->scan_window = 18;
    le_create_conn->filter_policy = 0x00;
    le_create_conn->own_addr_type = 0x00;
    le_create_conn->conn_interval_min = 6;
    le_create_conn->conn_interval_max = 12;
    le_create_conn->conn_latency = 0;
    le_create_conn->supervision_timeout = 300;
    le_create_conn->min_ce_len = 0;
    le_create_conn->max_ce_len = 0;

    bt_hci_cmd(BT_HCI_OP_LE_CREATE_CONN, sizeof(*le_create_conn));
}

static void bt_hci_cmd_le_read_wl_size(void *cp) {
    printf("# %s\n", __FUNCTION__);

    bt_hci_cmd(BT_HCI_OP_LE_READ_WL_SIZE, 0);
}

static void bt_hci_cmd_le_clear_wl(void *cp) {
    printf("# %s\n", __FUNCTION__);

    bt_hci_cmd(BT_HCI_OP_LE_CLEAR_WL, 0);
}

static void bt_hci_cmd_le_add_dev_to_wl(void *bdaddr_le) {
    struct bt_hci_cp_le_add_dev_to_wl *le_add_dev_to_wl = (struct bt_hci_cp_le_add_dev_to_wl *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    memcpy((void *)&le_add_dev_to_wl->addr, bdaddr_le, sizeof(le_add_dev_to_wl->addr));

    bt_hci_cmd(BT_HCI_OP_LE_ADD_DEV_TO_WL, sizeof(*le_add_dev_to_wl));
}

static void bt_hci_cmd_le_conn_update(struct hci_cp_le_conn_update *cp) {
    struct hci_cp_le_conn_update *le_conn_update = (struct hci_cp_le_conn_update *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    memcpy((uint8_t *)le_conn_update, (uint8_t *)cp, sizeof(*le_conn_update));

    bt_hci_cmd(BT_HCI_OP_LE_CONN_UPDATE, sizeof(*le_conn_update));
}

static bool bt_hci_le_conn_param_req_valid(
        const struct bt_hci_evt_le_conn_param_req *request) {
    if (request == NULL ||
            request->interval_min < 0x0006 ||
            request->interval_min > request->interval_max ||
            request->interval_max > 0x0C80 ||
            request->latency > 0x01F3 ||
            request->timeout < 0x000A ||
            request->timeout > 0x0C80) {
        return false;
    }

    /* Core Vol 6, Part B: supervision timeout must exceed twice the
     * maximum-latency connection-event spacing. Interval units are 1.25 ms
     * and timeout units are 10 ms, hence timeout * 4 on the left. */
    const uint64_t timeout_margin = (uint64_t)request->timeout * 4u;
    const uint64_t event_span =
        ((uint64_t)request->latency + 1u) * request->interval_max;
    return timeout_margin > event_span;
}

static void bt_hci_cmd_le_conn_param_req_reply(
        const struct bt_hci_evt_le_conn_param_req *request) {
    struct bt_hci_cp_le_conn_param_req_reply *reply =
        (struct bt_hci_cp_le_conn_param_req_reply *)&bt_hci_pkt_tmp.cp;

    reply->handle = request->handle;
    reply->interval_min = request->interval_min;
    reply->interval_max = request->interval_max;
    reply->latency = request->latency;
    reply->timeout = request->timeout;
    reply->min_ce_len = 0;
    reply->max_ce_len = 0;
    printf("# %s handle: 0x%04X int: %u-%u lat: %u tout: %u\n",
        __FUNCTION__, request->handle, request->interval_min,
        request->interval_max, request->latency, request->timeout);
    bt_hci_cmd(BT_HCI_OP_LE_CONN_PARAM_REQ_REPLY, sizeof(*reply));
}

static void bt_hci_cmd_le_conn_param_req_neg_reply(
        uint16_t handle, uint8_t reason) {
    struct bt_hci_cp_le_conn_param_req_neg_reply *reply =
        (struct bt_hci_cp_le_conn_param_req_neg_reply *)&bt_hci_pkt_tmp.cp;

    reply->handle = handle;
    reply->reason = reason;
    printf("# %s handle: 0x%04X reason: 0x%02X\n",
        __FUNCTION__, handle, reason);
    bt_hci_cmd(BT_HCI_OP_LE_CONN_PARAM_REQ_NEG_REPLY, sizeof(*reply));
}

#if 0
static void bt_hci_cmd_le_read_remote_features(uint16_t handle) {
    struct bt_hci_cp_le_read_remote_features *le_read_remote_features =
        (struct bt_hci_cp_le_read_remote_features *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    le_read_remote_features->handle = handle;

    bt_hci_cmd(BT_HCI_OP_LE_READ_REMOTE_FEATURES, sizeof(*le_read_remote_features));
}
#endif

static void bt_hci_cmd_le_encrypt(const uint8_t *key, uint8_t *plaintext) {
    struct bt_hci_cp_le_encrypt *le_encrypt = (struct bt_hci_cp_le_encrypt *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    memcpy((void *)&le_encrypt->key, key, sizeof(le_encrypt->key));
    memcpy((void *)&le_encrypt->plaintext, plaintext, sizeof(le_encrypt->plaintext));

    bt_hci_cmd(BT_HCI_OP_LE_ENCRYPT, sizeof(*le_encrypt));
}

static void bt_hci_cmd_le_rand(void) {
    printf("# %s\n", __FUNCTION__);

    bt_hci_cmd(BT_HCI_OP_LE_RAND, 0);
}

static void bt_hci_cmd_le_start_encryption(uint16_t handle, uint64_t rand, uint16_t ediv, uint8_t *ltk) {
    struct bt_hci_cp_le_start_encryption *le_start_encryption = (struct bt_hci_cp_le_start_encryption *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    le_start_encryption->handle = handle;
    le_start_encryption->rand = rand;
    le_start_encryption->ediv = ediv;
    memcpy((void *)&le_start_encryption->ltk, ltk, sizeof(le_start_encryption->ltk));

    bt_hci_cmd(BT_HCI_OP_LE_START_ENCRYPTION, sizeof(*le_start_encryption));
}

static void bt_hci_cmd_le_ltk_req_reply(
        uint16_t handle, const uint8_t ltk[16]) {
    struct bt_hci_cp_le_ltk_req_reply *reply =
        (struct bt_hci_cp_le_ltk_req_reply *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    reply->handle = handle;
    memcpy(reply->ltk, ltk, sizeof(reply->ltk));
    bt_hci_cmd(BT_HCI_OP_LE_LTK_REQ_REPLY, sizeof(*reply));
}

static void bt_hci_cmd_le_ltk_req_neg_reply(uint16_t handle) {
    struct bt_hci_cp_le_ltk_req_neg_reply *reply =
        (struct bt_hci_cp_le_ltk_req_neg_reply *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    reply->handle = handle;
    bt_hci_cmd(BT_HCI_OP_LE_LTK_REQ_NEG_REPLY, sizeof(*reply));
}

#if 0
static void bt_hci_cmd_le_set_ext_scan_param(void *cp) {
    struct bt_hci_cp_le_set_ext_scan_param *le_set_ext_scan_param = (struct bt_hci_cp_le_set_ext_scan_param *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    le_set_ext_scan_param->own_addr_type = 0x01;
    le_set_ext_scan_param->filter_policy = 0x00;
    le_set_ext_scan_param->phys = BT_HCI_LE_EXT_SCAN_PHY_1M;
    le_set_ext_scan_param->p[0].type = 0x01;
    le_set_ext_scan_param->p[0].interval = 6553;
    le_set_ext_scan_param->p[0].window = 1638;

    bt_hci_cmd(BT_HCI_OP_LE_SET_EXT_SCAN_PARAM, sizeof(*le_set_ext_scan_param) - sizeof(le_set_ext_scan_param->p) + sizeof(*le_set_ext_scan_param->p));
}

static void bt_hci_cmd_le_set_ext_scan_enable(void *cp) {
    struct bt_hci_cp_le_set_ext_scan_enable *le_set_ext_scan_enable = (struct bt_hci_cp_le_set_ext_scan_enable *)&bt_hci_pkt_tmp.cp;
    printf("# %s\n", __FUNCTION__);

    le_set_ext_scan_enable->enable = (uint32_t)cp;
    le_set_ext_scan_enable->filter_dup = 0x01;
    le_set_ext_scan_enable->duration = 0x00;
    le_set_ext_scan_enable->period = 0x00;

    bt_hci_cmd(BT_HCI_OP_LE_SET_EXT_SCAN_ENABLE, sizeof(*le_set_ext_scan_enable));
}
#endif

static void bt_hci_le_meta_evt_hdlr(struct bt_hci_pkt *bt_hci_evt_pkt) {
    struct bt_hci_evt_le_meta_event *le_meta_event = (struct bt_hci_evt_le_meta_event *)bt_hci_evt_pkt->evt_data;
    struct bt_dev *device = NULL;

    switch (le_meta_event->subevent) {
        case BT_HCI_EVT_LE_CONN_COMPLETE:
        case BT_HCI_EVT_LE_ENH_CONN_COMPLETE:
        {
            struct bt_hci_evt_le_conn_complete connection = {0};
            const uint8_t *connection_data =
                bt_hci_evt_pkt->evt_data +
                sizeof(struct bt_hci_evt_le_meta_event);
            const uint16_t required_length =
                sizeof(struct bt_hci_evt_le_meta_event) +
                (le_meta_event->subevent == BT_HCI_EVT_LE_ENH_CONN_COMPLETE
                    ? sizeof(struct bt_hci_evt_le_enh_conn_complete)
                    : sizeof(struct bt_hci_evt_le_conn_complete));
            if (bt_hci_evt_pkt->evt_hdr.len < required_length) {
                printf("# truncated LE connection complete\n");
                break;
            }

            if (le_meta_event->subevent ==
                    BT_HCI_EVT_LE_ENH_CONN_COMPLETE) {
                const struct bt_hci_evt_le_enh_conn_complete *enhanced =
                    (const struct bt_hci_evt_le_enh_conn_complete *)
                        connection_data;
                connection.status = enhanced->status;
                connection.handle = enhanced->handle;
                connection.role = enhanced->role;
                connection.peer_addr = enhanced->peer_addr;
                connection.interval = enhanced->interval;
                connection.latency = enhanced->latency;
                connection.supv_timeout = enhanced->supv_timeout;
                connection.clock_accuracy = enhanced->clock_accuracy;
            }
            else {
                const struct bt_hci_evt_le_conn_complete *standard =
                    (const struct bt_hci_evt_le_conn_complete *)
                        connection_data;
                connection = *standard;
            }
            struct bt_hci_evt_le_conn_complete *le_conn_complete =
                &connection;
            printf("# BT_HCI_EVT_LE_CONN_COMPLETE\n");
            bt_host_get_dev_from_bdaddr(le_conn_complete->peer_addr.a.val, &device);
            if (input_suspend_requested || input_suspended) {
                if (!le_conn_complete->status) {
                    const uint16_t unexpected_handle =
                        le_conn_complete->handle;
                    bt_hci_cmd_disconnect(
                        (void *)&unexpected_handle,
                        BT_HCI_ERR_LOCALHOST_TERM_CONN);
                }
                if (device) bt_host_reset_dev(device);
                break;
            }
            if (device) {
                if (le_conn_complete->status) {
                    device->pkt_retry++;
                    printf("# dev: %ld error: 0x%02X\n", device->ids.id, le_conn_complete->status);
                    if (!atomic_test_bit(&device->flags, BT_DEV_PAGE) && device->pkt_retry < BT_MAX_RETRY) {
                        bt_hci_cmd_le_create_conn((void *)&le_conn_complete->peer_addr);
                    }
                    else {
                        bt_host_reset_dev(device);
                        if (config.global_cfg.inquiry_mode == INQ_AUTO && bt_host_get_active_dev(&device) == BT_NONE) {
                            bt_hci_start_inquiry();;
                        }
                        else {
                            bt_hci_cmd_le_set_scan_enable(0);
                            bt_hci_cmd_le_set_scan_param_passive();
                            bt_hci_cmd_le_set_scan_enable(1);
                        }
                    }
                }
                else {
                    struct bt_smp_encrypt_info encrypt_info = {0};
                    struct bt_smp_master_ident master_ident = {0};
                    bt_nb_inquiry = BT_INQUIRY_MAX;
                    device->acl_handle = le_conn_complete->handle;
                    device->pkt_retry = 0;
                    printf("dev: %ld acl_handle: 0x%04X\n", device->ids.id, device->acl_handle);
                    bt_mon_log(true, "dev: %ld acl_handle: 0x%04X\n", device->ids.id, device->acl_handle);
                    atomic_set_bit(&device->flags, BT_DEV_IS_BLE);
                    if (bt_host_load_le_ltk(&device->le_remote_bdaddr, &encrypt_info, &master_ident) == 0) {
                        bt_hci_start_encryption(device->acl_handle, *(uint64_t *)master_ident.rand, *(uint16_t *)master_ident.ediv, encrypt_info.ltk);
                    }
                    else if (device->ids.type == BT_SW2) {
                        /* Switch 2 performs its initial key exchange over its
                         * vendor GATT service at security level low. A normal
                         * SMP Pairing Request makes the controller reject the
                         * connection before that exchange can run. */
                        bt_att_hid_init(device);
                    }
                    else {
                        bt_smp_pairing_start(device);
                    }
                    bt_hci_cmd_le_set_scan_enable(0);
                    bt_hci_cmd_le_set_scan_param_active();
                    bt_hci_cmd_le_set_scan_enable(1);
                }
            }
            else {
                bt_host_get_dev_conf(&device);

#ifdef ADAPT_BLUERETRO_BT_OUTPUT_EXPERIMENTAL
                if (output_mode_enabled || adapt_bt_output_enabled()) {
                    if (!le_conn_complete->status) {
                        const uint16_t unexpectedHandle =
                            le_conn_complete->handle;
                        bt_hci_cmd_disconnect(
                            (void *)&unexpectedHandle,
                            BT_HCI_ERR_LOCALHOST_TERM_CONN);
                    }
                    break;
                }
#endif
                if (!le_conn_complete->status && !atomic_test_bit(&device->flags, BT_DEV_DEVICE_FOUND)) {
                    atomic_set_bit(&device->flags, BT_DEV_DEVICE_FOUND);
                    device->acl_handle = le_conn_complete->handle;
                }
                else {
                    printf("# dev NULL!\n");
                }
            }
            break;
        }
        case BT_HCI_EVT_LE_LTK_REQUEST:
        {
            struct bt_hci_evt_le_ltk_request *request =
                (struct bt_hci_evt_le_ltk_request *)
                    (bt_hci_evt_pkt->evt_data +
                     sizeof(struct bt_hci_evt_le_meta_event));
            bt_hci_cmd_le_ltk_req_neg_reply(request->handle);
            break;
        }
        case BT_HCI_EVT_LE_CONN_PARAM_REQ:
        {
            const uint16_t required_length =
                sizeof(struct bt_hci_evt_le_meta_event) +
                sizeof(struct bt_hci_evt_le_conn_param_req);
            if (bt_hci_evt_pkt->evt_hdr.len < required_length) {
                printf("# truncated LE connection parameter request\n");
                break;
            }

            const struct bt_hci_evt_le_conn_param_req *request =
                (const struct bt_hci_evt_le_conn_param_req *)
                    (bt_hci_evt_pkt->evt_data +
                     sizeof(struct bt_hci_evt_le_meta_event));
            printf("# BT_HCI_EVT_LE_CONN_PARAM_REQ handle: 0x%04X int: %u-%u lat: %u tout: %u\n",
                request->handle, request->interval_min,
                request->interval_max, request->latency,
                request->timeout);
            if (bt_hci_le_conn_param_req_valid(request)) {
                bt_hci_cmd_le_conn_param_req_reply(request);
            }
            else {
                bt_hci_cmd_le_conn_param_req_neg_reply(
                    request->handle, BT_HCI_ERR_UNACCEPT_CONN_PARAM);
            }
            break;
        }
        case BT_HCI_EVT_LE_ADVERTISING_REPORT:
        {
            if (input_suspend_requested || input_suspended) break;
#ifdef ADAPT_BLUERETRO_BT_OUTPUT_EXPERIMENTAL
            if (output_mode_enabled) break;
#endif
            const uint8_t *event_end = bt_hci_evt_pkt->evt_data +
                bt_hci_evt_pkt->evt_hdr.len;
            const uint8_t *cursor = bt_hci_evt_pkt->evt_data +
                sizeof(struct bt_hci_evt_le_meta_event);
            if (cursor >= event_end) break;
            const uint8_t report_count = *cursor++;
            printf("# BT_HCI_EVT_LE_ADVERTISING_REPORT count=%u\n",
                report_count);

            for (uint8_t report_index = 0;
                    report_index < report_count; ++report_index) {
                const size_t header_length =
                    offsetof(struct bt_hci_evt_le_advertising_info, data);
                if ((size_t)(event_end - cursor) < header_length + 1u) {
                    printf("# truncated LE advertising report header\n");
                    break;
                }
                const struct bt_hci_evt_le_advertising_info *adv =
                    (const struct bt_hci_evt_le_advertising_info *)cursor;
                const size_t record_length = header_length +
                    (size_t)adv->length + 1u; /* trailing RSSI */
                if ((size_t)(event_end - cursor) < record_length) {
                    printf("# truncated LE advertising report data\n");
                    break;
                }
                cursor += record_length;

                bool has_stored_ltk = false;
                if (adv->evt_type == BT_LE_ADV_IND &&
                        bt_host_load_le_ltk(&adv->addr, NULL, NULL) == 0) {
                    has_stored_ltk = true;
                }
                adapt_le_adv_identity_t identity = adapt_le_adv_classify(
                    adv->data, adv->length, inquiry_state != 0);
                if (identity.malformed) {
                    printf("# malformed LE advertising fields\n");
                    continue;
                }
                if (adv->evt_type != BT_LE_ADV_DIRECT_IND &&
                        !identity.accepted && !has_stored_ltk) {
                    continue;
                }

                bt_host_get_dev_from_bdaddr(adv->addr.a.val, &device);
                if (device == NULL) {
                    (void)bt_host_get_new_dev(&device);
                    if (device) {
                        bt_host_reset_dev(device);
                        memcpy((uint8_t *)&device->le_remote_bdaddr,
                            (const uint8_t *)&adv->addr,
                            sizeof(device->le_remote_bdaddr));
                        device->ids.type = identity.is_switch2 ?
                            BT_SW2 : BT_HID_GENERIC;
                        bt_l2cap_init_dev_scid(device);
                        atomic_set_bit(&device->flags, BT_DEV_DEVICE_FOUND);
                        bt_hci_cmd_le_set_scan_enable(0);
                        bt_hci_cmd_le_set_adv_disable(NULL);
                        bt_hci_cmd_le_create_conn((void *)&adv->addr);
                        printf("LE ADV dev: %ld type: %ld bdaddr: %02X - %02X:%02X:%02X:%02X:%02X:%02X\n", device->ids.id, device->ids.type, device->le_remote_bdaddr.type,
                            device->remote_bdaddr[5], device->remote_bdaddr[4], device->remote_bdaddr[3],
                            device->remote_bdaddr[2], device->remote_bdaddr[1], device->remote_bdaddr[0]);
                        bt_mon_log(true, "LE ADV dev: %ld type: %ld bdaddr: %02X - %02X:%02X:%02X:%02X:%02X:%02X\n", device->ids.id, device->ids.type, device->le_remote_bdaddr.type,
                            device->remote_bdaddr[5], device->remote_bdaddr[4], device->remote_bdaddr[3],
                            device->remote_bdaddr[2], device->remote_bdaddr[1], device->remote_bdaddr[0]);
                    }
                }
                /* Only one LE create-connection procedure can be active. */
                break;
            }
            break;
        }
        case BT_HCI_EVT_LE_CONN_UPDATE_COMPLETE:
        {
            struct bt_hci_evt_le_conn_update_complete *conn =
                (struct bt_hci_evt_le_conn_update_complete *)(bt_hci_evt_pkt->evt_data + sizeof(struct bt_hci_evt_le_meta_event));
            printf("# BT_HCI_EVT_LE_CONN_UPDATE_COMPLETE sts: %d, int: %d, lat: %d, tout: %d\n",
                conn->status, conn->interval, conn->latency, conn->supv_timeout);
            if (device) {
                atomic_set_bit(&device->flags, BT_DEV_PPCP_DONE);
            }
            break;
        }
        case BT_HCI_EV_LE_REMOTE_FEAT_COMPLETE:
        {
            struct bt_hci_evt_le_remote_feat_complete *le_remote_feat =
                (struct bt_hci_evt_le_remote_feat_complete *)(bt_hci_evt_pkt->evt_data + sizeof(struct bt_hci_evt_le_meta_event));
            printf("# BT_HCI_EVT_LE_REMOTE_FEAT_COMPLETE\n");
            bt_host_get_dev_from_handle(le_remote_feat->handle, &device);
            if (device) {
                if (le_remote_feat->status) {
                    printf("# dev: %ld error: 0x%02X\n", device->ids.id, le_remote_feat->status);
                }
            }
            else {
                printf("# dev NULL!\n");
            }
            break;
        }
    }
}

static void bt_hci_start_inquiry_cfg_check(void *cp) {
    if (input_suspend_requested || input_suspended) return;
    if (config.global_cfg.inquiry_mode == INQ_AUTO) {
        bt_hci_start_inquiry();
    }
    else {
        bt_hci_request_discovery_scan(false);
    }
}

static void bt_hci_load_le_accept_list(void *cp) {
    bt_addr_le_t le_bdaddr;
    if (bt_host_get_next_accept_le_bdaddr(&le_bdaddr) == 0) {
        bt_hci_cmd_le_add_dev_to_wl(&le_bdaddr);
    }
    else {
        bt_hci_pkt_retry = 0;
        bt_hci_q_conf(1);
    }
}

static int32_t bt_hci_get_random_context(struct bt_dev **device, bt_hci_le_cb_t *cb) {
    size_t len;
    struct bt_hci_le_cb *tmp = (struct bt_hci_le_cb *)xRingbufferReceive(randq_hdl, &len, 0);
    if (tmp) {
        *device = tmp->device;
        *cb = tmp->callback;
        vRingbufferReturnItem(randq_hdl, (void *)tmp);
        return 0;
    }
    return -1;
}

static int32_t bt_hci_get_encrypt_context(struct bt_dev **device, bt_hci_le_cb_t *cb) {
    size_t len;
    struct bt_hci_le_cb *tmp = (struct bt_hci_le_cb *)xRingbufferReceive(encryptq_hdl, &len, 0);
    if (tmp) {
        *device = tmp->device;
        *cb = tmp->callback;
        vRingbufferReturnItem(encryptq_hdl, (void *)tmp);
        return 0;
    }
    return -1;
}

static void bt_hci_set_device_name(void) {
#if defined(ADAPT_ESP32_PRODUCT_NOVA) && ADAPT_ESP32_PRODUCT_NOVA
    const char *system_name = "NOVA";
#else
    const char *system_name = wired_get_sys_name();
#endif
    snprintf(local_name, sizeof(local_name), "BlueRetro_%.6s_%02X%02X",
        system_name ? system_name : "", local_bdaddr[1], local_bdaddr[0]);
    printf("# local_name: %s\n", local_name);
}

int32_t bt_hci_init(void) {
    bt_config_service_enabled = false;
    if (randq_hdl == NULL) {
        randq_hdl = xRingbufferCreate(sizeof(struct bt_hci_le_cb) * 8, RINGBUF_TYPE_NOSPLIT);
        if (randq_hdl == NULL) {
            printf("# Failed to create randq ring buffer\n");
            return -1;
        }
    }

    if (encryptq_hdl == NULL) {
        encryptq_hdl = xRingbufferCreate(sizeof(struct bt_hci_le_cb) * 8, RINGBUF_TYPE_NOSPLIT);
        if (encryptq_hdl == NULL) {
            printf("# Failed to create randq ring buffer\n");
            return -1;
        }
    }

    bt_config_state = 0;
    bt_config_expected_opcode = 0;
    bt_config_command_pending = false;
    bt_config_dispatching = false;
    bt_config_ready = false;
    bt_config_retry_after_us = 0;
    bt_config_final_failed = false;
    bt_config_final_dispatching = false;
    discovery_scan_step = BT_HCI_DISCOVERY_SCAN_IDLE;
    discovery_scan_desired_active = false;
    discovery_scan_transition_active = false;
    discovery_scan_command_failed = false;
    discovery_scan_command_ordinal = 0;
    discovery_classic_start_due_us = 0;
    bt_config_final_pending_commands = 0;
    memset(bt_config_final_command_first, 0,
        sizeof(bt_config_final_command_first));
    memset(bt_config_final_command_targets, 0,
        sizeof(bt_config_final_command_targets));
    if (input_suspend_requested != input_suspended) {
        input_transition_state = BT_HCI_INPUT_TRANSITION_WAIT_CONFIG;
        input_transition_started_us = esp_timer_get_time();
    }
    bt_hci_q_conf(0);
    bt_config_service_enabled = true;

    return 0;
}

const char *bt_hci_get_device_name(void) {
    return local_name;
}

bool bt_hci_get_local_addr(uint8_t addr[6]) {
    bool valid = false;
    for (uint32_t i = 0; i < sizeof(local_bdaddr); i++) {
        valid |= local_bdaddr[i] != 0;
    }
    if (addr) {
        memcpy(addr, local_bdaddr, sizeof(local_bdaddr));
    }
    return valid;
}

static bool bt_hci_take_bonded_connect(const uint8_t addr[6]) {
    const int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&input_admission_mux);
    const bool match = now < bonded_connect_until_us &&
        memcmp(addr, bonded_connect_addr, sizeof(bonded_connect_addr)) == 0;
    if (match) bonded_connect_until_us = 0;
    portEXIT_CRITICAL(&input_admission_mux);
    return match;
}

bool bt_hci_connect_bonded(uint8_t addr[6]) {
    struct bt_dev *device = NULL;
    if (bt_host_get_dev_from_bdaddr(addr, &device) >= 0) return true;
    if (bt_host_get_new_dev(&device) < 0) return false;

    const int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&input_admission_mux);
    if (now < bonded_connect_until_us) {
        portEXIT_CRITICAL(&input_admission_mux);
        return false;
    }
    memcpy(bonded_connect_addr, addr, sizeof(bonded_connect_addr));
    bonded_connect_until_us = now + BT_HCI_BONDED_CONNECT_TIMEOUT_US;
    portEXIT_CRITICAL(&input_admission_mux);

    // The completion handler registers the device on the same task that
    // owns the slots for inquiry and incoming Classic Bluetooth connections.
    // A saved bond has no recent inquiry data about the peer's scan interval.
    if (bt_hci_cmd_connect(addr, 0x02)) return true; /* R2 */
    (void)bt_hci_take_bonded_connect(addr);
    return false;
}

static void bt_hci_init_classic_device(struct bt_dev *device, const uint8_t addr[6]) {
    bt_host_reset_dev(device);
    memcpy(device->remote_bdaddr, addr, sizeof(device->remote_bdaddr));
    device->ids.type = BT_HID_GENERIC;
    bt_l2cap_init_dev_scid(device);
    atomic_set_bit(&device->flags, BT_DEV_DEVICE_FOUND);
}

static bool bt_hci_discovery_scan_allowed(void) {
#ifdef ADAPT_BLUERETRO_BT_OUTPUT_EXPERIMENTAL
    if (output_mode_enabled) return false;
#endif
    return !input_suspend_requested && !input_suspended;
}

static void bt_hci_request_discovery_scan(bool active) {
    if (!bt_hci_discovery_scan_allowed()) return;
    discovery_scan_desired_active = active;
    if (discovery_scan_step != BT_HCI_DISCOVERY_SCAN_IDLE) return;

    discovery_scan_transition_active = active;
    discovery_scan_command_failed = false;
    discovery_scan_step = BT_HCI_DISCOVERY_SCAN_WAIT_DISABLE;
    discovery_scan_command_ordinal =
        bt_hci_tracked_issued[BT_HCI_TRACK_LE_SCAN] + 1;
    bt_hci_cmd_le_set_scan_enable(0);
    if (bt_hci_tracked_issued[BT_HCI_TRACK_LE_SCAN] <
            discovery_scan_command_ordinal) {
        discovery_scan_step = BT_HCI_DISCOVERY_SCAN_IDLE;
    }
}

static enum bt_hci_tracked_command bt_hci_discovery_scan_command(void) {
    switch (discovery_scan_step) {
        case BT_HCI_DISCOVERY_SCAN_WAIT_CLASSIC_PAGE:
            return BT_HCI_TRACK_BREDR_SCAN;
        case BT_HCI_DISCOVERY_SCAN_WAIT_PARAMS:
            return BT_HCI_TRACK_LE_SCAN_PARAM;
        default:
            return BT_HCI_TRACK_LE_SCAN;
    }
}

static void bt_hci_discovery_scan_command_complete(uint32_t index,
        uint32_t ordinal, uint8_t status) {
    if (discovery_scan_step == BT_HCI_DISCOVERY_SCAN_IDLE ||
            ordinal != discovery_scan_command_ordinal ||
            index != bt_hci_discovery_scan_command()) return;
    const bool idempotent_disable =
        discovery_scan_step == BT_HCI_DISCOVERY_SCAN_WAIT_DISABLE &&
        status == BT_HCI_ERR_CMD_DISALLOWED;
    discovery_scan_command_failed =
        status != BT_HCI_ERR_SUCCESS && !idempotent_disable;
}

static void bt_hci_service_discovery_scan(void) {
    if (!bt_hci_discovery_scan_allowed()) {
        discovery_scan_step = BT_HCI_DISCOVERY_SCAN_IDLE;
        discovery_classic_start_due_us = 0;
        return;
    }
    if (discovery_scan_step == BT_HCI_DISCOVERY_SCAN_IDLE) {
        if (discovery_classic_start_due_us != 0 && inquiry_state != 0 &&
                esp_timer_get_time() >= discovery_classic_start_due_us) {
            discovery_classic_start_due_us = 0;
            bt_hci_cmd_periodic_inquiry(NULL);
        }
        return;
    }
    const enum bt_hci_tracked_command expected =
        bt_hci_discovery_scan_command();
    if (bt_hci_tracked_completed[expected] <
            discovery_scan_command_ordinal) return;
    if (discovery_scan_command_failed) {
        printf("# BLE discovery scan transition failed at step %u\n",
            (unsigned)discovery_scan_step);
        discovery_scan_step = BT_HCI_DISCOVERY_SCAN_IDLE;
        return;
    }

    if (discovery_scan_step == BT_HCI_DISCOVERY_SCAN_WAIT_DISABLE) {
        // ESP32 can acknowledge a Classic page-scan write without enabling
        // it during an active LE scan. Restore Classic while LE is stopped.
        discovery_scan_step = BT_HCI_DISCOVERY_SCAN_WAIT_CLASSIC_PAGE;
        discovery_scan_command_ordinal =
            bt_hci_tracked_issued[BT_HCI_TRACK_BREDR_SCAN] + 1;
        if (!bt_hci_write_classic_page_scan(true)) {
            discovery_scan_step = BT_HCI_DISCOVERY_SCAN_IDLE;
        }
        return;
    }
    if (discovery_scan_step == BT_HCI_DISCOVERY_SCAN_WAIT_CLASSIC_PAGE) {
        discovery_scan_step = BT_HCI_DISCOVERY_SCAN_WAIT_PARAMS;
        discovery_scan_command_ordinal =
            bt_hci_tracked_issued[BT_HCI_TRACK_LE_SCAN_PARAM] + 1;
        if (discovery_scan_transition_active) {
            bt_hci_cmd_le_set_scan_param_active();
        }
        else {
            bt_hci_cmd_le_set_scan_param_passive();
        }
        return;
    }
    if (discovery_scan_step == BT_HCI_DISCOVERY_SCAN_WAIT_PARAMS) {
        discovery_scan_step = BT_HCI_DISCOVERY_SCAN_WAIT_ENABLE;
        discovery_scan_command_ordinal =
            bt_hci_tracked_issued[BT_HCI_TRACK_LE_SCAN] + 1;
        bt_hci_cmd_le_set_scan_enable(1);
        return;
    }

    discovery_scan_step = BT_HCI_DISCOVERY_SCAN_IDLE;
    if (discovery_scan_transition_active !=
            discovery_scan_desired_active) {
        bt_hci_request_discovery_scan(discovery_scan_desired_active);
        return;
    }
    if (discovery_scan_transition_active && inquiry_state != 0) {
        discovery_classic_start_due_us =
            esp_timer_get_time() + BT_HCI_BLE_ONLY_INQUIRY_US;
        printf("# BLE-only inquiry window started\n");
    }
    else {
        discovery_classic_start_due_us = 0;
    }
}
void bt_hci_start_inquiry(void) {
    if (!inquiry_override && !input_suspend_requested &&
        !input_suspended) {
#ifndef ADAPT_BLUERETRO_BRIDGE
        err_led_pulse();
#endif
        inquiry_state = 1;
        bt_nb_inquiry = 0;
        bt_hci_request_discovery_scan(true);
    }
}

void bt_hci_stop_inquiry(void) {
    if (inquiry_state != 0) {
        bt_hci_cmd_exit_periodic_inquiry(NULL);
    }
    inquiry_state = 0;
    discovery_classic_start_due_us = 0;
    bt_hci_request_discovery_scan(false);
#ifndef ADAPT_BLUERETRO_BRIDGE
    err_led_clear();
#endif
}

uint32_t bt_hci_get_inquiry(void) {
    return inquiry_state;
}

void bt_hci_inquiry_override(uint32_t state) {
    inquiry_override = state;
}

static bool bt_hci_input_connections_active(void) {
    if (input_disconnect_count != 0) return true;
    struct bt_dev *device = NULL;
    if (bt_host_get_active_dev(&device) != BT_NONE) return true;
    bt_host_get_dev_conf(&device);
    return device != NULL &&
        atomic_test_bit(&device->flags, BT_DEV_DEVICE_FOUND);
}
bool bt_hci_try_suspend_input_if_idle(void) {
    bool claimed = false;
    portENTER_CRITICAL(&input_admission_mux);
    if (input_event_dispatch_depth == 0 &&
        !bt_hci_input_connections_active()) {
        /*
         * Publish the request before VHCI event dispatch can resume. A
         * connection event which starts after this claim will take the
         * existing reject/disconnect path instead of publishing a device.
         */
        input_suspend_requested = true;
        claimed = true;
    }
    portEXIT_CRITICAL(&input_admission_mux);
    if (!claimed) return false;
    bt_hci_set_input_suspended(true);
    return true;
}

void bt_hci_input_event_dispatch_begin(void) {
    portENTER_CRITICAL(&input_admission_mux);
    input_event_dispatch_depth++;
    portEXIT_CRITICAL(&input_admission_mux);
}

void bt_hci_input_event_dispatch_end(void) {
    portENTER_CRITICAL(&input_admission_mux);
    if (input_event_dispatch_depth != 0) input_event_dispatch_depth--;
    portEXIT_CRITICAL(&input_admission_mux);
}


static void bt_hci_finish_input_transition(void) {
    if (input_transition_dispatching) return;
    if (input_transition_pending_commands != 0) return;
    if (input_transition_failed) {
        bt_hci_recover_input_transition(
            input_transition_target
                ? "suspend command failed"
                : "resume command failed");
        return;
    }
    if (input_transition_target && bt_hci_input_connections_active()) return;

    input_suspended = input_transition_target;
    input_transition_state = BT_HCI_INPUT_TRANSITION_IDLE;
    input_transition_started_us = 0;
    if (input_suspend_requested != input_suspended) {
        bt_hci_begin_input_transition();
    }
}

static bool bt_hci_transition_command_was_issued(
        enum bt_hci_tracked_command command, uint32_t before) {
    if (bt_hci_tracked_issued[command] != before) return true;
    input_transition_failed = true;
    return false;
}

static void bt_hci_begin_input_transition(void) {
    if (input_suspend_requested == input_suspended) {
        input_transition_pending_commands = 0;
        memset(input_transition_command_first, 0,
            sizeof(input_transition_command_first));
        memset(input_transition_command_targets, 0,
            sizeof(input_transition_command_targets));
        input_transition_failed = false;
        input_transition_state = BT_HCI_INPUT_TRANSITION_IDLE;
        input_transition_started_us = 0;
        return;
    }
    if (!bt_config_ready) {
        input_transition_state = BT_HCI_INPUT_TRANSITION_WAIT_CONFIG;
        if (input_transition_started_us == 0) {
            input_transition_started_us = esp_timer_get_time();
        }
        return;
    }
#ifdef ADAPT_BLUERETRO_BT_OUTPUT_EXPERIMENTAL
    if (output_mode_enabled) {
        bt_hci_recover_input_transition("output role conflict");
        return;
    }
#endif

    input_transition_target = input_suspend_requested;
    input_transition_pending_commands = 0;
    memset(input_transition_command_first, 0,
        sizeof(input_transition_command_first));
    memset(input_transition_command_targets, 0,
        sizeof(input_transition_command_targets));
    input_transition_failed = false;
    input_transition_dispatching = true;
    input_transition_state = input_transition_target
        ? BT_HCI_INPUT_TRANSITION_SUSPENDING
        : BT_HCI_INPUT_TRANSITION_RESUMING;
    input_transition_started_us = esp_timer_get_time();

    if (input_transition_target) {
        const bool periodic_inquiry_active = inquiry_state != 0;
        inquiry_override = 1;
        inquiry_state = 0;

        uint32_t before =
            bt_hci_tracked_issued[BT_HCI_TRACK_LE_CONNECT_CANCEL];
        bt_hci_cmd(BT_HCI_OP_LE_CREATE_CONN_CANCEL, 0);
        bt_hci_transition_command_was_issued(
            BT_HCI_TRACK_LE_CONNECT_CANCEL, before);
        if (periodic_inquiry_active) {
            before = bt_hci_tracked_issued[
                BT_HCI_TRACK_PERIODIC_INQUIRY_STOP];
            bt_hci_cmd_exit_periodic_inquiry(NULL);
            bt_hci_transition_command_was_issued(
                BT_HCI_TRACK_PERIODIC_INQUIRY_STOP, before);
        }
        before = bt_hci_tracked_issued[BT_HCI_TRACK_BREDR_SCAN];
        bt_hci_write_classic_page_scan(false);
        bt_hci_transition_command_was_issued(
            BT_HCI_TRACK_BREDR_SCAN, before);
        before = bt_hci_tracked_issued[BT_HCI_TRACK_LE_SCAN];
        bt_hci_cmd_le_set_scan_enable(0);
        bt_hci_transition_command_was_issued(
            BT_HCI_TRACK_LE_SCAN, before);
        before =
            bt_hci_tracked_issued[BT_HCI_TRACK_LE_ADVERTISING];
        bt_hci_cmd_le_set_adv_disable(NULL);
        bt_hci_transition_command_was_issued(
            BT_HCI_TRACK_LE_ADVERTISING, before);
    }
    else {
        inquiry_override = 0;
        inquiry_state = 0;

        uint32_t before =
            bt_hci_tracked_issued[BT_HCI_TRACK_BREDR_SCAN];
        // Suspension stopped LE scanning. Restore Classic before starting it.
        bt_hci_write_classic_page_scan(true);
        bt_hci_transition_command_was_issued(
            BT_HCI_TRACK_BREDR_SCAN, before);
        before =
            bt_hci_tracked_issued[BT_HCI_TRACK_LE_SCAN_PARAM];
        bt_hci_cmd_le_set_scan_param_passive();
        bt_hci_transition_command_was_issued(
            BT_HCI_TRACK_LE_SCAN_PARAM, before);
        before = bt_hci_tracked_issued[BT_HCI_TRACK_LE_SCAN];
        bt_hci_cmd_le_set_scan_enable(1);
        bt_hci_transition_command_was_issued(
            BT_HCI_TRACK_LE_SCAN, before);
        before =
            bt_hci_tracked_issued[BT_HCI_TRACK_LE_ADVERTISING];
        bt_hci_cmd_le_set_adv_enable(NULL);
        bt_hci_transition_command_was_issued(
            BT_HCI_TRACK_LE_ADVERTISING, before);
    }
    input_transition_dispatching = false;
    bt_hci_finish_input_transition();
}

static void bt_hci_tracked_command_complete(uint16_t opcode,
        uint8_t status) {
    const int32_t tracked_index = bt_hci_tracked_command_index(opcode);
    if (tracked_index < 0) return;
    const uint32_t index = (uint32_t)tracked_index;
    const uint32_t command_bit = bt_hci_tracked_command_bit(index);
    const uint32_t completion_ordinal =
        ++bt_hci_tracked_completed[index];

    bt_hci_discovery_scan_command_complete(
        index, completion_ordinal, status);

    /*
     * Cancelling an inactive inquiry/LE connection is already quiescent.
     * Every command which actually controls scan or advertising state must
     * succeed; otherwise suspension remains false and Wi-Fi fails closed.
     */
    if ((bt_config_final_pending_commands & command_bit) &&
        completion_ordinal >= bt_config_final_command_first[index] &&
        completion_ordinal <= bt_config_final_command_targets[index]) {
        /*
         * The discovery tail deliberately sends LE scan-disable followed by
         * scan-enable with the same opcode. Only the final instance defines
         * the requested state; ESP32 returns Command Disallowed for harmless
         * idempotent disable/enable requests on some controller revisions.
         */
        const bool idempotent_discovery_state =
            status == BT_HCI_ERR_CMD_DISALLOWED &&
            (index == BT_HCI_TRACK_LE_SCAN ||
             index == BT_HCI_TRACK_PERIODIC_INQUIRY_START);
        if (completion_ordinal ==
                bt_config_final_command_targets[index] &&
            status != BT_HCI_ERR_SUCCESS &&
            status != BT_HCI_ERR_UNKNOWN_CMD &&
            !idempotent_discovery_state) {
            bt_config_final_failed = true;
        }
        if (completion_ordinal >=
            bt_config_final_command_targets[index]) {
            bt_config_final_pending_commands &= ~command_bit;
            bt_hci_finish_config_final_commands();
        }
    }

    if ((input_transition_state == BT_HCI_INPUT_TRANSITION_SUSPENDING ||
         input_transition_state == BT_HCI_INPUT_TRANSITION_RESUMING) &&
        (input_transition_pending_commands & command_bit) &&
        completion_ordinal >= input_transition_command_first[index] &&
        completion_ordinal <= input_transition_command_targets[index]) {
        const bool inactive_cancel =
            input_transition_target &&
            (index == BT_HCI_TRACK_PERIODIC_INQUIRY_STOP ||
             index == BT_HCI_TRACK_LE_CONNECT_CANCEL ||
             index == BT_HCI_TRACK_CONNECT_CANCEL) &&
            status == BT_HCI_ERR_CMD_DISALLOWED;
        const bool idempotent_suspend_disable =
            input_transition_target &&
            (index == BT_HCI_TRACK_LE_SCAN ||
             index == BT_HCI_TRACK_LE_ADVERTISING) &&
            status == BT_HCI_ERR_CMD_DISALLOWED;
        if (status != BT_HCI_ERR_SUCCESS &&
            !inactive_cancel && !idempotent_suspend_disable) {
            input_transition_failed = true;
            printf("# BT input transition opcode 0x%04X failed: 0x%02X\n",
                opcode, status);
        }
        if (completion_ordinal >= input_transition_command_targets[index]) {
            input_transition_pending_commands &= ~command_bit;
            bt_hci_finish_input_transition();
        }
    }
}

void bt_hci_set_input_suspended(bool suspended) {
    if (input_suspend_requested == suspended) {
        if (input_transition_state == BT_HCI_INPUT_TRANSITION_FAILED) {
            bt_hci_recover_input_transition("failed transition retry");
        }
        else if (input_transition_state ==
                     BT_HCI_INPUT_TRANSITION_WAIT_CONFIG &&
                 suspended == input_suspended) {
            input_transition_state = BT_HCI_INPUT_TRANSITION_IDLE;
            input_transition_started_us = 0;
        }
        else if (input_transition_state == BT_HCI_INPUT_TRANSITION_IDLE &&
                 suspended != input_suspended) {
            bt_hci_begin_input_transition();
        }
        return;
    }
    input_suspend_requested = suspended;

    if (input_transition_state == BT_HCI_INPUT_TRANSITION_SUSPENDING ||
        input_transition_state == BT_HCI_INPUT_TRANSITION_RESUMING) {
        /* Drain the in-flight command set before reversing direction. */
        return;
    }
    if (input_transition_state == BT_HCI_INPUT_TRANSITION_WAIT_CONFIG &&
        input_suspend_requested == input_suspended) {
        input_transition_state = BT_HCI_INPUT_TRANSITION_IDLE;
        input_transition_started_us = 0;
        return;
    }
    bt_hci_begin_input_transition();
}

void bt_hci_service_config(void) {
    if (!bt_config_service_enabled) {
        return;
    }
    bt_hci_service_discovery_scan();

    if (bt_config_ready || bt_config_command_pending ||
        bt_config_dispatching || bt_config_final_dispatching) {
        return;
    }
    const int64_t now_us = esp_timer_get_time();
    if (bt_config_retry_after_us != 0 &&
        now_us < bt_config_retry_after_us) {
        return;
    }
    bt_config_retry_after_us = 0;
    bt_hci_q_conf(0);
}

void bt_hci_service_input_transition(void) {
    if (input_transition_started_us == 0 ||
        (input_transition_state != BT_HCI_INPUT_TRANSITION_WAIT_CONFIG &&
         input_transition_state != BT_HCI_INPUT_TRANSITION_SUSPENDING &&
         input_transition_state != BT_HCI_INPUT_TRANSITION_RESUMING)) {
        return;
    }
    if (esp_timer_get_time() - input_transition_started_us >=
        BT_HCI_INPUT_TRANSITION_TIMEOUT_US) {
        bt_hci_recover_input_transition("transition timeout");
    }
}

bool bt_hci_config_ready(void) {
    return bt_config_ready;
}

bool bt_hci_input_suspend_requested(void) {
    return input_suspend_requested;
}

bool bt_hci_input_suspended(void) {
    return input_suspended;
}

bool bt_hci_input_suspend_transitioning(void) {
    return input_transition_state == BT_HCI_INPUT_TRANSITION_WAIT_CONFIG ||
        input_transition_state == BT_HCI_INPUT_TRANSITION_SUSPENDING ||
        input_transition_state == BT_HCI_INPUT_TRANSITION_RESUMING;
}

static bool bt_hci_track_input_disconnect(uint16_t handle) {
    if (handle == 0) return true;
    for (uint8_t i = 0; i < input_disconnect_count; i++) {
        if (input_disconnect_handles[i] == handle) return true;
    }
    if (input_disconnect_count >= BT_HCI_INPUT_DISCONNECT_DEPTH) {
        bt_hci_recover_input_transition("disconnect tracker full");
        return false;
    }

    input_disconnect_handles[input_disconnect_count++] = handle;
    if (input_suspend_requested && input_suspended &&
        input_transition_state == BT_HCI_INPUT_TRANSITION_IDLE) {
        /*
         * A connection completed after suspension was acknowledged. Revoke
         * that acknowledgement until the unexpected ACL is confirmed gone.
         */
        input_suspended = false;
        input_transition_target = true;
        input_transition_state = BT_HCI_INPUT_TRANSITION_SUSPENDING;
        input_transition_started_us = esp_timer_get_time();
        input_transition_pending_commands = 0;
        input_transition_failed = false;
    }
    return true;
}

static bool bt_hci_complete_input_disconnect(uint16_t handle) {
    for (uint8_t i = 0; i < input_disconnect_count; i++) {
        if (input_disconnect_handles[i] != handle) continue;
        input_disconnect_count--;
        input_disconnect_handles[i] =
            input_disconnect_handles[input_disconnect_count];
        input_disconnect_handles[input_disconnect_count] = 0;
        return true;
    }
    return false;
}

static void bt_hci_recover_input_transition(const char *reason) {
    printf("# BT input transition recovery: %s\n",
        reason != NULL ? reason : "unknown");

    for (uint8_t device_id = 0; device_id < BT_MAX_DEV; device_id++) {
        struct bt_dev *device = NULL;
        if (bt_host_get_dev_from_id(device_id, &device) >= 0 &&
            device != NULL) {
            bt_host_reset_dev(device);
        }
    }
    struct bt_dev *config_device = NULL;
    bt_host_get_dev_conf(&config_device);
    if (config_device != NULL) memset(config_device, 0, sizeof(*config_device));

#ifdef ADAPT_BLUERETRO_BT_OUTPUT_EXPERIMENTAL
    if (output_mode_enabled || adapt_bt_output_enabled()) {
        bt_hci_recover_output_mode();
        return;
    }
    bt_hci_output_scan_state_reset();
#endif

    input_suspend_requested = false;
    input_suspended = false;
    input_transition_target = false;
    input_transition_pending_commands = 0;
    memset(input_transition_command_first, 0,
        sizeof(input_transition_command_first));
    memset(input_transition_command_targets, 0,
        sizeof(input_transition_command_targets));
    memset(input_disconnect_handles, 0, sizeof(input_disconnect_handles));
    input_disconnect_count = 0;
    input_transition_failed = false;
    input_transition_dispatching = false;
    input_transition_state = BT_HCI_INPUT_TRANSITION_IDLE;
    input_transition_started_us = 0;
    inquiry_override = 0;
    inquiry_state = 0;
    bt_nb_inquiry = 0;
    bt_hci_pkt_retry = 0;
    bt_config_state = 0;
    bt_config_expected_opcode = 0;
    bt_config_command_pending = false;
    bt_config_dispatching = false;
    bt_config_ready = false;
    bt_config_retry_after_us = 0;
    bt_config_final_failed = false;
    bt_config_final_dispatching = false;
    discovery_scan_step = BT_HCI_DISCOVERY_SCAN_IDLE;
    discovery_scan_desired_active = false;
    discovery_scan_transition_active = false;
    discovery_scan_command_failed = false;
    discovery_scan_command_ordinal = 0;
    discovery_classic_start_due_us = 0;
    bt_config_final_pending_commands = 0;
    memset(bt_config_final_command_first, 0,
        sizeof(bt_config_final_command_first));
    memset(bt_config_final_command_targets, 0,
        sizeof(bt_config_final_command_targets));
    bt_hci_q_conf(0);
}

#ifdef ADAPT_BLUERETRO_BT_OUTPUT_EXPERIMENTAL
static uint8_t bt_hci_output_desired_scan_mode(void) {
    if (!output_mode_enabled || output_mode_teardown ||
            !adapt_bt_output_enabled() ||
            adapt_bt_output_connection_handle() != 0) {
        return BT_BREDR_SCAN_DISABLED;
    }
    return BT_BREDR_SCAN_INQUIRY | BT_BREDR_SCAN_PAGE;
}

static void bt_hci_output_sync_desired_scan(void) {
    output_scan_desired = bt_hci_output_desired_scan_mode();
    if (!output_scan_in_flight && output_scan_applied != output_scan_desired) {
        (void)bt_hci_write_classic_scan(output_scan_desired);
    }
}

static void bt_hci_output_set_scan_desired(uint8_t scan_mode) {
    output_scan_desired = scan_mode;
    if (output_scan_applied != output_scan_desired && !output_scan_in_flight) {
        (void)bt_hci_write_classic_scan(output_scan_desired);
    }
}
#endif

void bt_hci_prepare_output_mode(void) {
#ifdef ADAPT_BLUERETRO_BT_OUTPUT_EXPERIMENTAL
    bt_host_configure_ble_tx_power();
    input_suspend_requested = false;
    input_suspended = false;
    input_transition_pending_commands = 0;
    memset(input_transition_command_first, 0,
        sizeof(input_transition_command_first));
    memset(input_transition_command_targets, 0,
        sizeof(input_transition_command_targets));
    memset(input_disconnect_handles, 0, sizeof(input_disconnect_handles));
    input_disconnect_count = 0;
    input_transition_started_us = 0;
    input_transition_failed = false;
    input_transition_dispatching = false;
    input_transition_state = BT_HCI_INPUT_TRANSITION_IDLE;
    output_mode_enabled = true;
    output_mode_teardown = false;
    output_reconnect_active = false;
    memset(output_reconnect_addr, 0, sizeof(output_reconnect_addr));
    adapt_bt_output_set_reconnect_active(false);
    inquiry_override = 1;
    inquiry_state = 0;
    output_scan_desired = BT_BREDR_SCAN_DISABLED;
    bt_hci_write_classic_scan(BT_BREDR_SCAN_DISABLED);
    bt_hci_cmd_exit_periodic_inquiry(NULL);
    bt_hci_cmd_le_set_scan_enable(0);
    bt_hci_cmd(BT_HCI_OP_LE_CREATE_CONN_CANCEL, 0);
    bt_hci_cmd_le_set_adv_disable(NULL);
    adapt_bt_output_set_advertising(false);
#endif
}

void bt_hci_set_output_mode(bool enabled) {
#ifdef ADAPT_BLUERETRO_BT_OUTPUT_EXPERIMENTAL
    if (enabled) {
        static const uint8_t kOutputGamepadCod[3] = {0x08, 0x05, 0x00};
        bt_hci_prepare_output_mode();
        bt_hci_cmd_set_event_filter((void *)&clr_evt_filter);
        bt_hci_cmd_write_default_link_policy_val(BT_BREDR_ENABLE_ROLE_SW);
        bt_hci_cmd_write_class_of_device_raw(kOutputGamepadCod);
        bt_hci_cmd_write_local_name_str(adapt_bt_output_device_name());
        bt_hci_cmd_write_ext_inquiry_response(true);
        output_scan_desired = BT_BREDR_SCAN_INQUIRY | BT_BREDR_SCAN_PAGE;
        bt_hci_write_classic_scan(output_scan_desired);
        return;
    }

    const uint16_t handle = adapt_bt_output_connection_handle();
    if (output_mode_teardown && handle != 0) return;
    if (output_reconnect_active) {
        bt_hci_cmd_connect_cancel(output_reconnect_addr);
        output_reconnect_active = false;
        memset(output_reconnect_addr, 0, sizeof(output_reconnect_addr));
        adapt_bt_output_set_reconnect_active(false);
    }
    output_scan_desired = BT_BREDR_SCAN_DISABLED;
    bt_hci_write_classic_scan(BT_BREDR_SCAN_DISABLED);
    bt_hci_cmd_le_set_scan_enable(0);
    bt_hci_cmd_le_set_adv_disable(NULL);
    adapt_bt_output_set_advertising(false);
    if (handle != 0) {
        if (!output_mode_teardown) {
            output_mode_teardown = true;
            bt_hci_cmd_disconnect((void *)&handle,
                                  BT_HCI_ERR_REMOTE_POWER_OFF);
        }
        return;
    }

    // Restore input discovery only after the output ACL is confirmed gone.
    static const uint8_t kInputLaptopCod[3] = {0x0c, 0x01, 0x1c};
    output_mode_teardown = false;
    output_mode_enabled = false;
    bt_hci_cmd_write_ext_inquiry_response(false);
    bt_hci_cmd_write_local_name_str("Nintendo");
    bt_hci_cmd_write_class_of_device_raw(kInputLaptopCod);
    bt_hci_cmd_write_default_link_policy(NULL);
    bt_hci_cmd_set_event_filter((void *)&inquiry_evt_filter);
    bt_hci_cmd_set_event_filter((void *)&conn_evt_filter);
    inquiry_override = 0;
    inquiry_state = 0;
    bt_hci_request_discovery_scan(false);
#else
    (void)enabled;
#endif
}

void bt_hci_service_output_classic(void) {
#ifdef ADAPT_BLUERETRO_BT_OUTPUT_EXPERIMENTAL
    if (!output_mode_enabled || output_mode_teardown ||
            !adapt_bt_output_enabled()) {
        return;
    }

    if (adapt_bt_output_connection_handle() == 0) {
        if (output_reconnect_active && !adapt_bt_output_bonded()) {
            bt_hci_cmd_connect_cancel(output_reconnect_addr);
            output_reconnect_active = false;
            memset(output_reconnect_addr, 0, sizeof(output_reconnect_addr));
            adapt_bt_output_set_reconnect_active(false);
        }
        bt_hci_output_sync_desired_scan();
        uint8_t reconnect_peer[6] = {0};
        if (!output_reconnect_active &&
                adapt_bt_output_take_reconnect_target(reconnect_peer)) {
            memcpy(output_reconnect_addr, reconnect_peer,
                sizeof(output_reconnect_addr));
            if (bt_hci_cmd_connect(output_reconnect_addr, 0x01)) {
                output_reconnect_active = true;
            }
            else {
                memset(output_reconnect_addr, 0, sizeof(output_reconnect_addr));
                adapt_bt_output_set_reconnect_active(false);
            }
        }
        return;
    }

    uint16_t auth_handle = 0;
    if (adapt_bt_output_take_initiate_auth(&auth_handle)) {
        bt_hci_cmd_auth_requested(&auth_handle);
    }
    uint16_t encrypt_handle = 0;
    if (adapt_bt_output_take_initiate_encrypt(&encrypt_handle)) {
        bt_hci_cmd_set_conn_encrypt(&encrypt_handle);
    }
    uint16_t qos_handle = 0;
    if (adapt_bt_output_take_qos_setup(&qos_handle)) {
        bt_hci_cmd_qos_setup(qos_handle, BT_HCI_QOS_BEST_EFFORT, 2500u);
    }
#endif
}

void bt_hci_output_radio_task(void) {
#ifdef ADAPT_BLUERETRO_BT_OUTPUT_EXPERIMENTAL
    const int64_t now_us = esp_timer_get_time();
    enum bt_hci_output_radio_stage stage;
    int64_t command_started_us;

    portENTER_CRITICAL(&output_radio_mux);
    stage = output_radio_stage;
    command_started_us = output_radio_command_started_us;
    portEXIT_CRITICAL(&output_radio_mux);

    if (stage == BT_HCI_OUTPUT_RADIO_RSSI_PENDING &&
            command_started_us != 0 &&
            now_us - command_started_us >=
                BT_OUTPUT_RADIO_COMMAND_TIMEOUT_US) {
        bool quarantined = false;
        portENTER_CRITICAL(&output_radio_mux);
        if (output_radio_stage == stage &&
                output_radio_command_started_us == command_started_us) {
            output_radio_command_started_us = 0;
            quarantined = true;
        }
        portEXIT_CRITICAL(&output_radio_mux);
        if (quarantined) {
            printf("# BT output radio command quarantined after timeout\n");
        }
        return;
    }

    uint16_t handle = 0;
    uint32_t generation = 0;
    if (!adapt_bt_output_radio_query_context(&handle, &generation)) return;

    bool context_changed = false;
    bool context_blocked = false;
    bool issue_rssi = false;
    portENTER_CRITICAL(&output_radio_mux);
    if (handle != output_radio_handle ||
            generation != output_radio_generation) {
        if (output_radio_stage == BT_HCI_OUTPUT_RADIO_RSSI_PENDING) {
            context_blocked = true;
        }
        else {
            output_radio_handle = handle;
            output_radio_generation = generation;
            output_radio_stage = BT_HCI_OUTPUT_RADIO_IDLE;
            output_radio_cycle_started_us = 0;
            output_radio_command_started_us = 0;
            output_radio_last_sample_us = now_us;
            context_changed = true;
        }
    }
    else if (output_radio_stage == BT_HCI_OUTPUT_RADIO_IDLE &&
            (output_radio_last_sample_us == 0 ||
             now_us - output_radio_last_sample_us >=
                 BT_OUTPUT_RADIO_SAMPLE_INTERVAL_US)) {
        output_radio_stage = BT_HCI_OUTPUT_RADIO_RSSI_PENDING;
        output_radio_cycle_started_us = now_us;
        output_radio_command_started_us = now_us;
        issue_rssi = true;
    }
    portEXIT_CRITICAL(&output_radio_mux);

    if (context_changed || context_blocked) return;
    if (issue_rssi) {
        adapt_bt_output_radio_set_pending(
            handle, generation, true, false);
        if (!bt_hci_output_radio_command(BT_HCI_OP_READ_RSSI, handle)) {
            bt_hci_output_radio_fail(
                BT_HCI_OP_READ_RSSI, BT_OUTPUT_RADIO_LOCAL_FAILURE);
        }
    }
#endif
}
void bt_hci_recover_output_mode(void) {
#ifdef ADAPT_BLUERETRO_BT_OUTPUT_EXPERIMENTAL
    printf("# BT output teardown timeout; resetting HCI\n");
    const uint16_t handle = adapt_bt_output_connection_handle();
    if (handle != 0) adapt_bt_output_connection_close(handle);
    adapt_bt_output_set_enabled(false);
    bt_hci_output_scan_state_reset();

    for (uint8_t device_id = 0; device_id < BT_MAX_DEV; device_id++) {
        struct bt_dev *device = NULL;
        if (bt_host_get_dev_from_id(device_id, &device) >= 0 && device != NULL) {
            bt_host_reset_dev(device);
        }
    }
    struct bt_dev *config_device = NULL;
    bt_host_get_dev_conf(&config_device);
    if (config_device != NULL) memset(config_device, 0, sizeof(*config_device));

    output_mode_teardown = false;
    output_mode_enabled = false;
    input_suspend_requested = false;
    input_suspended = false;
    input_transition_pending_commands = 0;
    memset(input_transition_command_first, 0,
        sizeof(input_transition_command_first));
    memset(input_transition_command_targets, 0,
        sizeof(input_transition_command_targets));
    memset(input_disconnect_handles, 0, sizeof(input_disconnect_handles));
    input_disconnect_count = 0;
    input_transition_started_us = 0;
    input_transition_failed = false;
    input_transition_dispatching = false;
    input_transition_state = BT_HCI_INPUT_TRANSITION_IDLE;
    inquiry_override = 0;
    inquiry_state = 0;
    bt_nb_inquiry = 0;
    bt_hci_pkt_retry = 0;
    bt_config_state = 0;
    bt_config_expected_opcode = 0;
    bt_config_command_pending = false;
    bt_config_dispatching = false;
    bt_config_ready = false;
    bt_config_retry_after_us = 0;
    bt_config_final_failed = false;
    bt_config_final_dispatching = false;
    discovery_scan_step = BT_HCI_DISCOVERY_SCAN_IDLE;
    discovery_scan_desired_active = false;
    discovery_scan_transition_active = false;
    discovery_scan_command_failed = false;
    discovery_scan_command_ordinal = 0;
    discovery_classic_start_due_us = 0;
    bt_config_final_pending_commands = 0;
    memset(bt_config_final_command_first, 0,
        sizeof(bt_config_final_command_first));
    memset(bt_config_final_command_targets, 0,
        sizeof(bt_config_final_command_targets));
    memset(local_name, 0, sizeof(local_name));
    memcpy(local_name, "BlueRetro", sizeof("BlueRetro"));
    // HCI Reset tears down the controller-side ACL even when its disconnect
    // completion was lost. The normal configuration chain then restores the
    // BlueRetro controller-host scan/page role from a clean state.
    bt_hci_q_conf(0);
#endif
}

void bt_hci_cancel_input_for_output(struct bt_dev *device) {
#ifdef ADAPT_BLUERETRO_BT_OUTPUT_EXPERIMENTAL
    if (device == NULL) return;
    if (device->acl_handle != 0) {
        bt_hci_cmd_disconnect(&device->acl_handle,
                              BT_HCI_ERR_REMOTE_POWER_OFF);
    }
    else if (!atomic_test_bit(&device->flags, BT_DEV_DEVICE_FOUND)) {
        return;
    }
    else if (atomic_test_bit(&device->flags, BT_DEV_IS_BLE)) {
        bt_hci_cmd(BT_HCI_OP_LE_CREATE_CONN_CANCEL, 0);
    }
    else {
        struct bt_hci_cp_connect_cancel *cancel =
            (struct bt_hci_cp_connect_cancel *)&bt_hci_pkt_tmp.cp;
        memcpy(&cancel->bdaddr, device->remote_bdaddr,
               sizeof(cancel->bdaddr));
        bt_hci_cmd(BT_HCI_OP_CONNECT_CANCEL, sizeof(*cancel));
    }
#else
    (void)device;
#endif
}
void bt_hci_disconnect(struct bt_dev *device) {
    if (atomic_test_bit(&device->flags, BT_DEV_DEVICE_FOUND)) {
        bt_hci_cmd_disconnect(&device->acl_handle, BT_HCI_ERR_REMOTE_POWER_OFF);
    }
}

#ifdef ADAPT_BLUERETRO_BRIDGE
bool bt_hci_try_disconnect_input(uint8_t slot, uint32_t generation,
                                 uint16_t handle) {
    const uint16_t opcode = BT_HCI_OP_DISCONNECT;
    uint8_t packet[] = {
        BT_HOST_TXQ_PAD_DISCONNECT_TAG, slot, 0, 0, 0, 0,
        BT_HCI_H4_TYPE_CMD, (uint8_t)opcode, (uint8_t)(opcode >> 8),
        sizeof(struct bt_hci_cp_disconnect), (uint8_t)handle,
        (uint8_t)(handle >> 8), BT_HCI_ERR_REMOTE_POWER_OFF,
    };
    memcpy(packet + 2, &generation, sizeof(generation));
    return bt_host_txq_try_add(packet, sizeof(packet)) == 0;
}
#endif

void bt_hci_sniff_mode(struct bt_dev *device, uint16_t interval) {
    bt_hci_cmd_sniff_mode((void *)&device->acl_handle, interval);
}

void bt_hci_exit_sniff_mode(struct bt_dev *device) {
    bt_hci_cmd_exit_sniff_mode((void *)&device->acl_handle);
}

void bt_hci_write_link_supervision_timeout(struct bt_dev *device) {
    bt_hci_cmd_write_link_supervision_to((void *)&device->acl_handle);
}

void bt_hci_get_le_local_addr(bt_addr_le_t *le_local) {
    memcpy(le_local->a.val, local_bdaddr, sizeof(le_local->a.val));
    le_local->type = 0x00;
}

int32_t bt_hci_get_random(struct bt_dev *device, bt_hci_le_cb_t cb) {
    struct bt_hci_le_cb le_cb = {
        .device = device,
        .callback = cb,
    };
    UBaseType_t ret = xRingbufferSend(randq_hdl, (void *)&le_cb, sizeof(le_cb), 0);
    if (ret != pdTRUE) {
        printf("# %s randq full!\n", __FUNCTION__);
        return -1;
    }

    bt_hci_cmd_le_rand();
    return 0;
}

int32_t bt_hci_get_encrypt(struct bt_dev *device, bt_hci_le_cb_t cb, const uint8_t *key, uint8_t *plaintext) {
    struct bt_hci_le_cb le_cb = {
        .device = device,
        .callback = cb,
    };
    UBaseType_t ret = xRingbufferSend(encryptq_hdl, (void *)&le_cb, sizeof(le_cb), 0);
    if (ret != pdTRUE) {
        printf("# %s encryptq full!\n", __FUNCTION__);
        return -1;
    }

    /* We hope here that the BT ctrl process encrypt req FIFO */
    bt_hci_cmd_le_encrypt(key, plaintext);
    return 0;
}

void bt_hci_start_encryption(uint16_t handle, uint64_t rand, uint16_t ediv, uint8_t *ltk) {
    bt_hci_cmd_le_start_encryption(handle, rand, ediv, ltk);
}

void bt_hci_add_to_accept_list(bt_addr_le_t *le_bdaddr) {
    bt_hci_cmd_le_add_dev_to_wl(le_bdaddr);
}

void bt_hci_le_conn_update(struct hci_cp_le_conn_update *cp) {
    bt_hci_cmd_le_conn_update(cp);
}

void bt_hci_evt_hdlr(struct bt_hci_pkt *bt_hci_evt_pkt) {
    struct bt_dev *device = NULL;

    switch (bt_hci_evt_pkt->evt_hdr.evt) {
#ifdef ADAPT_BLUERETRO_BT_OUTPUT_EXPERIMENTAL
        case BT_HCI_EVT_NUM_COMPLETED_PACKETS:
        {
            const uint8_t payload_len = bt_hci_evt_pkt->evt_hdr.len;
            if (payload_len < sizeof(uint8_t)) break;
            const uint8_t num_handles = bt_hci_evt_pkt->evt_data[0];
            const size_t pair_size = sizeof(struct bt_hci_handle_count);
            if (num_handles > (payload_len - 1u) / pair_size) break;
            const size_t expected_len =
                1u + (size_t)num_handles * pair_size;
            if (expected_len != payload_len) break;
            const uint8_t *cursor = &bt_hci_evt_pkt->evt_data[1];
            for (uint8_t i = 0; i < num_handles; ++i) {
                uint16_t handle = 0;
                uint16_t completed_packets = 0;
                memcpy(&handle, cursor, sizeof(handle));
                memcpy(&completed_packets, cursor + sizeof(handle),
                    sizeof(completed_packets));
                adapt_bt_output_hci_acl_completed(
                    handle, completed_packets);
                cursor += pair_size;
            }
            break;
        }
#endif
        case BT_HCI_EVT_INQUIRY_COMPLETE:
            printf("# BT_HCI_EVT_INQUIRY_COMPLETE\n");
            bt_nb_inquiry++;
            if (bt_host_get_active_dev(&device) > -1 && bt_nb_inquiry > BT_INQUIRY_MAX) {
                bt_hci_stop_inquiry();
            }
            break;
        case BT_HCI_EVT_INQUIRY_RESULT:
        case BT_HCI_EVT_INQUIRY_RESULT_WITH_RSSI:
        case BT_HCI_EVT_EXTENDED_INQUIRY_RESULT:
        {
            if (input_suspend_requested || input_suspended) break;
#ifdef ADAPT_BLUERETRO_BT_OUTPUT_EXPERIMENTAL
            if (output_mode_enabled) break;
#endif
            struct bt_hci_evt_inquiry_result *inquiry_result = (struct bt_hci_evt_inquiry_result *)bt_hci_evt_pkt->evt_data;
            const uint8_t *candidate_cod =
                bt_hci_inquiry_first_cod(bt_hci_evt_pkt);
            const bool explicit_named_controller = inquiry_state != 0 &&
                (bt_hci_inquiry_eir_contains_text(
                     bt_hci_evt_pkt, "8BitDo", 6u) ||
                 bt_hci_inquiry_eir_contains_text(
                     bt_hci_evt_pkt, "Pro Controller", 14u));
            printf("# BT_HCI_EVT_INQUIRY_RESULT\n");
            printf("# Number of responce: %d\n", inquiry_result->num_reports);
            if (!bt_hci_cod_is_game_controller(candidate_cod) &&
                    !explicit_named_controller) {
                if (candidate_cod) {
                    const uint8_t *candidate_addr = bt_hci_evt_pkt->evt_data + 1;
                    printf("# Skip classic evt=%02X addr=%02X:%02X:%02X:%02X:%02X:%02X COD=%02X:%02X:%02X\n",
                        bt_hci_evt_pkt->evt_hdr.evt,
                        candidate_addr[5], candidate_addr[4], candidate_addr[3],
                        candidate_addr[2], candidate_addr[1], candidate_addr[0],
                        candidate_cod[2], candidate_cod[1], candidate_cod[0]);
                }
                else {
                    printf("# Skip malformed inquiry result\n");
                }
                break;
            }
            if (explicit_named_controller) {
                printf("# Admit explicit named Classic controller\n");
            }
            for (uint8_t i = 1; i <= inquiry_result->num_reports; i++) {
                bt_host_get_dev_from_bdaddr((uint8_t *)inquiry_result + 1, &device);
                if (device == NULL) {
                    (void)bt_host_get_new_dev(&device);
                    if (device) {
                        bt_hci_init_classic_device(device, (uint8_t *)inquiry_result + 1);
                        bt_hci_cmd_connect(device->remote_bdaddr, 0x00); /* R0 */
                        printf("Inquiry dev: %ld type: %ld bdaddr: %02X:%02X:%02X:%02X:%02X:%02X\n", device->ids.id, device->ids.type,
                            device->remote_bdaddr[5], device->remote_bdaddr[4], device->remote_bdaddr[3],
                            device->remote_bdaddr[2], device->remote_bdaddr[1], device->remote_bdaddr[0]);
                        bt_mon_log(true, "Inquiry dev: %ld type: %ld bdaddr: %02X:%02X:%02X:%02X:%02X:%02X\n", device->ids.id, device->ids.type,
                            device->remote_bdaddr[5], device->remote_bdaddr[4], device->remote_bdaddr[3],
                            device->remote_bdaddr[2], device->remote_bdaddr[1], device->remote_bdaddr[0]);
                    }
                }
                break; /* Only support one result for now */
            }
            break;
        }
        case BT_HCI_EVT_CONN_COMPLETE:
        {
            struct bt_hci_evt_conn_complete *conn_complete = (struct bt_hci_evt_conn_complete *)bt_hci_evt_pkt->evt_data;
            printf("# BT_HCI_EVT_CONN_COMPLETE\n");
            const bool bonded = bt_hci_take_bonded_connect(conn_complete->bdaddr.val);
            bt_host_get_dev_from_bdaddr(conn_complete->bdaddr.val, &device);
            if (input_suspend_requested || input_suspended) {
                if (!conn_complete->status) {
                    const uint16_t unexpectedHandle =
                        conn_complete->handle;
                    bt_hci_cmd_disconnect(
                        (void *)&unexpectedHandle,
                        BT_HCI_ERR_LOCALHOST_TERM_CONN);
                }
                if (device) bt_host_reset_dev(device);
                break;
            }
#ifdef ADAPT_BLUERETRO_BT_OUTPUT_EXPERIMENTAL
            if (output_mode_enabled) {
                if (device) bt_host_reset_dev(device);
                bool was_reconnect = false;
                if (output_reconnect_active &&
                        memcmp(conn_complete->bdaddr.val, output_reconnect_addr,
                            sizeof(output_reconnect_addr)) == 0) {
                    was_reconnect = true;
                    output_reconnect_active = false;
                    memset(output_reconnect_addr, 0,
                        sizeof(output_reconnect_addr));
                    adapt_bt_output_set_reconnect_active(false);
                }
                bt_host_get_dev_conf(&device);
                if (conn_complete->status == BT_HCI_ERR_SUCCESS &&
                        conn_complete->link_type == 0x01 &&
                        !output_mode_teardown &&
                        adapt_bt_output_enabled() &&
                        adapt_bt_output_connection_handle() == 0 &&
                        device != NULL &&
                        adapt_bt_output_can_accept_peer(
                            conn_complete->bdaddr.val)) {
                    uint16_t handle = conn_complete->handle;
                    memset(device, 0, sizeof(*device));
                    memcpy(device->remote_bdaddr, conn_complete->bdaddr.val,
                        sizeof(device->remote_bdaddr));
                    bt_hci_output_set_scan_desired(BT_BREDR_SCAN_DISABLED);
                    adapt_bt_output_set_advertising(false);
                    adapt_bt_output_connection_open(
                        device, handle, conn_complete->bdaddr.val,
                        1, 0, 3200);
                    adapt_bt_output_note_initiated_connection(was_reconnect);
                    if (conn_complete->encr_enabled) {
                        adapt_bt_output_set_encrypted(handle, true);
                    }
                    bt_hci_cmd_write_link_policy_val(
                        handle, BT_BREDR_ENABLE_ROLE_SW);
                }
                else {
                    if (conn_complete->status == BT_HCI_ERR_SUCCESS) {
                        const uint16_t unexpectedHandle = conn_complete->handle;
                        bt_hci_cmd_disconnect(
                            (void *)&unexpectedHandle,
                            BT_HCI_ERR_LOCALHOST_TERM_CONN);
                    }
                    bt_hci_output_sync_desired_scan();
                }
                break;
            }
#endif
            if (bonded && !conn_complete->status && device == NULL) {
                if (bt_host_get_new_dev(&device) >= 0) {
                    bt_hci_init_classic_device(device, conn_complete->bdaddr.val);
                    atomic_set_bit(&device->flags, BT_DEV_SAVED_RECONNECT);
                }
            }
            if (device) {
                if (conn_complete->status) {
                    device->pkt_retry++;
                    printf("# dev: %ld error: 0x%02X\n", device->ids.id, conn_complete->status);
                    if (!atomic_test_bit(&device->flags, BT_DEV_PAGE) && device->pkt_retry < BT_MAX_RETRY) {
                        bt_hci_cmd_connect(device->remote_bdaddr, 0x00); /* R0 */
                    }
                    else {
                        bt_host_reset_dev(device);
                        if (config.global_cfg.inquiry_mode == INQ_AUTO && bt_host_get_active_dev(&device) == BT_NONE) {
                            bt_hci_start_inquiry();
                        }
                    }
                }
                else {
                    bt_nb_inquiry = BT_INQUIRY_MAX;
                    device->acl_handle = conn_complete->handle;
                    device->pkt_retry = 0;
                    printf("dev: %ld acl_handle: 0x%04X\n", device->ids.id, device->acl_handle);
                    bt_mon_log(true, "dev: %ld acl_handle: 0x%04X\n", device->ids.id, device->acl_handle);
                    bt_hci_cmd_le_set_adv_disable(NULL);
                    bt_hci_cmd_remote_name_request(device->remote_bdaddr);
                }
            }
            else if (bonded && conn_complete->status) {
                printf("# Saved Classic reconnect failed: 0x%02X\n", conn_complete->status);
            }
            else {
                if (!conn_complete->status) {
                    uint16_t handle = conn_complete->handle;
                    bt_hci_cmd_disconnect(&handle, BT_HCI_ERR_LOCALHOST_TERM_CONN);
                }
                printf("# dev NULL!\n");
            }
            break;
        }
        case BT_HCI_EVT_CONN_REQUEST:
        {
            struct bt_hci_evt_conn_request *conn_request = (struct bt_hci_evt_conn_request *)bt_hci_evt_pkt->evt_data;
            printf("# BT_HCI_EVT_CONN_REQUEST\n");
            if (input_suspend_requested || input_suspended) {
                bt_hci_cmd_reject_conn_req(
                    conn_request->bdaddr.val,
                    BT_HCI_ERR_BD_ADDR_UNACCEPTABLE);
                break;
            }
#ifdef ADAPT_BLUERETRO_BT_OUTPUT_EXPERIMENTAL
            if (output_mode_enabled) {
                if (!output_mode_teardown &&
                        conn_request->link_type == 0x01 &&
                        adapt_bt_output_enabled() &&
                        adapt_bt_output_connection_handle() == 0 &&
                        adapt_bt_output_can_accept_peer(
                            conn_request->bdaddr.val)) {
                    bt_hci_cmd_accept_conn_req_with_role(
                        conn_request->bdaddr.val, BT_HCI_ROLE_SLAVE);
                }
                else {
                    bt_hci_cmd_reject_conn_req(
                        conn_request->bdaddr.val,
                        BT_HCI_ERR_BD_ADDR_UNACCEPTABLE);
                }
                break;
            }
#endif
            bt_host_get_dev_from_bdaddr(conn_request->bdaddr.val, &device);
            if (device == NULL) {
                (void)bt_host_get_new_dev(&device);
                if (device) {
                    bt_hci_init_classic_device(device, conn_request->bdaddr.val);
                    atomic_set_bit(&device->flags, BT_DEV_PAGE);
                    bt_hci_cmd_accept_conn_req(device->remote_bdaddr);
                    printf("Page dev: %ld type: %ld bdaddr: %02X:%02X:%02X:%02X:%02X:%02X\n", device->ids.id, device->ids.type,
                        device->remote_bdaddr[5], device->remote_bdaddr[4], device->remote_bdaddr[3],
                        device->remote_bdaddr[2], device->remote_bdaddr[1], device->remote_bdaddr[0]);
                    bt_mon_log(true, "Page dev: %ld type: %ld bdaddr: %02X:%02X:%02X:%02X:%02X:%02X\n", device->ids.id, device->ids.type,
                        device->remote_bdaddr[5], device->remote_bdaddr[4], device->remote_bdaddr[3],
                        device->remote_bdaddr[2], device->remote_bdaddr[1], device->remote_bdaddr[0]);
                }
            }
            break;
        }
        case BT_HCI_EVT_DISCONN_COMPLETE:
        {
            struct bt_hci_evt_disconn_complete *disconn_complete = (struct bt_hci_evt_disconn_complete *)bt_hci_evt_pkt->evt_data;
            printf("# BT_HCI_EVT_DISCONN_COMPLETE\n");
            const bool inputDisconnect =
                bt_hci_complete_input_disconnect(disconn_complete->handle);
            if (inputDisconnect &&
                disconn_complete->status != BT_HCI_ERR_SUCCESS) {
                bt_hci_recover_input_transition(
                    "disconnect completion failed");
                break;
            }
            bt_host_get_dev_from_handle(disconn_complete->handle, &device);
            if (device) {
                printf("# DISCONN from dev: %ld\n", device->ids.id);
                bt_host_reset_dev(device);
                if (bt_host_get_active_dev(&device) == BT_NONE) {
                    if (!input_suspend_requested && !input_suspended)
                    {
#ifdef ADAPT_BLUERETRO_BT_OUTPUT_EXPERIMENTAL
                    if (!output_mode_enabled)
#endif
                    {
                        if (config.global_cfg.inquiry_mode == INQ_AUTO) {
                            bt_hci_start_inquiry();
                        }
                        bt_hci_cmd_le_set_adv_enable(NULL);
                    }
                    }
                }
            }
            else {
                bt_host_get_dev_conf(&device);
                if (device && disconn_complete->handle == device->acl_handle) {
#ifdef ADAPT_BLUERETRO_BT_OUTPUT_EXPERIMENTAL
                    if (adapt_bt_output_enabled()) {
                        adapt_bt_output_connection_event(
                            disconn_complete->handle,
                            disconn_complete->status,
                            disconn_complete->reason);
                        if (disconn_complete->status ==
                                BT_HCI_ERR_SUCCESS) {
                            memset(device, 0, sizeof(*device));
                            if (output_mode_teardown) {
                                bt_hci_set_output_mode(false);
                            } else {
                                bt_hci_output_sync_desired_scan();
                            }
                        }
                        break;
                    }
#endif
                    printf("# DISCONN from BLE config interface\n");
                    if (atomic_test_bit(&device->flags, BT_DEV_DEVICE_FOUND)) {
                        memset(device, 0, sizeof(*device));
                        if (bt_host_get_active_dev(&device) == BT_NONE) {
                            if (!input_suspend_requested && !input_suspended)
                            {
#ifdef ADAPT_BLUERETRO_BT_OUTPUT_EXPERIMENTAL
                            if (!output_mode_enabled)
#endif
                            {
                                bt_hci_cmd_le_set_adv_enable(NULL);
                            }
                            }
                        }
                    }
                }
                else {
                    printf("# DISCONN for non existing device handle: %04X\n", disconn_complete->handle);
                }
            }
            if (input_transition_state ==
                    BT_HCI_INPUT_TRANSITION_SUSPENDING &&
                input_transition_pending_commands == 0) {
                bt_hci_finish_input_transition();
            }
            break;
        }
        case BT_HCI_EVT_AUTH_COMPLETE:
        {
            struct bt_hci_evt_auth_complete *auth_complete = (struct bt_hci_evt_auth_complete *)bt_hci_evt_pkt->evt_data;
            printf("# BT_HCI_EVT_AUTH_COMPLETE\n");
            bt_host_get_dev_from_handle(auth_complete->handle, &device);
            if (device) {
                if (auth_complete->status) {
                    printf("# dev: %ld error: 0x%02X\n", device->ids.id, auth_complete->status);
                }
                else {
                    printf("# dev: %ld Pairing done\n", device->ids.id);
                    if (!atomic_test_bit(&device->flags, BT_DEV_PAGE)) {
                        if (atomic_test_bit(&device->flags, BT_DEV_ENCRYPTION)) {
                            bt_hci_cmd_set_conn_encrypt(&device->acl_handle);
                        }
                        bt_l2cap_cmd_hid_ctrl_conn_req(device);
                    }
                }
            }
            else {
#ifdef ADAPT_BLUERETRO_BT_OUTPUT_EXPERIMENTAL
                if (adapt_bt_output_enabled() &&
                        auth_complete->handle ==
                            adapt_bt_output_connection_handle()) {
                    adapt_bt_output_auth_complete(
                        auth_complete->handle, auth_complete->status);
                    break;
                }
#endif
                printf("# dev NULL!\n");
            }
            break;
        }
        case BT_HCI_EVT_REMOTE_NAME_REQ_COMPLETE:
        {
            struct bt_hci_evt_remote_name_req_complete *remote_name_req_complete = (struct bt_hci_evt_remote_name_req_complete *)bt_hci_evt_pkt->evt_data;
            printf("# BT_HCI_EVT_REMOTE_NAME_REQ_COMPLETE:\n");
            bt_host_get_dev_from_bdaddr(remote_name_req_complete->bdaddr.val, &device);
            if (device) {
                if (remote_name_req_complete->status) {
                    device->pkt_retry++;
                    printf("# dev: %ld error: 0x%02X\n", device->ids.id, remote_name_req_complete->status);
                    if (device->pkt_retry < BT_MAX_RETRY) {
                        bt_hci_cmd_remote_name_request(device->remote_bdaddr);
                    }
                    else {
                        bt_host_reset_dev(device);
                        if (config.global_cfg.inquiry_mode == INQ_AUTO && bt_host_get_active_dev(&device) == BT_NONE) {
                            bt_hci_start_inquiry();
                        }
                    }
                }
                else {
                    bt_hid_set_type_flags_from_name(device, (char *)remote_name_req_complete->name);
                    bt_hci_stop_inquiry();
                    if (device->ids.type == BT_HID_GENERIC || device->ids.type == BT_SW) {
                        bt_hci_cmd_read_remote_features(&device->acl_handle);
                    }
                    if (device->ids.type == BT_PS3 || device->ids.subtype == BT_WIIU_PRO) {
                        struct bt_hci_cp_switch_role switch_role = {
                            .role = 0x01,
                        };
                        memcpy((void *)&switch_role.bdaddr, remote_name_req_complete->bdaddr.val, sizeof(remote_name_req_complete->bdaddr.val));
                        bt_hci_cmd_switch_role(&switch_role);
                    }
                    if (!atomic_test_bit(&device->flags, BT_DEV_PAGE)) {
                        if (device->ids.type == BT_PS) {
                            bt_host_q_wait_pkt(20);
                        }
                        bt_hci_cmd_auth_requested(&device->acl_handle);
                    }
                    printf("dev: %ld type: %ld:%ld %s\n", device->ids.id, device->ids.type, device->ids.subtype, remote_name_req_complete->name);
                    bt_mon_log(true, "dev: %ld type: %ld:%ld %s\n", device->ids.id, device->ids.type, device->ids.subtype, remote_name_req_complete->name);
                }
            }
            else {
                printf("# dev NULL!\n");
            }
            break;
        }
        case BT_HCI_EVT_ENCRYPT_CHANGE:
        {
            struct bt_hci_evt_encrypt_change *encrypt_change = (struct bt_hci_evt_encrypt_change *)bt_hci_evt_pkt->evt_data;
            printf("# BT_HCI_EVT_ENCRYPT_CHANGE\n");
            bt_host_get_dev_from_handle(encrypt_change->handle, &device);
            if (device) {
                if (encrypt_change->status) {
                    printf("# dev: %ld error: 0x%02X\n", device->ids.id, encrypt_change->status);
                    if (atomic_test_bit(&device->flags, BT_DEV_IS_BLE)) {
                        bt_host_clear_le_ltk(&device->le_remote_bdaddr);
                        bt_hci_cmd_disconnect(&device->acl_handle, BT_HCI_ERR_AUTHENTICATION_FAIL);
                    }
                }
                else if (!atomic_test_bit(&device->flags, BT_DEV_DEVICE_FOUND)) {
        return;
    }
    else if (atomic_test_bit(&device->flags, BT_DEV_IS_BLE)) {
                    bt_att_hid_init(device);
                }
            }
            else {
#ifdef ADAPT_BLUERETRO_BT_OUTPUT_EXPERIMENTAL
                if (adapt_bt_output_enabled() &&
                    encrypt_change->handle ==
                        adapt_bt_output_connection_handle()) {
                    const bool encryption_ok =
                        encrypt_change->status == 0 &&
                        encrypt_change->encrypt != 0;
                    adapt_bt_output_set_encrypted(
                        encrypt_change->handle, encryption_ok);
                    break;
                }
#endif
                printf("# dev NULL!\n");
            }
            break;
        }
        case BT_HCI_EVT_REMOTE_FEATURES:
        {
            struct bt_hci_evt_remote_features *remote_features = (struct bt_hci_evt_remote_features *)bt_hci_evt_pkt->evt_data;
            printf("# BT_HCI_EVT_REMOTE_FEATURES\n");
            bt_host_get_dev_from_handle(remote_features->handle, &device);
            if (device) {
                if (remote_features->status) {
                    printf("# dev: %ld error: 0x%02X\n", device->ids.id, remote_features->status);
                }
                else {
                    if (remote_features->features[7] & 0x80) {
                        bt_hci_cmd_read_remote_ext_features(&device->acl_handle);
                    }
                    if (remote_features->features[0] & 0x04) {
                        atomic_set_bit(&device->flags, BT_DEV_ENCRYPTION);
                    }
                }
                bt_l2cap_cmd_ext_feat_mask_req(device);
            }
            else {
                printf("# dev NULL!\n");
            }
            break;
        }
        case BT_HCI_EVT_REMOTE_VERSION_INFO:
        {
            struct bt_hci_evt_remote_version_info *remote_version_info = (struct bt_hci_evt_remote_version_info *)bt_hci_evt_pkt->evt_data;
            printf("# BT_HCI_EVT_REMOTE_VERSION_INFO\n");
            bt_host_get_dev_from_handle(remote_version_info->handle, &device);
            if (device) {
                if (remote_version_info->status) {
                    printf("# dev: %ld error: 0x%02X\n", device->ids.id, remote_version_info->status);
                }
            }
            else {
                printf("# dev NULL!\n");
            }
            break;
        }
        case BT_HCI_EVT_CMD_COMPLETE:
        {
            if (bt_hci_evt_pkt->evt_hdr.len <
                    sizeof(struct bt_hci_evt_cmd_complete) + sizeof(uint8_t)) {
                break;
            }
            struct bt_hci_evt_cmd_complete *cmd_complete = (struct bt_hci_evt_cmd_complete *)bt_hci_evt_pkt->evt_data;
            uint8_t status = bt_hci_evt_pkt->evt_data[sizeof(*cmd_complete)];
#ifdef ADAPT_BLUERETRO_BT_OUTPUT_EXPERIMENTAL
            if (cmd_complete->opcode == BT_HCI_OP_READ_RSSI) {
                const size_t required_length = sizeof(*cmd_complete) +
                    sizeof(struct bt_hci_rp_read_rssi);
                if (bt_hci_evt_pkt->evt_hdr.len >= required_length) {
                    const struct bt_hci_rp_read_rssi *response =
                        (const struct bt_hci_rp_read_rssi *)
                        &bt_hci_evt_pkt->evt_data[sizeof(*cmd_complete)];
                    bt_hci_output_radio_rssi_complete(
                        response->handle, response->status, response->rssi);
                }
                else {
                    bt_hci_output_radio_fail(
                        cmd_complete->opcode, BT_OUTPUT_RADIO_LOCAL_FAILURE);
                }
            }
#endif
            const bool config_completion =
                !bt_config_ready && bt_config_command_pending &&
                cmd_complete->opcode == bt_config_expected_opcode;
            if (config_completion) {
                bt_config_command_pending = false;
            }
            bt_hci_tracked_command_complete(
                cmd_complete->opcode, status);
#ifdef ADAPT_BLUERETRO_BT_OUTPUT_EXPERIMENTAL
            if (cmd_complete->opcode == BT_HCI_OP_WRITE_SCAN_ENABLE) {
                uint8_t requested_scan = BT_BREDR_SCAN_DISABLED;
                if (bt_hci_output_scan_pop(&requested_scan)) {
                    if (status == BT_HCI_ERR_SUCCESS) {
                        output_scan_applied = requested_scan;
                    }
                    if (output_mode_enabled && adapt_bt_output_enabled()) {
                        const bool scan_ready =
                            !output_mode_teardown &&
                            adapt_bt_output_connection_handle() == 0 &&
                            output_scan_applied != BT_BREDR_SCAN_DISABLED;
                        adapt_bt_output_set_advertising(scan_ready);
                        if (!output_mode_teardown &&
                                !output_scan_in_flight &&
                                output_scan_applied != output_scan_desired) {
                            (void)bt_hci_write_classic_scan(output_scan_desired);
                        }
                    }
                    else {
                        adapt_bt_output_set_advertising(false);
                    }
                }
            }
#endif
            printf("# BT_HCI_EVT_CMD_COMPLETE\n");
            if (status != BT_HCI_ERR_SUCCESS && status != BT_HCI_ERR_UNKNOWN_CMD) {
                printf("# opcode: 0x%04X error: 0x%02X retry: %ld\n", cmd_complete->opcode, status, bt_hci_pkt_retry);
                if (config_completion) {
                    bt_hci_pkt_retry++;
                    if (bt_hci_pkt_retry > BT_MAX_RETRY) {
                        bt_hci_pkt_retry = 0;
                        bt_hci_init();
                    }
                    else {
                        bt_hci_q_conf(0);
                    }
                }
            }
            else {
                switch (cmd_complete->opcode) {
                    case BT_HCI_OP_READ_BUFFER_SIZE:
                    {
                        if (!config_completion) break;
                        const size_t required_length =
                            sizeof(*cmd_complete) +
                            sizeof(struct bt_hci_rp_read_buffer_size);
                        if (status == BT_HCI_ERR_SUCCESS &&
                                bt_hci_evt_pkt->evt_hdr.len >= required_length) {
                            const struct bt_hci_rp_read_buffer_size *buffer_size =
                                (const struct bt_hci_rp_read_buffer_size *)
                                &bt_hci_evt_pkt->evt_data[sizeof(*cmd_complete)];
#ifdef ADAPT_BLUERETRO_BT_OUTPUT_EXPERIMENTAL
                            if (buffer_size->acl_max_num != 0) {
                                output_shared_acl_capacity =
                                    buffer_size->acl_max_num;
                                bt_hci_update_output_acl_capacity();
                            }
#endif
                        }
                        bt_hci_pkt_retry = 0;
                        bt_hci_q_conf(1);
                        break;
                    }
                    case BT_HCI_OP_LE_READ_BUFFER_SIZE:
                    {
                        if (!config_completion) break;
                        const size_t required_length =
                            sizeof(*cmd_complete) +
                            sizeof(struct bt_hci_rp_le_read_buffer_size);
                        if (status == BT_HCI_ERR_SUCCESS &&
                                bt_hci_evt_pkt->evt_hdr.len >= required_length) {
                            const struct bt_hci_rp_le_read_buffer_size *
                                le_buffer_size =
                                    (const struct bt_hci_rp_le_read_buffer_size *)
                                    &bt_hci_evt_pkt->evt_data[
                                        sizeof(*cmd_complete)];
                            if (le_buffer_size->le_max_len >
                                    sizeof(struct bt_l2cap_hdr)) {
                                bt_att_set_le_max_mtu(
                                    le_buffer_size->le_max_len -
                                    sizeof(struct bt_l2cap_hdr));
                            }
                        }
                        bt_hci_pkt_retry = 0;
                        bt_hci_q_conf(1);
                        break;
                    }
                    case BT_HCI_OP_LE_READ_WL_SIZE:
                    {
                        if (!config_completion) break;
                        //struct bt_hci_rp_le_read_wl_size *le_read_wl_size = (struct bt_hci_rp_le_read_wl_size *)&bt_hci_evt_pkt->evt_data[sizeof(*cmd_complete)];
                        //TODO use value
                        bt_hci_pkt_retry = 0;
                        bt_hci_q_conf(1);
                        break;
                    }
                    case BT_HCI_OP_LE_ADD_DEV_TO_WL:
                    {
                        if (!config_completion) break;
                        bt_addr_le_t le_bdaddr;
                        if (bt_host_get_next_accept_le_bdaddr(&le_bdaddr) == 0) {
                            bt_config_command_pending = true;
                            bt_config_expected_opcode =
                                BT_HCI_OP_LE_ADD_DEV_TO_WL;
                            bt_hci_cmd_le_add_dev_to_wl(&le_bdaddr);
                        }
                        else {
                            bt_hci_pkt_retry = 0;
                            bt_hci_q_conf(1);
                        }
                        break;
                    }
                    case BT_HCI_OP_READ_BD_ADDR:
                    {
                        if (!config_completion) break;
                        struct bt_hci_rp_read_bd_addr *read_bd_addr = (struct bt_hci_rp_read_bd_addr *)&bt_hci_evt_pkt->evt_data[sizeof(*cmd_complete)];
                        memcpy((void *)local_bdaddr, (void *)&read_bd_addr->bdaddr, sizeof(local_bdaddr));
                        bt_hci_set_device_name();
                        printf("local_bdaddr: %02X:%02X:%02X:%02X:%02X:%02X\n",
                            local_bdaddr[5], local_bdaddr[4], local_bdaddr[3],
                            local_bdaddr[2], local_bdaddr[1], local_bdaddr[0]);
                        bt_mon_log(true, "local_bdaddr: %02X:%02X:%02X:%02X:%02X:%02X\n",
                            local_bdaddr[5], local_bdaddr[4], local_bdaddr[3],
                            local_bdaddr[2], local_bdaddr[1], local_bdaddr[0]);
                        bt_hci_pkt_retry = 0;
                        bt_hci_q_conf(1);
                        break;
                    }
                    case BT_HCI_OP_RESET:
#ifdef ADAPT_BLUERETRO_BT_OUTPUT_EXPERIMENTAL
                        bt_hci_output_radio_reset();
                        bt_hci_output_scan_state_reset();
                        if (status == BT_HCI_ERR_SUCCESS) {
                            adapt_bt_output_hci_reset_epoch();
                        }
#endif
                        if (config_completion) {
                            bt_hci_reset_tracked_command_epoch();
                            bt_hci_pkt_retry = 0;
                            bt_hci_q_conf(1);
                        }
                        break;
                    case BT_HCI_OP_READ_LOCAL_FEATURES:
                    case BT_HCI_OP_READ_LOCAL_VERSION_INFO:
                    case BT_HCI_OP_READ_CLASS_OF_DEVICE:
                    case BT_HCI_OP_READ_LOCAL_NAME:
                    case BT_HCI_OP_READ_VOICE_SETTING:
                    case BT_HCI_OP_READ_NUM_SUPPORTED_IAC:
                    case BT_HCI_OP_READ_CURRENT_IAC_LAP:
                    case BT_HCI_OP_SET_EVENT_FILTER:
                    case BT_HCI_OP_WRITE_CONN_ACCEPT_TIMEOUT:
                    case BT_HCI_OP_READ_SUPPORTED_COMMANDS:
                    case BT_HCI_OP_WRITE_SSP_MODE:
                    case BT_HCI_OP_WRITE_INQUIRY_MODE:
                    case BT_HCI_OP_READ_INQUIRY_RSP_TX_PWR_LVL:
                    case BT_HCI_OP_READ_LOCAL_EXT_FEATURES:
                    case BT_HCI_OP_READ_STORED_LINK_KEY:
                    case BT_HCI_OP_READ_PAGE_SCAN_ACTIVITY:
                    case BT_HCI_OP_READ_PAGE_SCAN_TYPE:
                    case BT_HCI_OP_LE_WRITE_LE_HOST_SUPP:
                    case BT_HCI_OP_LE_CLEAR_WL:
                    case BT_HCI_OP_DELETE_STORED_LINK_KEY:
                    case BT_HCI_OP_WRITE_CLASS_OF_DEVICE:
                    case BT_HCI_OP_WRITE_LOCAL_NAME:
                    case BT_HCI_OP_WRITE_AUTH_ENABLE:
                    case BT_HCI_OP_SET_EVENT_MASK:
                    case BT_HCI_OP_LE_SET_EVENT_MASK:
                    case BT_HCI_OP_WRITE_PAGE_SCAN_ACTIVITY:
                    case BT_HCI_OP_WRITE_INQUIRY_SCAN_ACTIVITY:
                    case BT_HCI_OP_WRITE_PAGE_SCAN_TYPE:
                    case BT_HCI_OP_WRITE_PAGE_TIMEOUT:
                    case BT_HCI_OP_WRITE_HOLD_MODE_ACT:
                    case BT_HCI_OP_WRITE_SCAN_ENABLE:
                    case BT_HCI_OP_WRITE_DEFAULT_LINK_POLICY:
                    case BT_HCI_OP_LE_SET_SCAN_PARAM:
                    case BT_HCI_OP_LE_SET_SCAN_ENABLE:
                    case BT_HCI_OP_LE_SET_ADV_PARAM:
                    case BT_HCI_OP_LE_SET_ADV_DATA:
                    case BT_HCI_OP_LE_SET_SCAN_RSP_DATA:
                    case BT_HCI_OP_LE_SET_ADV_ENABLE:
                        if (config_completion) {
                            bt_hci_pkt_retry = 0;
                            bt_hci_q_conf(1);
                        }
                        break;
                    case BT_HCI_OP_LE_RAND:
                    {
                        struct bt_hci_rp_le_rand *le_rand =
                            (struct bt_hci_rp_le_rand *)&bt_hci_evt_pkt->evt_data[sizeof(*cmd_complete)];
                        bt_hci_le_cb_t callback = NULL;
                        bt_hci_get_random_context(&device, &callback);
                        if (callback) {
                            callback(device, le_rand->rand, sizeof(le_rand->rand));
                        }
                        break;
                    }
                    case BT_HCI_OP_LE_ENCRYPT:
                    {
                        struct bt_hci_rp_le_encrypt *le_encrypt =
                            (struct bt_hci_rp_le_encrypt *)&bt_hci_evt_pkt->evt_data[sizeof(*cmd_complete)];
                        bt_hci_le_cb_t callback = NULL;
                        bt_hci_get_encrypt_context(&device, &callback);
                        if (callback) {
                            callback(device, le_encrypt->enc_data, sizeof(le_encrypt->enc_data));
                        }
                        break;
                    }
                }
            }
            break;
        }
        case BT_HCI_EVT_CMD_STATUS:
        {
            if (bt_hci_evt_pkt->evt_hdr.len <
                    sizeof(struct bt_hci_evt_cmd_status)) {
                break;
            }
            struct bt_hci_evt_cmd_status *cmd_status = (struct bt_hci_evt_cmd_status *)bt_hci_evt_pkt->evt_data;
            printf("# BT_HCI_EVT_CMD_STATUS\n");
            bt_hci_tracked_command_complete(
                cmd_status->opcode, cmd_status->status);
            if (cmd_status->status) {
#ifdef ADAPT_BLUERETRO_BT_OUTPUT_EXPERIMENTAL
                if (cmd_status->opcode == BT_HCI_OP_READ_RSSI) {
                    bt_hci_output_radio_fail(
                        cmd_status->opcode, cmd_status->status);
                }
                else if (output_mode_enabled) {
                    if (cmd_status->opcode == BT_HCI_OP_CONNECT &&
                            output_reconnect_active) {
                        output_reconnect_active = false;
                        memset(output_reconnect_addr, 0,
                            sizeof(output_reconnect_addr));
                        adapt_bt_output_set_reconnect_active(false);
                    }
                    else if (cmd_status->opcode == BT_HCI_OP_AUTH_REQUESTED) {
                        const uint16_t handle =
                            adapt_bt_output_connection_handle();
                        if (handle != 0) {
                            adapt_bt_output_auth_complete(
                                handle, cmd_status->status);
                        }
                    }
                }
#endif
                printf("# opcode: 0x%04X error: 0x%02X\n", cmd_status->opcode, cmd_status->status);
            }
            break;
        }
        case BT_HCI_EVT_ROLE_CHANGE:
        {
            struct bt_hci_evt_role_change *role_change = (struct bt_hci_evt_role_change *)bt_hci_evt_pkt->evt_data;
            printf("# BT_HCI_EVT_ROLE_CHANGE\n");
            bt_host_get_dev_from_bdaddr(role_change->bdaddr.val, &device);
            if (device) {
                if (role_change->status) {
                    atomic_set_bit(&device->flags, BT_DEV_ROLE_SW_FAIL);
                }
                else {
                    atomic_clear_bit(&device->flags, BT_DEV_ROLE_SW_FAIL);
                }
            }
            else {
                printf("# dev NULL!\n");
            }
            break;
        }
        case BT_HCI_EVT_MODE_CHANGE:
        {
            struct bt_hci_evt_mode_change *evt = (struct bt_hci_evt_mode_change *)bt_hci_evt_pkt->evt_data;
            bt_host_get_dev_from_handle(evt->handle, &device);
            if (device != NULL) {
                printf("# BT_HCI_EVT_MODE_CHANGE dev: %ld status: %d mode: %d interval %d\n",
                    device->ids.id, evt->status, evt->mode, evt->interval);
            }
            else {
#ifdef ADAPT_BLUERETRO_BT_OUTPUT_EXPERIMENTAL
                if (adapt_bt_output_enabled() &&
                        evt->handle == adapt_bt_output_connection_handle()) {
                    adapt_bt_output_mode_change(
                        evt->handle, evt->status, evt->mode, evt->interval);
                    if (evt->status == 0 && evt->mode == BT_MODE_SNIFF) {
                        uint16_t handle = evt->handle;
                        bt_hci_cmd_exit_sniff_mode(&handle);
                    }
                    break;
                }
#endif
                printf("# BT_HCI_EVT_MODE_CHANGE handle: 0x%04X status: %d mode: %d interval %d\n",
                    evt->handle, evt->status, evt->mode, evt->interval);
            }
            break;
        }
#ifdef ADAPT_BLUERETRO_BT_OUTPUT_EXPERIMENTAL
        case BT_HCI_EVT_QOS_SETUP_COMPLETE:
        {
            struct bt_hci_evt_qos_setup_complete *evt =
                (struct bt_hci_evt_qos_setup_complete *)bt_hci_evt_pkt->evt_data;
            printf("# BT_HCI_EVT_QOS_SETUP_COMPLETE handle=0x%04X status=0x%02X type=%u latency=%lu\n",
                   evt->handle, evt->status, evt->service_type,
                   (unsigned long)evt->latency);
            break;
        }
#endif
        case BT_HCI_EVT_PIN_CODE_REQ:
        {
            struct bt_hci_evt_pin_code_req *pin_code_req = (struct bt_hci_evt_pin_code_req *)bt_hci_evt_pkt->evt_data;
            struct bt_hci_cp_pin_code_reply pin_code_reply = {0};
            printf("# BT_HCI_EVT_PIN_CODE_REQ\n");
#ifdef ADAPT_BLUERETRO_BT_OUTPUT_EXPERIMENTAL
            if (output_mode_enabled) {
                bt_hci_cmd_pin_code_neg_reply(pin_code_req->bdaddr.val);
                break;
            }
#endif
            bt_host_get_dev_from_bdaddr(pin_code_req->bdaddr.val, &device);
            if (device != NULL) {
                memcpy((void *)&pin_code_reply.bdaddr, device->remote_bdaddr, sizeof(pin_code_reply.bdaddr));
                if (device->ids.type == BT_WII) {
                    memcpy(pin_code_reply.pin_code, local_bdaddr, sizeof(local_bdaddr));
                    pin_code_reply.pin_len = sizeof(local_bdaddr);
                }
                else {
                    memcpy(pin_code_reply.pin_code, bt_default_pin[0], strlen(bt_default_pin[0]));
                    pin_code_reply.pin_len = strlen(bt_default_pin[0]);
                }
                bt_hci_cmd_pin_code_reply(&pin_code_reply);
            }
            else {
                bt_hci_cmd_pin_code_neg_reply(pin_code_req->bdaddr.val);
            }
            break;
        }
        case BT_HCI_EVT_LINK_KEY_REQ:
        {
            struct bt_hci_evt_link_key_req *link_key_req = (struct bt_hci_evt_link_key_req *)bt_hci_evt_pkt->evt_data;
            struct bt_hci_cp_link_key_reply link_key_reply;
            printf("# BT_HCI_EVT_LINK_KEY_REQ\n");
            memcpy((void *)&link_key_reply.bdaddr, (void *)&link_key_req->bdaddr, sizeof(link_key_reply.bdaddr));
#ifdef ADAPT_BLUERETRO_BT_OUTPUT_EXPERIMENTAL
            if (output_mode_enabled) {
                if (adapt_bt_output_link_key_request(
                        link_key_req->bdaddr.val, link_key_reply.link_key)) {
                    bt_hci_cmd_link_key_reply((void *)&link_key_reply);
                }
                else {
                    bt_hci_cmd_link_key_neg_reply(link_key_req->bdaddr.val);
                }
                break;
            }
#endif
            bt_host_get_dev_from_bdaddr(link_key_req->bdaddr.val, &device);
            if (device && (atomic_test_bit(&device->flags, BT_DEV_PAGE) ||
                           atomic_test_bit(&device->flags, BT_DEV_SAVED_RECONNECT)) &&
                    bt_host_load_link_key(&link_key_reply) == 0) {
                bt_hci_cmd_link_key_reply((void *)&link_key_reply);
            }
            else {
                bt_hci_cmd_link_key_neg_reply(link_key_req->bdaddr.val);
            }
            break;
        }
        case BT_HCI_EVT_LINK_KEY_NOTIFY:
        {
            struct bt_hci_evt_link_key_notify *link_key_notify = (struct bt_hci_evt_link_key_notify *)bt_hci_evt_pkt->evt_data;
            printf("# BT_HCI_EVT_LINK_KEY_NOTIFY\n");
#ifdef ADAPT_BLUERETRO_BT_OUTPUT_EXPERIMENTAL
            if (output_mode_enabled) {
                adapt_bt_output_store_link_key(
                    link_key_notify->bdaddr.val,
                    link_key_notify->link_key,
                    link_key_notify->key_type);
                break;
            }
#endif
            bt_host_get_dev_from_bdaddr(link_key_notify->bdaddr.val, &device);
            bt_host_store_link_key(link_key_notify);
            break;
        }
        case BT_HCI_EVT_REMOTE_EXT_FEATURES:
        {
            struct bt_hci_evt_remote_ext_features *remote_ext_features = (struct bt_hci_evt_remote_ext_features *)bt_hci_evt_pkt->evt_data;
            printf("# BT_HCI_EVT_REMOTE_EXT_FEATURES\n");
            bt_host_get_dev_from_handle(remote_ext_features->handle, &device);
            if (device) {
                if (remote_ext_features->status) {
                    printf("# dev: %ld error: 0x%02X\n", device->ids.id, remote_ext_features->status);
                }
            }
            else {
                printf("# dev NULL!\n");
            }
            break;
        }
        case BT_HCI_EVT_IO_CAPA_REQ:
        {
            struct bt_hci_evt_io_capa_req *io_capa_req = (struct bt_hci_evt_io_capa_req *)bt_hci_evt_pkt->evt_data;
            printf("# BT_HCI_EVT_IO_CAPA_REQ\n");
#ifdef ADAPT_BLUERETRO_BT_OUTPUT_EXPERIMENTAL
            if (output_mode_enabled) {
                if (adapt_bt_output_can_pair(io_capa_req->bdaddr.val)) {
                    /* NoInputNoOutput + General Bonding (MITM not required) */
                    bt_hci_cmd_io_capability_reply_with_auth(
                        io_capa_req->bdaddr.val, 0x03, 0x00, 0x04);
                }
                else {
                    bt_hci_cmd_io_capability_neg_reply(
                        io_capa_req->bdaddr.val,
                        BT_HCI_ERR_PAIRING_NOT_ALLOWED);
                }
                break;
            }
#endif
            bt_host_get_dev_from_bdaddr(io_capa_req->bdaddr.val, &device);
            if (device) {
                bt_hci_cmd_io_capability_reply((void *)device->remote_bdaddr);
            }
            break;
        }
        case BT_HCI_EVT_USER_CONFIRM_REQ:
        {
            struct bt_hci_evt_user_confirm_req *user_confirm_req = (struct bt_hci_evt_user_confirm_req *)bt_hci_evt_pkt->evt_data;
            printf("# BT_HCI_EVT_USER_CONFIRM_REQ\n");
#ifdef ADAPT_BLUERETRO_BT_OUTPUT_EXPERIMENTAL
            if (output_mode_enabled) {
                if (adapt_bt_output_can_pair(user_confirm_req->bdaddr.val)) {
                    bt_hci_cmd_user_confirm_reply(
                        (void *)user_confirm_req->bdaddr.val);
                }
                else {
                    bt_hci_cmd_user_confirm_neg_reply(
                        user_confirm_req->bdaddr.val);
                }
                break;
            }
#endif
            bt_host_get_dev_from_bdaddr(user_confirm_req->bdaddr.val, &device);
            if (device) {
                bt_hci_cmd_user_confirm_reply((void *)device->remote_bdaddr);
            }
            break;
        }
#ifdef ADAPT_BLUERETRO_BT_OUTPUT_EXPERIMENTAL
        case BT_HCI_EVT_USER_PASSKEY_REQ:
        {
            const struct bt_hci_evt_user_passkey_req *passkey_req =
                (const struct bt_hci_evt_user_passkey_req *)
                    bt_hci_evt_pkt->evt_data;
            printf("# BT_HCI_EVT_USER_PASSKEY_REQ\n");
            if (output_mode_enabled) {
                bt_hci_cmd_user_passkey_neg_reply(passkey_req->bdaddr.val);
            }
            break;
        }
        case BT_HCI_EVT_SSP_COMPLETE:
        {
            const struct bt_hci_evt_ssp_complete *ssp_complete =
                (const struct bt_hci_evt_ssp_complete *)
                    bt_hci_evt_pkt->evt_data;
            printf("# BT_HCI_EVT_SSP_COMPLETE status: 0x%02X\n",
                ssp_complete->status);
            if (adapt_bt_output_enabled()) {
                adapt_bt_output_ssp_complete(
                    ssp_complete->bdaddr.val, ssp_complete->status);
            }
            break;
        }
#endif
        case BT_HCI_EVT_LE_META_EVENT:
            bt_hci_le_meta_evt_hdlr(bt_hci_evt_pkt);
            break;
    }
}
