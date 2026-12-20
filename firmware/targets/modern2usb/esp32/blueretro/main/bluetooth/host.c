/* Changed by MiSTer Addons from upstream BlueRetro; see UPSTREAM.md.
 * Copyright (c) 2019-2025, Jacques Gagnon
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/ringbuf.h>
#include <esp_system.h>
#include <esp_bt.h>
#if CONFIG_ESP_COEX_SW_COEXIST_ENABLE
#include <esp_coexist.h>
#endif
#include <esp_heap_caps.h>
#include <esp_mac.h>
#include <esp_timer.h>
#include <driver/gpio.h>
#include "nvs.h"
#include "queue_bss.h"
#include "host.h"
#include "hci.h"
#include "l2cap.h"
#include "sdp.h"
#include "att_cfg.h"
#include "att_hid.h"
#include "smp.h"
#include "tools/util.h"
#include "debug.h"
#include "mon.h"
#include "system/fs.h"
#include "adapter/config.h"
#include "adapter/gameid.h"
#include "adapter/memory_card.h"
#include "adapter/wired/wired.h"
#include "adapter/hid_parser.h"
#include "bluetooth/hidp/ps.h"

#ifdef ADAPT_BLUERETRO_BRIDGE
void adapt_blueretro_disconnect(uint8_t dev_id);
#include "adapt/reflex_bt_output.h"
#include "adapt/reflex_bt_link_key_store.h"
#include <stddef.h>
extern void adapt_reflex_bt_service_output_transition(void);
extern void adapt_reflex_bt_service_pad_disconnect(void);
extern bool adapt_reflex_bt_pad_disconnect_current(
    uint8_t slot, uint32_t generation, uint16_t handle);
#endif

#define BT_TX 0
#define BT_RX 1
#define BT_FB_TASK_DELAY_CNT 300

enum {
    /* BT CTRL flags */
    BT_CTRL_READY = 0,
    BT_HOST_DBG_MODE,
};

struct bt_host_link_keys {
    uint32_t index;
    struct bt_hci_evt_link_key_notify link_keys[16];
} __packed;

struct bt_host_le_link_keys {
    uint32_t index;
    struct {
        bt_addr_le_t le_bdaddr;
        struct bt_smp_encrypt_info ltk;
        struct bt_smp_master_ident ident;
    } keys[16];
} __packed;

#if defined(ADAPT_ESP32_PRODUCT_NOVA) && ADAPT_ESP32_PRODUCT_NOVA
#define BT_HCI_SCRATCH_SLOT_COUNT 4
#else
#define BT_HCI_SCRATCH_SLOT_COUNT 6
#endif
struct bt_hci_scratch_slot {
    TaskHandle_t owner;
    struct bt_hci_pkt packet;
};

static struct bt_hci_scratch_slot bt_hci_scratch[BT_HCI_SCRATCH_SLOT_COUNT];
static portMUX_TYPE bt_hci_scratch_mux = portMUX_INITIALIZER_UNLOCKED;

struct bt_hci_pkt *bt_host_pkt_tmp(void) {
    const TaskHandle_t owner = xTaskGetCurrentTaskHandle();
    configASSERT(owner != NULL);
    struct bt_hci_pkt *packet = NULL;

    portENTER_CRITICAL(&bt_hci_scratch_mux);
    for (uint32_t i = 0; i < BT_HCI_SCRATCH_SLOT_COUNT; ++i) {
        if (bt_hci_scratch[i].owner == owner && owner != NULL) {
            packet = &bt_hci_scratch[i].packet;
            break;
        }
    }
    if (packet == NULL) {
        for (uint32_t i = 0; i < BT_HCI_SCRATCH_SLOT_COUNT; ++i) {
            if (bt_hci_scratch[i].owner == NULL) {
                bt_hci_scratch[i].owner = owner;
                memset(&bt_hci_scratch[i].packet, 0,
                       sizeof(bt_hci_scratch[i].packet));
                packet = &bt_hci_scratch[i].packet;
                break;
            }
        }
    }
    portEXIT_CRITICAL(&bt_hci_scratch_mux);

    configASSERT(packet != NULL);
    return packet != NULL ? packet : &bt_hci_scratch[0].packet;
}

static struct bt_host_link_keys bt_host_link_keys = {0};
static TaskHandle_t bt_tx_task_hdl;
static struct bt_host_le_link_keys bt_host_le_link_keys = {0};
static RingbufHandle_t txq_hdl;
static struct bt_dev bt_dev_conf = {0};
static struct bt_dev bt_dev[BT_MAX_DEV] = {0};
static atomic_t bt_flags = 0;

#define BT_ACL_REASSEMBLY_SLOT_COUNT (BT_MAX_DEV + 1)
#define BT_ACL_REASSEMBLY_TIMEOUT_US 1000000

struct bt_acl_reassembly {
    bool active;
    uint16_t handle;
    uint16_t expected_len;
    uint16_t received_len;
    int64_t updated_us;
    uint8_t buffer[sizeof(struct bt_hci_pkt)] __attribute__((aligned(4)));
};

static struct bt_acl_reassembly *bt_acl_reassembly;

static int32_t bt_host_load_bdaddr_from_nvs(void);
static int32_t bt_host_load_keys_from_file(struct bt_host_link_keys *data);
static int32_t bt_host_store_keys_on_file(struct bt_host_link_keys *data);
static int32_t bt_host_load_le_keys_from_file(struct bt_host_le_link_keys *data);
static int32_t bt_host_store_le_keys_on_file(struct bt_host_le_link_keys *data);
static void bt_host_acl_hdlr(struct bt_hci_pkt *bt_hci_acl_pkt, uint32_t len);
static void bt_host_tx_pkt_ready(void);
static int bt_host_rx_pkt(uint8_t *data, uint16_t len);
static void bt_host_task(void *param);

static esp_vhci_host_callback_t vhci_host_cb = {
    bt_host_tx_pkt_ready,
    bt_host_rx_pkt
};

static int32_t bt_host_load_bdaddr_from_nvs(void) {
    int32_t ret = -1;

    // uint8_t test_mac[6] = {0x48, 0xf1, 0xeb, 0xed, 0xf4, 0x1d};
    // test_mac[5] -= 2; /* Set base mac to BDADDR-2 so that BDADDR end up what we want */
    // esp_base_mac_addr_set(test_mac);
    // printf("# %s: Using NVS MAC\n", __FUNCTION__);
    // ret = 0;
    return ret;
}

#ifdef ADAPT_BLUERETRO_BRIDGE
/* The original in-place rewrite truncated the table before writing it, so a
 * power cut during a pairing save lost every bond. Adapt stores both tables
 * as verified A/B generations (adapt/reflex_bt_link_key_store.cpp). */
static int32_t adapt_load_key_table(enum AdaptBtKeyStoreId id, void *data,
        size_t size, size_t prefix_size, size_t entry_size) {
    const enum AdaptBtKeyStoreLoadResult result =
        adapt_bt_key_store_load(id, data, size, prefix_size, entry_size);
    printf("# %s: %s link keys %s\n", __FUNCTION__,
        id == ADAPT_BT_KEY_STORE_LE ? "LE" : "classic",
        adapt_bt_key_store_result_name(result));
    return result == ADAPT_BT_KEY_STORE_FAILED ? -1 : 0;
}

static int32_t bt_host_load_keys_from_file(struct bt_host_link_keys *data) {
    const int32_t ret = adapt_load_key_table(ADAPT_BT_KEY_STORE_CLASSIC,
        data, sizeof(*data), offsetof(struct bt_host_link_keys, link_keys),
        sizeof(data->link_keys[0]));
    /* The ring index selects the next of 16 slots; never trust it raw. */
    data->index &= 0xF;
    return ret;
}

static int32_t bt_host_store_keys_on_file(struct bt_host_link_keys *data) {
    return adapt_bt_key_store_save(ADAPT_BT_KEY_STORE_CLASSIC, data,
        sizeof(*data)) ? 0 : -1;
}

static int32_t bt_host_load_le_keys_from_file(struct bt_host_le_link_keys *data) {
    const int32_t ret = adapt_load_key_table(ADAPT_BT_KEY_STORE_LE,
        data, sizeof(*data), offsetof(struct bt_host_le_link_keys, keys),
        sizeof(data->keys[0]));
    data->index &= 0xF;
    return ret;
}

static int32_t bt_host_store_le_keys_on_file(struct bt_host_le_link_keys *data) {
    return adapt_bt_key_store_save(ADAPT_BT_KEY_STORE_LE, data,
        sizeof(*data)) ? 0 : -1;
}
#else
static int32_t bt_host_load_keys_from_file(struct bt_host_link_keys *data) {
    struct stat st;
    int32_t ret = -1;

    if (stat(LINK_KEYS_FILE, &st) != 0) {
        printf("# %s: No link keys on SD. Creating...\n", __FUNCTION__);
        ret = bt_host_store_keys_on_file(data);
    }
    else {
        FILE *file = fopen(LINK_KEYS_FILE, "rb");
        if (file == NULL) {
            printf("# %s: failed to open file for reading\n", __FUNCTION__);
        }
        else {
            uint32_t count = fread((void *)data, sizeof(*data), 1, file);
            fclose(file);
            if (count == 1) {
                ret = 0;
            }
        }
    }
    return ret;
}

static int32_t bt_host_store_keys_on_file(struct bt_host_link_keys *data) {
    int32_t ret = -1;

    FILE *file = fopen(LINK_KEYS_FILE, "wb");
    if (file == NULL) {
        printf("# %s: failed to open file for writing\n", __FUNCTION__);
    }
    else {
        if (fwrite((void *)data, sizeof(*data), 1, file) != 1) {
            printf("# %s: failed to write key file\n", __FUNCTION__);
        }
        else if (fflush(file) != 0) {
            printf("# %s: failed to flush key file\n", __FUNCTION__);
        }
        else if (fileno(file) < 0 || fsync(fileno(file)) != 0) {
            printf("# %s: failed to sync key file\n", __FUNCTION__);
        }
        else {
            ret = 0;
        }
        if (fclose(file) != 0) {
            printf("# %s: failed to close key file\n", __FUNCTION__);
            ret = -1;
        }
    }
    return ret;
}

static int32_t bt_host_load_le_keys_from_file(struct bt_host_le_link_keys *data) {
    struct stat st;
    int32_t ret = -1;

    if (stat(LE_LINK_KEYS_FILE, &st) != 0) {
        printf("# %s: No link keys on SD. Creating...\n", __FUNCTION__);
        ret = bt_host_store_le_keys_on_file(data);
    }
    else {
        FILE *file = fopen(LE_LINK_KEYS_FILE, "rb");
        if (file == NULL) {
            printf("# %s: failed to open file for reading\n", __FUNCTION__);
        }
        else {
            uint32_t count = fread((void *)data, sizeof(*data), 1, file);
            fclose(file);
            if (count == 1) {
                ret = 0;
            }
        }
    }
    return ret;
}

static int32_t bt_host_store_le_keys_on_file(struct bt_host_le_link_keys *data) {
    int32_t ret = -1;

    FILE *file = fopen(LE_LINK_KEYS_FILE, "wb");
    if (file == NULL) {
        printf("# %s: failed to open file for writing\n", __FUNCTION__);
    }
    else {
        if (fwrite((void *)data, sizeof(*data), 1, file) != 1) {
            printf("# %s: failed to write LE key file\n", __FUNCTION__);
        }
        else if (fflush(file) != 0) {
            printf("# %s: failed to flush LE key file\n", __FUNCTION__);
        }
        else if (fileno(file) < 0 || fsync(fileno(file)) != 0) {
            printf("# %s: failed to sync LE key file\n", __FUNCTION__);
        }
        else {
            ret = 0;
        }
        if (fclose(file) != 0) {
            printf("# %s: failed to close LE key file\n", __FUNCTION__);
            ret = -1;
        }
    }
    return ret;
}
#endif

#ifdef ADAPT_BLUERETRO_BRIDGE
static void bt_tx_pad_disconnect(uint8_t *packet, size_t packet_len) {
    const size_t hci_len = BT_HCI_H4_HDR_SIZE + BT_HCI_CMD_HDR_SIZE +
        sizeof(struct bt_hci_cp_disconnect);
    if (packet_len != BT_HOST_TXQ_PAD_DISCONNECT_HEADER_SIZE + hci_len) return;

    uint8_t *hci_packet = packet + BT_HOST_TXQ_PAD_DISCONNECT_HEADER_SIZE;
    const uint8_t slot = packet[1];
    uint32_t generation;
    memcpy(&generation, packet + 2, sizeof(generation));
    const uint16_t handle = (uint16_t)hci_packet[4] |
        ((uint16_t)hci_packet[5] << 8);

    /* The controller can reuse an ACL handle while this command waits. */
    while (adapt_reflex_bt_pad_disconnect_current(slot, generation, handle)) {
        if (!esp_vhci_host_check_send_available()) {
            vTaskDelay(1);
            continue;
        }
        atomic_clear_bit(&bt_flags, BT_CTRL_READY);
        if (!esp_vhci_host_check_send_available()) continue;
        if (!adapt_reflex_bt_pad_disconnect_current(slot, generation, handle)) {
            atomic_set_bit(&bt_flags, BT_CTRL_READY);
            return;
        }
        esp_vhci_host_send_packet(hci_packet, hci_len);
        bt_mon_tx(BT_MON_CMD, hci_packet + 1, hci_len - 1);
        return;
    }
}
#endif

static void bt_tx_task(void *param) {
    size_t packet_len;
    uint8_t *packet;

    while(1) {
        /* TX packet from Q */
        if (atomic_test_bit(&bt_flags, BT_CTRL_READY)) {
            packet = (uint8_t *)xRingbufferReceive(txq_hdl, &packet_len, portMAX_DELAY);
            if (packet) {
                if (packet[0] == 0xFF) {
                    /* Internal wait packet */
                    vTaskDelay(packet[1] / portTICK_PERIOD_MS);
                }
#ifdef ADAPT_BLUERETRO_BRIDGE
                else if (packet[0] == BT_HOST_TXQ_PAD_DISCONNECT_TAG) {
                    bt_tx_pad_disconnect(packet, packet_len);
                }
#endif
                else {
                    uint8_t *hci_packet = packet;
                    size_t hci_packet_len = packet_len;
                    bool send_packet = true;
                    bool adapt_output_packet = false;
                    uint32_t connection_generation = 0;
                    uint32_t hci_reservation_token = 0;
#ifdef ADAPT_BLUERETRO_BRIDGE
                    if (packet[0] == BT_HOST_TXQ_ADAPT_OUTPUT_TAG) {
                        adapt_output_packet = true;
                        send_packet = false;
                        if (packet_len > BT_HOST_TXQ_ADAPT_OUTPUT_HEADER_SIZE) {
                            memcpy(&connection_generation, packet + 1,
                                sizeof(connection_generation));
                            hci_packet =
                                packet + BT_HOST_TXQ_ADAPT_OUTPUT_HEADER_SIZE;
                            hci_packet_len =
                                packet_len - BT_HOST_TXQ_ADAPT_OUTPUT_HEADER_SIZE;
                            send_packet = adapt_bt_output_tx_dequeued(
                                hci_packet, hci_packet_len,
                                connection_generation);
                        }
                    }
#endif
#ifdef ADAPT_BLUERETRO_BT_OUTPUT_EXPERIMENTAL
                    if (send_packet) {
                        do {
                            hci_reservation_token =
                                adapt_bt_output_hci_acl_reserve(
                                    hci_packet, hci_packet_len,
                                    connection_generation);
                            if (hci_reservation_token !=
                                    ADAPT_BT_OUTPUT_HCI_ACL_DEFER ||
                                    adapt_output_packet) {
                                break;
                            }
                            /*
                             * RX/completion handling runs in a separate task.
                             * Keep the ring item until one controller credit
                             * returns so ATT/SMP control ACL is never dropped.
                             */
                            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(10));
                        } while (true);
                        if (hci_reservation_token ==
                                ADAPT_BT_OUTPUT_HCI_ACL_DROP ||
                                hci_reservation_token ==
                                ADAPT_BT_OUTPUT_HCI_ACL_DEFER ||
                                (adapt_output_packet &&
                                 hci_reservation_token ==
                                     ADAPT_BT_OUTPUT_HCI_ACL_UNTRACKED)) {
                            send_packet = false;
                        }
                    }
#endif
                    if (send_packet) {
                        bt_mon_tx((hci_packet[0] == BT_HCI_H4_TYPE_CMD) ?
                            BT_MON_CMD : BT_MON_ACL_TX,
                            hci_packet + 1, hci_packet_len - 1);
                        bool vhci_ready = false;
                        while (send_packet && !vhci_ready) {
                            while (!esp_vhci_host_check_send_available()) {
                                ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(10));
                            }
#ifdef ADAPT_BLUERETRO_BT_OUTPUT_EXPERIMENTAL
                            send_packet =
                                adapt_bt_output_hci_acl_will_send(
                                    hci_packet, hci_packet_len,
                                    connection_generation,
                                    hci_reservation_token);
                            if (!send_packet) break;
#endif
                            atomic_clear_bit(&bt_flags, BT_CTRL_READY);
                            /*
                             * Espressif requires this check immediately before
                             * every VHCI send; the callback bit is only a
                             * wakeup edge and may be stale.
                             */
                            vhci_ready =
                                esp_vhci_host_check_send_available();
                        }
                        if (send_packet) {
#ifdef ADAPT_BLUERETRO_BT_OUTPUT_EXPERIMENTAL
                            adapt_bt_output_hci_acl_pre_send(hci_reservation_token);
#endif
                            esp_vhci_host_send_packet(
                                hci_packet, hci_packet_len);
#ifdef ADAPT_BLUERETRO_BT_OUTPUT_EXPERIMENTAL
                            adapt_bt_output_hci_acl_submitted(
                                hci_packet, hci_packet_len,
                                connection_generation,
                                hci_reservation_token);
                            if (adapt_bt_output_enabled() &&
                                    esp_vhci_host_check_send_available()) {
                                atomic_set_bit(&bt_flags, BT_CTRL_READY);
                            }
#endif
                        }
                    }
                }
                vRingbufferReturnItem(txq_hdl, (void *)packet);
            }
        }
        else {
            /* Wake on controller readiness instead of adding a deterministic
             * 10 ms poll delay; retain a bounded recovery timeout. */
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(10));
        }
    }
}

#ifndef ADAPT_BLUERETRO_BRIDGE
static void bt_fb_task(void *param) {
    uint32_t *fb_len;
    struct raw_fb *fb_data = NULL;
    uint32_t delay_cnt = BT_FB_TASK_DELAY_CNT; /* 10ms * 300 = 3sec */

    while(1) {
        bool fb_changed = false;
        /* Look for rumble/led feedback data */
        while ((fb_data = (struct raw_fb *)queue_bss_dequeue(wired_adapter.input_q_hdl, &fb_len))) {
            struct bt_dev *device = NULL;
            struct bt_data *bt_data = NULL;

            bt_host_get_active_dev_from_out_idx(fb_data->header.wired_id, &device);
            if (device) {
                bt_data = &bt_adapter.data[device->ids.id];
            }

            switch (fb_data->header.type) {
                case FB_TYPE_MEM_WRITE:
                    mc_storage_update();
                    break;
                case FB_TYPE_STATUS_LED:
                case FB_TYPE_PLAYER_LED:
                    /* Fallthrough */
                case FB_TYPE_RUMBLE:
                    if (bt_data) {
                        fb_changed = adapter_bridge_fb(fb_data, bt_data);
                        delay_cnt = 0;
                    }
                    break;
                case FB_TYPE_GAME_ID:
                    if (gid_update(fb_data)) {
                        config_init(GAMEID_CFG);
                    }
                    break;
                case FB_TYPE_SYS_ID:
                    if (gid_update_sys(fb_data)) {
                        config_init(GAMEID_CFG);
                    }
                    break;
                default:
                    break;
            }
            queue_bss_return(wired_adapter.input_q_hdl, (uint8_t *)fb_data, fb_len);
        }

        /* TX Feedback every 10 ms if rumble on, every 3 sec otherwise */
        if (delay_cnt-- == 0 || fb_changed) {
            for (uint32_t i = 0; i < BT_MAX_DEV; i++) {
                struct bt_dev *device = &bt_dev[i];

                if (atomic_test_bit(&device->flags, BT_DEV_HID_INIT_DONE)) {
                    struct bt_data *bt_data = &bt_adapter.data[device->ids.id];

                    bt_hid_feedback(device, bt_data->base.output);
                }
            }
            delay_cnt = BT_FB_TASK_DELAY_CNT;
        }
        vTaskDelay(10 / portTICK_PERIOD_MS);
    }
}
#endif

static void bt_host_task(void *param) {
    while (1) {
        bt_hci_service_config();
#ifdef ADAPT_BLUERETRO_BRIDGE
        adapt_reflex_bt_service_pad_disconnect();
#endif
#ifdef ADAPT_BLUERETRO_BT_OUTPUT_EXPERIMENTAL
        adapt_reflex_bt_service_output_transition();
#endif
        /* Per device housekeeping */
        for (uint32_t i = 0; i < BT_MAX_DEV; i++) {
            struct bt_dev *device = &bt_dev[i];
            struct bt_data *bt_data = &bt_adapter.data[i];

            /* Parse SDP data if available */
            if (atomic_test_bit(&device->flags, BT_DEV_DEVICE_FOUND)) {
                if (atomic_test_bit(&device->flags, BT_DEV_SDP_DATA)) {
                    int32_t old_type = device->ids.type;

                    bt_sdp_parser(bt_data);
                    if (old_type != device->ids.type) {
                        if (atomic_test_bit(&device->flags, BT_DEV_HID_INTR_READY)) {
                            bt_hid_init(device);
                        }
                    }
                    atomic_clear_bit(&device->flags, BT_DEV_SDP_DATA);
                }
            }
        }

        /* Update turbo mask for parallel system */
#ifndef ADAPT_BLUERETRO_BRIDGE
        wired_para_turbo_mask_hdlr();
#endif

#ifdef CONFIG_BLUERETRO_ADAPTER_RUMBLE_DBG
    adapter_toggle_fb(0, 150000,
        wired_adapter.data[0].output[16], wired_adapter.data[0].output[17]);
#endif

        vTaskDelay(20 / portTICK_PERIOD_MS);
    }
}

static void bt_host_acl_hdlr(struct bt_hci_pkt *bt_hci_acl_pkt, uint32_t len) {
    struct bt_dev *device = NULL;
    struct bt_hci_pkt *pkt = bt_hci_acl_pkt;
    uint32_t pkt_len = len;
    const uint32_t acl_header_len =
        BT_HCI_H4_HDR_SIZE + BT_HCI_ACL_HDR_SIZE;
    const uint32_t l2cap_header_len =
        acl_header_len + sizeof(struct bt_l2cap_hdr);

    if (pkt == NULL || len < acl_header_len ||
            pkt->acl_hdr.len != len - acl_header_len) {
        return;
    }

    const uint16_t handle = bt_acl_handle(pkt->acl_hdr.handle);
    const uint16_t flags = bt_acl_flags(pkt->acl_hdr.handle);
    struct bt_acl_reassembly *reassembly = NULL;

    if (flags == BT_ACL_CONT) {
        for (uint32_t i = 0; i < BT_ACL_REASSEMBLY_SLOT_COUNT; i++) {
            if (bt_acl_reassembly[i].active &&
                    bt_acl_reassembly[i].handle == handle) {
                reassembly = &bt_acl_reassembly[i];
                break;
            }
        }
        if (reassembly == NULL || pkt->acl_hdr.len == 0 ||
                reassembly->received_len > reassembly->expected_len ||
                pkt->acl_hdr.len >
                    reassembly->expected_len - reassembly->received_len) {
            if (reassembly != NULL) {
                reassembly->active = false;
            }
            return;
        }
        memcpy(reassembly->buffer + reassembly->received_len,
            (uint8_t *)pkt + acl_header_len, pkt->acl_hdr.len);
        reassembly->received_len += pkt->acl_hdr.len;
        reassembly->updated_us = esp_timer_get_time();
        if (reassembly->received_len < reassembly->expected_len) {
            return;
        }
        pkt = (struct bt_hci_pkt *)reassembly->buffer;
        pkt_len = reassembly->expected_len;
        pkt->acl_hdr.len = pkt_len - acl_header_len;
        reassembly->active = false;
    }
    else if (flags == BT_ACL_START || flags == BT_ACL_START_NO_FLUSH) {
        /* A new L2CAP frame supersedes an incomplete frame on this handle. */
        for (uint32_t i = 0; i < BT_ACL_REASSEMBLY_SLOT_COUNT; i++) {
            if (bt_acl_reassembly[i].active &&
                    bt_acl_reassembly[i].handle == handle) {
                bt_acl_reassembly[i].active = false;
            }
        }
        if (pkt_len < l2cap_header_len) {
            return;
        }
        const uint32_t expected_len =
            l2cap_header_len + pkt->l2cap_hdr.len;
        if (expected_len > sizeof(struct bt_hci_pkt) ||
                expected_len < pkt_len) {
            return;
        }
        if (expected_len > pkt_len) {
            const int64_t now_us = esp_timer_get_time();
            for (uint32_t i = 0; i < BT_ACL_REASSEMBLY_SLOT_COUNT; i++) {
                if (bt_acl_reassembly[i].active &&
                        bt_acl_reassembly[i].handle == handle) {
                    reassembly = &bt_acl_reassembly[i];
                    break;
                }
                if (bt_acl_reassembly[i].active &&
                        now_us - bt_acl_reassembly[i].updated_us >=
                            BT_ACL_REASSEMBLY_TIMEOUT_US) {
                    bt_acl_reassembly[i].active = false;
                }
                if (reassembly == NULL && !bt_acl_reassembly[i].active) {
                    reassembly = &bt_acl_reassembly[i];
                }
            }
            if (reassembly == NULL) {
                return;
            }
            reassembly->active = true;
            reassembly->handle = handle;
            reassembly->expected_len = expected_len;
            reassembly->received_len = pkt_len;
            reassembly->updated_us = now_us;
            memcpy(reassembly->buffer, pkt, pkt_len);
            return;
        }
    }
    else {
        return;
    }

    bt_host_get_dev_from_handle(pkt->acl_hdr.handle, &device);

    if (device == NULL) {
#ifdef ADAPT_BLUERETRO_BT_OUTPUT_EXPERIMENTAL
        if (adapt_bt_output_enabled() &&
            bt_acl_handle(pkt->acl_hdr.handle) ==
                bt_dev_conf.acl_handle) {
            adapt_bt_output_acl_handler(&bt_dev_conf, pkt, pkt_len);
            return;
        }
#endif
        if (pkt->l2cap_hdr.cid == BT_L2CAP_CID_ATT) {
            bt_att_cfg_hdlr(&bt_dev_conf, pkt, pkt_len);
        }
        else {
            printf("# %s dev NULL!\n", __FUNCTION__);
        }
        return;
    }

    if (pkt->l2cap_hdr.cid == BT_L2CAP_CID_BR_SIG) {
        bt_l2cap_sig_hdlr(device, pkt, pkt_len);
    }
    else if (pkt->l2cap_hdr.cid == BT_L2CAP_CID_ATT) {
        bt_att_hid_hdlr(device, pkt, pkt_len);
    }
    else if (pkt->l2cap_hdr.cid == BT_L2CAP_CID_LE_SIG) {
        bt_l2cap_le_sig_hdlr(device, pkt, pkt_len);
    }
    else if (pkt->l2cap_hdr.cid == BT_L2CAP_CID_SMP) {
        bt_smp_hdlr(device, pkt, pkt_len);
    }
    else if (pkt->l2cap_hdr.cid == device->sdp_tx_chan.scid ||
        pkt->l2cap_hdr.cid == device->sdp_rx_chan.scid) {
        bt_sdp_hdlr(device, pkt, pkt_len);
    }
    else if (pkt->l2cap_hdr.cid == device->ctrl_chan.scid ||
        pkt->l2cap_hdr.cid == device->intr_chan.scid) {
        bt_hid_hdlr(device, pkt, pkt_len);
    }
}

/*
 * @brief: BT controller callback function, used to notify the upper layer that
 *         controller is ready to receive command
 */
static void bt_host_tx_pkt_ready(void) {
    atomic_set_bit(&bt_flags, BT_CTRL_READY);
    if (bt_tx_task_hdl != NULL) {
        xTaskNotifyGive(bt_tx_task_hdl);
    }
}

/*
 * @brief: BT controller callback function, to transfer data packet to upper
 *         controller is ready to receive command
 */
static int bt_host_rx_pkt(uint8_t *data, uint16_t len) {
    if (data == NULL || len < BT_HCI_H4_HDR_SIZE) {
        return -1;
    }

    struct bt_hci_pkt *bt_hci_pkt = (struct bt_hci_pkt *)data;
    if (bt_hci_pkt->h4_hdr.type == BT_HCI_H4_TYPE_ACL) {
        const uint16_t header_len =
            BT_HCI_H4_HDR_SIZE + BT_HCI_ACL_HDR_SIZE;
        if (len < header_len ||
                bt_hci_pkt->acl_hdr.len != len - header_len) {
            return -1;
        }
    }
    else if (bt_hci_pkt->h4_hdr.type == BT_HCI_H4_TYPE_EVT) {
        const uint16_t header_len =
            BT_HCI_H4_HDR_SIZE + BT_HCI_EVT_HDR_SIZE;
        if (len < header_len ||
                bt_hci_pkt->evt_hdr.len != len - header_len) {
            return -1;
        }
    }

    bt_mon_tx((bt_hci_pkt->h4_hdr.type == BT_HCI_H4_TYPE_EVT) ? BT_MON_EVT : BT_MON_ACL_RX,
        data + 1, len - 1);

#ifdef CONFIG_BLUERETRO_BT_TIMING_TESTS
    if (atomic_test_bit(&bt_flags, BT_HOST_DBG_MODE)) {
        bt_dbg(data, len);
    }
    else {
#endif
    switch(bt_hci_pkt->h4_hdr.type) {
        case BT_HCI_H4_TYPE_ACL:
            bt_host_acl_hdlr(bt_hci_pkt, len);
            break;
        case BT_HCI_H4_TYPE_EVT:
            bt_hci_input_event_dispatch_begin();
            bt_hci_evt_hdlr(bt_hci_pkt);
            bt_hci_input_event_dispatch_end();
            break;
        default:
            printf("# %s unsupported packet type: 0x%02X\n", __FUNCTION__, bt_hci_pkt->h4_hdr.type);
            break;
    }
#ifdef CONFIG_BLUERETRO_BT_TIMING_TESTS
    }
#endif

    return 0;
}

uint32_t bt_host_get_flag_dev_cnt(uint32_t flag) {
    uint32_t cnt = 0;
    for (uint32_t i = 0; i < BT_MAX_DEV; i++) {
        if (atomic_test_bit(&bt_dev[i].flags, flag)) {
            cnt++;
        }
    }
    return cnt;
}

void bt_host_disconnect_all(void) {
    printf("# %s BOOT SW pressed, DISCONN all devices!\n", __FUNCTION__);
    for (uint32_t i = 0; i < BT_MAX_DEV; i++) {
        if (atomic_test_bit(&bt_dev[i].flags, BT_DEV_DEVICE_FOUND)) {
            bt_hci_disconnect(&bt_dev[i]);
        }
    }
}

int32_t bt_host_get_new_dev(struct bt_dev **device) {
    for (uint32_t i = 0; i < BT_MAX_DEV; i++) {
        if (!atomic_test_bit(&bt_dev[i].flags, BT_DEV_DEVICE_FOUND)) {
            *device = &bt_dev[i];
            return i;
        }
    }
    return -1;
}

int32_t bt_host_get_active_dev(struct bt_dev **device) {
    for (uint32_t i = 0; i < BT_MAX_DEV; i++) {
        if (atomic_test_bit(&bt_dev[i].flags, BT_DEV_DEVICE_FOUND)) {
            *device = &bt_dev[i];
            return i;
        }
    }
    return -1;
}

int32_t bt_host_get_hid_init_dev(struct bt_dev **device) {
    for (uint32_t i = 0; i < BT_MAX_DEV; i++) {
        if (atomic_test_bit(&bt_dev[i].flags, BT_DEV_HID_INIT_DONE)) {
            *device = &bt_dev[i];
            return i;
        }
    }
    return -1;
}

int32_t bt_host_get_dev_from_bdaddr(uint8_t *bdaddr, struct bt_dev **device) {
    for (uint32_t i = 0; i < BT_MAX_DEV; i++) {
        if (atomic_test_bit(&bt_dev[i].flags, BT_DEV_DEVICE_FOUND) && memcmp((void *)bdaddr, bt_dev[i].remote_bdaddr, 6) == 0) {
            *device = &bt_dev[i];
            return i;
        }
    }
    return -1;
}

int32_t bt_host_get_dev_from_handle(uint16_t handle, struct bt_dev **device) {
    for (uint32_t i = 0; i < BT_MAX_DEV; i++) {
        if (atomic_test_bit(&bt_dev[i].flags, BT_DEV_DEVICE_FOUND) && bt_acl_handle(handle) == bt_dev[i].acl_handle) {
            *device = &bt_dev[i];
            return i;
        }
    }
    return -1;
}

int32_t bt_host_get_dev_from_id(uint8_t id, struct bt_dev **device) {
    if (id < BT_MAX_DEV) {
        *device = &bt_dev[id];
        return id;
    }
    return -1;
}

int32_t bt_host_get_dev_from_out_idx(uint8_t out_idx, struct bt_dev **device) {
    for (uint32_t i = 0; i < BT_MAX_DEV; i++) {
        if (bt_dev[i].ids.out_idx == out_idx) {
            *device = &bt_dev[i];
            return i;
        }
    }
    return -1;
}

int32_t bt_host_get_active_dev_from_out_idx(uint8_t out_idx, struct bt_dev **device) {
    for (uint32_t i = 0; i < BT_MAX_DEV; i++) {
        if (atomic_test_bit(&bt_dev[i].flags, BT_DEV_HID_INIT_DONE) && bt_dev[i].ids.out_idx == out_idx) {
            *device = &bt_dev[i];
            return i;
        }
    }
    return -1;
}

int32_t bt_host_get_dev_conf(struct bt_dev **device) {
    *device = &bt_dev_conf;
    return 0;
}

void bt_host_reset_dev(struct bt_dev *device) {
    int32_t dev_id = 0;

    for (; dev_id < BT_MAX_DEV; dev_id++) {
        if (device == &bt_dev[dev_id]) {
            goto reset_dev;
        }
    }
    return;

reset_dev:
#ifdef ADAPT_BLUERETRO_BRIDGE
    adapt_blueretro_disconnect(dev_id);
#endif
    if (device->timer_hdl != NULL) {
        esp_timer_stop(device->timer_hdl);
        esp_timer_delete(device->timer_hdl);
        device->timer_hdl = NULL;
    }
    free(bt_adapter.data[dev_id].base.sdp_data);
    bt_adapter.data[dev_id].base.sdp_data = NULL;
    bt_adapter.data[dev_id].base.sdp_len = 0;
    free(bt_adapter.data[dev_id].base.pnp_data);
    bt_adapter.data[dev_id].base.pnp_data = NULL;
    bt_adapter.data[dev_id].base.pnp_len = 0;
    hid_parser_free_reports(dev_id);
    adapter_init_buffer(dev_id);
    if (bt_adapter.data[dev_id].raw_src_mappings != NULL) {
        memset(bt_adapter.data[dev_id].raw_src_mappings, 0,
            sizeof(*bt_adapter.data[0].raw_src_mappings) * REPORT_MAX);
    }
    memset(bt_adapter.data[dev_id].reports, 0, sizeof(bt_adapter.data[0].reports));
    memset(&bt_adapter.data[dev_id].base, 0, sizeof(bt_adapter.data[0].base));
    memset(device, 0, sizeof(*device));

    device->ids.id = dev_id;
    device->ids.out_idx = dev_id;
    device->ids.type = BT_NONE;
    device->ids.subtype = BT_SUBTYPE_DEFAULT;
    bt_adapter.data[dev_id].base.pids = &device->ids;
}

void bt_host_q_wait_pkt(uint32_t ms) {
    uint8_t packet[2] = {0xFF, ms};

    bt_host_txq_add(packet, sizeof(packet));
}

void bt_host_tx_wake(void) {
    if (bt_tx_task_hdl != NULL) {
        xTaskNotifyGive(bt_tx_task_hdl);
    }
}

void bt_host_configure_ble_tx_power(void) {
    static const esp_ble_power_type_t kPowerTypes[] = {
        ESP_BLE_PWR_TYPE_DEFAULT,
        ESP_BLE_PWR_TYPE_ADV,
        ESP_BLE_PWR_TYPE_SCAN,
        ESP_BLE_PWR_TYPE_CONN_HDL0,
        ESP_BLE_PWR_TYPE_CONN_HDL1,
        ESP_BLE_PWR_TYPE_CONN_HDL2,
        ESP_BLE_PWR_TYPE_CONN_HDL3,
        ESP_BLE_PWR_TYPE_CONN_HDL4,
        ESP_BLE_PWR_TYPE_CONN_HDL5,
        ESP_BLE_PWR_TYPE_CONN_HDL6,
        ESP_BLE_PWR_TYPE_CONN_HDL7,
        ESP_BLE_PWR_TYPE_CONN_HDL8,
    };
    for (size_t i = 0; i < sizeof(kPowerTypes) / sizeof(kPowerTypes[0]); ++i) {
        const esp_err_t err = esp_ble_tx_power_set(kPowerTypes[i], ESP_PWR_LVL_P9);
        if (err != ESP_OK) {
            printf("# BLE TX power set failed type=%u: %s\n",
                   (unsigned)kPowerTypes[i], esp_err_to_name(err));
        }
    }
    const esp_err_t bredr_err = esp_bredr_tx_power_set(ESP_PWR_LVL_P9, ESP_PWR_LVL_P9);
    if (bredr_err != ESP_OK) {
        printf("# BR/EDR TX power set failed: %s\n", esp_err_to_name(bredr_err));
    }
#if CONFIG_ESP_COEX_SW_COEXIST_ENABLE
    (void)esp_coex_preference_set(ESP_COEX_PREFER_BT);
#endif
}

int32_t bt_host_init(void) {
    int32_t ret;

    if (bt_acl_reassembly == NULL) {
        bt_acl_reassembly = heap_caps_calloc(
            BT_ACL_REASSEMBLY_SLOT_COUNT, sizeof(*bt_acl_reassembly),
            MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (bt_acl_reassembly == NULL) {
            printf("# Failed to allocate ACL reassembly buffers\n");
            return ESP_ERR_NO_MEM;
        }
    }

#ifdef CONFIG_BLUERETRO_BT_TIMING_TESTS
    gpio_config_t io_conf = {0};
    io_conf.intr_type = GPIO_INTR_DISABLE;
    io_conf.mode = GPIO_MODE_OUTPUT;
    io_conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
    io_conf.pull_up_en = GPIO_PULLUP_ENABLE;
    io_conf.pin_bit_mask = 1ULL << 26;
    gpio_config(&io_conf);
    gpio_set_level(26, 1);
#endif

    bt_host_load_bdaddr_from_nvs();

    bt_mon_init();

    esp_bt_controller_config_t bt_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();

    if ((ret = esp_bt_controller_init(&bt_cfg)) != ESP_OK) {
        printf("# Bluetooth controller initialize failed: %s", esp_err_to_name(ret));
        return ret;
    }

    if ((ret = esp_bt_controller_enable(ESP_BT_MODE_BTDM)) != ESP_OK) {
        printf("# Bluetooth controller enable failed: %s", esp_err_to_name(ret));
        return ret;
    }

    bt_host_configure_ble_tx_power();

    esp_vhci_host_register_callback(&vhci_host_cb);

    bt_host_tx_pkt_ready();

    txq_hdl = xRingbufferCreate(256*8, RINGBUF_TYPE_NOSPLIT);
    if (txq_hdl == NULL) {
        printf("# Failed to create txq ring buffer\n");
        return -1;
    }

    bt_host_load_keys_from_file(&bt_host_link_keys);
    bt_host_load_le_keys_from_file(&bt_host_le_link_keys);

    if (bt_hci_init()) {
        printf("# HCI init fail.\n");
        return -1;
    }

    xTaskCreatePinnedToCore(&bt_host_task, "bt_host_task", 3072, NULL, 5, NULL, 0);
#ifndef ADAPT_BLUERETRO_BRIDGE
    xTaskCreatePinnedToCore(&bt_fb_task, "bt_fb_task", 3072, NULL, 10, NULL, 0);
#endif
    xTaskCreatePinnedToCore(&bt_tx_task, "bt_tx_task", 2048, NULL, 11,
        &bt_tx_task_hdl, 0);

    return ret;
}

int32_t bt_host_txq_add(uint8_t *packet, uint32_t packet_len) {
#ifdef CONFIG_BLUERETRO_QEMU
    return 0;
#else
    UBaseType_t ret = xRingbufferSend(txq_hdl, (void *)packet, packet_len, portMAX_DELAY);
    if (ret != pdTRUE) {
        printf("# %s txq full!\n", __FUNCTION__);
    }
    return (ret == pdTRUE ? 0 : -1);
#endif
}

int32_t bt_host_txq_try_add(uint8_t *packet, uint32_t packet_len) {
#ifdef CONFIG_BLUERETRO_QEMU
    return 0;
#else
    const UBaseType_t ret =
        xRingbufferSend(txq_hdl, (void *)packet, packet_len, 0);
    return ret == pdTRUE ? 0 : -1;
#endif
}
int32_t bt_host_load_link_key(struct bt_hci_cp_link_key_reply *link_key_reply) {
    int32_t ret = -1;
    for (uint32_t i = 0; i < ARRAY_SIZE(bt_host_link_keys.link_keys); i++) {
        if (memcmp((void *)&link_key_reply->bdaddr, (void *)&bt_host_link_keys.link_keys[i].bdaddr, sizeof(link_key_reply->bdaddr)) == 0) {
            memcpy((void *)link_key_reply->link_key, &bt_host_link_keys.link_keys[i].link_key, sizeof(link_key_reply->link_key));
            ret = 0;
        }
    }
    return ret;
}

int32_t bt_host_store_link_key(struct bt_hci_evt_link_key_notify *link_key_notify) {
    int32_t ret = -1;
    uint32_t index = bt_host_link_keys.index;
    for (uint32_t i = 0; i < ARRAY_SIZE(bt_host_link_keys.link_keys); i++) {
        if (memcmp((void *)&link_key_notify->bdaddr, (void *)&bt_host_link_keys.link_keys[i].bdaddr, sizeof(link_key_notify->bdaddr)) == 0) {
            index = i;
        }
    }
    memcpy((void *)&bt_host_link_keys.link_keys[index], (void *)link_key_notify, sizeof(bt_host_link_keys.link_keys[0]));
    if (index == bt_host_link_keys.index) {
        bt_host_link_keys.index++;
        bt_host_link_keys.index &= 0xF;
    }
    ret = bt_host_store_keys_on_file(&bt_host_link_keys);
    return ret;
}

void bt_host_clear_le_ltk(bt_addr_le_t *le_bdaddr) {
    for (uint32_t i = 0; i < ARRAY_SIZE(bt_host_le_link_keys.keys); i++) {
        if (memcmp((void *)le_bdaddr, (void *)&bt_host_le_link_keys.keys[i].le_bdaddr, sizeof(*le_bdaddr)) == 0) {
            memset(&bt_host_le_link_keys.keys[i].le_bdaddr, 0, sizeof(bt_host_le_link_keys.keys[0].le_bdaddr));
            memset(&bt_host_le_link_keys.keys[i].ltk, 0, sizeof(bt_host_le_link_keys.keys[i].ltk));
            memset(&bt_host_le_link_keys.keys[i].ident, 0, sizeof(bt_host_le_link_keys.keys[i].ident));
        }
    }
    bt_host_store_le_keys_on_file(&bt_host_le_link_keys);
}

int32_t bt_host_load_le_ltk(bt_addr_le_t *le_bdaddr, struct bt_smp_encrypt_info *encrypt_info, struct bt_smp_master_ident *master_ident) {
    int32_t ret = -1;
    for (uint32_t i = 0; i < ARRAY_SIZE(bt_host_le_link_keys.keys); i++) {
        if (memcmp((void *)le_bdaddr, (void *)&bt_host_le_link_keys.keys[i].le_bdaddr, sizeof(*le_bdaddr)) == 0) {
            if (encrypt_info) {
                memcpy((void *)encrypt_info, &bt_host_le_link_keys.keys[i].ltk, sizeof(*encrypt_info));
            }
            if (master_ident) {
                memcpy((void *)master_ident, &bt_host_le_link_keys.keys[i].ident, sizeof(*master_ident));
            }
            ret = 0;
        }
    }
    return ret;
}

int32_t bt_host_store_le_ltk(bt_addr_le_t *le_bdaddr, struct bt_smp_encrypt_info *encrypt_info) {
    int32_t ret = -1;
    uint32_t index = bt_host_le_link_keys.index;
    for (uint32_t i = 0; i < ARRAY_SIZE(bt_host_le_link_keys.keys); i++) {
        if (memcmp((void *)le_bdaddr, (void *)&bt_host_le_link_keys.keys[i].le_bdaddr, sizeof(*le_bdaddr)) == 0) {
            index = i;
        }
    }
    memcpy((void *)&bt_host_le_link_keys.keys[index].ltk, (void *)encrypt_info, sizeof(bt_host_le_link_keys.keys[0].ltk));
    memcpy((void *)&bt_host_le_link_keys.keys[index].le_bdaddr, (void *)le_bdaddr, sizeof(bt_host_le_link_keys.keys[0].le_bdaddr));
    if (index == bt_host_le_link_keys.index) {
        bt_host_le_link_keys.index++;
        bt_host_le_link_keys.index &= 0xF;
    }
    ret = bt_host_store_le_keys_on_file(&bt_host_le_link_keys);
    return ret;
}

int32_t bt_host_store_le_ident(bt_addr_le_t *le_bdaddr, struct bt_smp_master_ident *master_ident) {
    int32_t ret = -1;
    uint32_t index = bt_host_le_link_keys.index;
    for (uint32_t i = 0; i < ARRAY_SIZE(bt_host_le_link_keys.keys); i++) {
        if (memcmp((void *)le_bdaddr, (void *)&bt_host_le_link_keys.keys[i].le_bdaddr, sizeof(*le_bdaddr)) == 0) {
            index = i;
        }
    }
    memcpy((void *)&bt_host_le_link_keys.keys[index].ident, (void *)master_ident, sizeof(bt_host_le_link_keys.keys[0].ident));
    memcpy((void *)&bt_host_le_link_keys.keys[index].le_bdaddr, (void *)le_bdaddr, sizeof(bt_host_le_link_keys.keys[0].le_bdaddr));
    if (index == bt_host_le_link_keys.index) {
        bt_host_le_link_keys.index++;
        bt_host_le_link_keys.index &= 0xF;
    }
    ret = bt_host_store_le_keys_on_file(&bt_host_le_link_keys);
    return ret;
}

int32_t bt_host_get_next_accept_le_bdaddr(bt_addr_le_t *le_bdaddr) {
    static uint32_t index = 0;
    while (index < ARRAY_SIZE(bt_host_le_link_keys.keys)) {
        if (bt_addr_le_cmp(&bt_host_le_link_keys.keys[index].le_bdaddr, BT_ADDR_LE_ANY) != 0) {
            bt_addr_le_copy(le_bdaddr, &bt_host_le_link_keys.keys[index].le_bdaddr);
            index++;
            return 0;
        }
        index++;
    }
    return -1;
}

static bool bt_host_addr_valid(const uint8_t addr[6]) {
    for (uint32_t i = 0; i < 6; i++) {
        if (addr[i]) {
            return true;
        }
    }
    return false;
}

uint8_t bt_host_bond_count(void) {
    uint8_t count = 0;
    for (uint32_t i = 0; i < ARRAY_SIZE(bt_host_link_keys.link_keys); i++) {
        if (bt_host_addr_valid(bt_host_link_keys.link_keys[i].bdaddr.val)) {
            count++;
        }
    }
    for (uint32_t i = 0; i < ARRAY_SIZE(bt_host_le_link_keys.keys); i++) {
        if (bt_host_addr_valid(bt_host_le_link_keys.keys[i].le_bdaddr.a.val)) {
            count++;
        }
    }
    return count;
}

bool bt_host_bond_get(uint8_t index, uint8_t addr[6], bool *is_le) {
    uint8_t current = 0;
    for (uint32_t i = 0; i < ARRAY_SIZE(bt_host_link_keys.link_keys); i++) {
        const uint8_t *candidate = bt_host_link_keys.link_keys[i].bdaddr.val;
        if (!bt_host_addr_valid(candidate)) {
            continue;
        }
        if (current++ == index) {
            if (addr) {
                memcpy(addr, candidate, 6);
            }
            if (is_le) {
                *is_le = false;
            }
            return true;
        }
    }
    for (uint32_t i = 0; i < ARRAY_SIZE(bt_host_le_link_keys.keys); i++) {
        const uint8_t *candidate = bt_host_le_link_keys.keys[i].le_bdaddr.a.val;
        if (!bt_host_addr_valid(candidate)) {
            continue;
        }
        if (current++ == index) {
            if (addr) {
                memcpy(addr, candidate, 6);
            }
            if (is_le) {
                *is_le = true;
            }
            return true;
        }
    }
    return false;
}

bool bt_host_bond_delete(uint8_t index) {
    uint8_t current = 0;
    for (uint32_t i = 0; i < ARRAY_SIZE(bt_host_link_keys.link_keys); i++) {
        const uint8_t *candidate = bt_host_link_keys.link_keys[i].bdaddr.val;
        if (!bt_host_addr_valid(candidate)) {
            continue;
        }
        if (current++ == index) {
            uint8_t previous[sizeof(bt_host_link_keys.link_keys[i])];
            memcpy(previous, &bt_host_link_keys.link_keys[i],
                sizeof(previous));
            for (uint32_t dev = 0; dev < BT_MAX_DEV; dev++) {
                if (atomic_test_bit(&bt_dev[dev].flags, BT_DEV_DEVICE_FOUND) &&
                    !atomic_test_bit(&bt_dev[dev].flags, BT_DEV_IS_BLE) &&
                    memcmp(bt_dev[dev].remote_bdaddr, candidate, 6) == 0) {
                    bt_hci_disconnect(&bt_dev[dev]);
                }
            }
            memset(&bt_host_link_keys.link_keys[i], 0,
                sizeof(bt_host_link_keys.link_keys[i]));
            if (bt_host_store_keys_on_file(&bt_host_link_keys) == 0) {
                return true;
            }
            memcpy(&bt_host_link_keys.link_keys[i], previous,
                sizeof(previous));
            return false;
        }
    }
    for (uint32_t i = 0; i < ARRAY_SIZE(bt_host_le_link_keys.keys); i++) {
        const uint8_t *candidate = bt_host_le_link_keys.keys[i].le_bdaddr.a.val;
        if (!bt_host_addr_valid(candidate)) {
            continue;
        }
        if (current++ == index) {
            uint8_t previous[sizeof(bt_host_le_link_keys.keys[i])];
            memcpy(previous, &bt_host_le_link_keys.keys[i],
                sizeof(previous));
            for (uint32_t dev = 0; dev < BT_MAX_DEV; dev++) {
                if (atomic_test_bit(&bt_dev[dev].flags, BT_DEV_DEVICE_FOUND) &&
                    atomic_test_bit(&bt_dev[dev].flags, BT_DEV_IS_BLE) &&
                    memcmp(bt_dev[dev].le_remote_bdaddr.a.val, candidate, 6) == 0) {
                    bt_hci_disconnect(&bt_dev[dev]);
                }
            }
            memset(&bt_host_le_link_keys.keys[i], 0,
                sizeof(bt_host_le_link_keys.keys[i]));
            if (bt_host_store_le_keys_on_file(&bt_host_le_link_keys) == 0) {
                return true;
            }
            memcpy(&bt_host_le_link_keys.keys[i], previous,
                sizeof(previous));
            return false;
        }
    }
    return false;
}

bool bt_host_bond_delete_all(void) {
    bt_host_disconnect_all();
    memset(&bt_host_link_keys, 0, sizeof(bt_host_link_keys));
    memset(&bt_host_le_link_keys, 0, sizeof(bt_host_le_link_keys));
    const bool classic_keys_stored =
        bt_host_store_keys_on_file(&bt_host_link_keys) == 0;
    const bool le_keys_stored =
        bt_host_store_le_keys_on_file(&bt_host_le_link_keys) == 0;
    return classic_keys_stored && le_keys_stored;
}

bool bt_host_bond_reconnect(uint8_t index) {
    uint8_t addr[6] = {0};
    bool is_le = false;
    if (!bt_host_bond_get(index, addr, &is_le)) {
        return false;
    }
    if (is_le) {
        bt_hci_start_inquiry();
        return true;
    }
    return bt_hci_connect_bonded(addr);
}

void bt_host_bridge(struct bt_dev *device, uint8_t report_id, uint8_t *data, uint32_t len) {
    if (device == NULL || data == NULL || device->ids.id < 0 ||
            device->ids.id >= BT_MAX_DEV) {
        return;
    }
    struct bt_data *bt_data = &bt_adapter.data[device->ids.id];
    uint32_t report_type = PAD;

#ifdef CONFIG_BLUERETRO_BT_TIMING_TESTS
    atomic_set_bit(&bt_flags, BT_HOST_DBG_MODE);
    bt_dbg_init(device->ids.type);
#else
#ifdef CONFIG_BLUERETRO_RAW_REPORT_DUMP
    printf("# ");
    for (uint32_t i = 0; i < len; i++) {
        printf("%02X ", data[i]);
    }
    printf("\n");
#else
    if (device->ids.type == BT_HID_GENERIC) {
        struct hid_report *report = hid_parser_get_report(device->ids.id, report_id);
        if (report == NULL || report->type == REPORT_NONE) {
            return;
        }
        bt_data->base.report_type = report_type = report->type;
        if (len < report->len) {
            return;
        }
        len = report->len;
        if (report_id != bt_data->base.report_id) {
            atomic_clear_bit(&bt_data->base.flags[report_type], BT_INIT);
        }
    }
    if (atomic_test_bit(&bt_data->base.flags[report_type], BT_INIT) || bt_data->base.report_cnt > 1) {
        bt_data->base.report_id = report_id;
        bt_data->base.input = data;
        bt_data->base.input_len = len;
        adapter_bridge(bt_data);
    }
    bt_data->base.report_cnt++;
#endif
#endif
}
