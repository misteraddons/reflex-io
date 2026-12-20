/* Changed by MiSTer Addons from upstream BlueRetro; see UPSTREAM.md.
 * Copyright (c) 2019-2024, Jacques Gagnon
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdio.h>
#include <string.h>
#include "bluetooth/host.h"
#include "wii.h"

// The two camera enables and the initial report selection advance on 0x22.
// Bit 1 requests that reply. Bit 0 remains the current rumble setting.
#define WII_REQUEST_ACK 0x02
#define WII_CAMERA_ENABLE 0x04

enum {
    WII_STATE_IDLE = 0,
    WII_IR_STATE_EN1,
    WII_IR_STATE_EN2,
    WII_IR_STATE_CFG_START,
    WII_IR_STATE_SENS1,
    WII_IR_STATE_SENS2,
    WII_IR_STATE_MODE,
    WII_IR_STATE_CFG_DONE,
    WII_IR_STATE_SET_REPORT,
    WII_EXT_STATE_SET_INIT0,
    WII_EXT_STATE_SET_INIT1,
    WII_EXT_STATE_GET_TYPE,
    WII_EXT_STATE_SET_8BIT,
    WII_EXT_STATE_GET_8BIT,
#ifdef ADAPT_WII_MOTIONPLUS_TEST
    WII_MP_INSPECT,
    WII_MP_PROBE,
    WII_MP_INIT,
    WII_MP_ENABLE,
    WII_MP_VERIFY,
#endif
};

struct bt_wii_ext_type {
    uint8_t ext_type[6];
    uint32_t subtype;
};

static const struct bt_hidp_wii_rep_mode wii_rep_conf = {
    BT_HIDP_WII_CONTINUOUS,
    BT_HIDP_WII_CORE_ACC_EXT,
};

static const struct bt_hidp_wii_rep_mode wii_rep_ir_conf = {
    BT_HIDP_WII_CONTINUOUS,
    BT_HIDP_WII_CORE_ACC_IR_EXT,
};

static const struct bt_hidp_wii_wr_mem wii_ir_cfg_en = {
    BT_HIDP_WII_REG,
    {0xB0, 0x00, 0x30},
    0x01,
    {0x08},
};

/* Wii sensitivity level 3 (WiiBrew standard default). */
static const struct bt_hidp_wii_wr_mem wii_ir_sens1 = {
    BT_HIDP_WII_REG,
    {0xB0, 0x00, 0x00},
    0x09,
    {0x02, 0x00, 0x00, 0x71, 0x01, 0x00, 0xAA, 0x00, 0x64},
};

static const struct bt_hidp_wii_wr_mem wii_ir_sens2 = {
    BT_HIDP_WII_REG,
    {0xB0, 0x00, 0x1A},
    0x02,
    {0x63, 0x03},
};

/* IR Mode 0x01 = Basic mode (10 bytes, 4 dots) for report 0x37. */
static const struct bt_hidp_wii_wr_mem wii_ir_mode_basic = {
    BT_HIDP_WII_REG,
    {0xB0, 0x00, 0x33},
    0x01,
    {0x01},
};

static const struct bt_hidp_wii_wr_mem wii_ext_init0 = {
    BT_HIDP_WII_REG,
    {0xA4, 0x00, 0xF0},
    0x01,
    {0x55},
};

static const struct bt_hidp_wii_wr_mem wii_ext_init1 = {
    BT_HIDP_WII_REG,
    {0xA4, 0x00, 0xFB},
    0x01,
    {0x00},
};

static const struct bt_hidp_wii_wr_mem wii_ext_8bit = {
    BT_HIDP_WII_REG,
    {0xA4, 0x00, 0xFE},
    0x01,
    {0x03},
};

static const struct bt_hidp_wii_rd_mem wii_ext_type = {
    BT_HIDP_WII_REG,
    {0xA4, 0x00, 0xFA},
    0x0600,
};

#ifdef ADAPT_WII_MOTIONPLUS_TEST
// MotionPlus starts on A6 and switches to A4 on activation.
// Sending the regular A4 initialization to an active gyro disables it.
static const struct bt_hidp_wii_rd_mem wii_mp_id = {
    BT_HIDP_WII_REG, {0xA6, 0x00, 0xFA}, 0x0600,
};
static const struct bt_hidp_wii_wr_mem wii_mp_init = {
    BT_HIDP_WII_REG, {0xA6, 0x00, 0xF0}, 1, {0x55},
};
static const struct bt_hidp_wii_wr_mem wii_mp_enable = {
    BT_HIDP_WII_REG, {0xA6, 0x00, 0xFE}, 1, {0x04},
};
static const struct bt_hidp_wii_wr_mem wii_mp_passthrough = {
    BT_HIDP_WII_REG, {0xA6, 0x00, 0xFE}, 1, {0x05},
};

static bool bt_wii_mp_active(uint32_t subtype) {
    return subtype == BT_WII_MOTION_PLUS || subtype == BT_WII_MOTION_PLUS_NUNCHUK;
}
#endif

static const struct bt_wii_ext_type bt_wii_ext_type[] = {
    {{0x00, 0x00, 0xA4, 0x20, 0x00, 0x00}, BT_WII_NUNCHUCK},
    {{0x00, 0x00, 0xA4, 0x20, 0x01, 0x01}, BT_WII_CLASSIC},
    {{0x01, 0x00, 0xA4, 0x20, 0x01, 0x01}, BT_WII_CLASSIC_PRO},
    {{0x00, 0x00, 0xA4, 0x20, 0x03, 0x01}, BT_WII_CLASSIC_8BIT},
    {{0x01, 0x00, 0xA4, 0x20, 0x03, 0x01}, BT_WII_CLASSIC_PRO_8BIT},
    {{0x00, 0x00, 0xA4, 0x20, 0x01, 0x20}, BT_WIIU_PRO},
    {{0x00, 0x00, 0xA4, 0x20, 0x01, 0x03}, BT_WII_GUITAR},
    {{0x01, 0x00, 0xA4, 0x20, 0x01, 0x03}, BT_WII_DRUMS},
    {{0x03, 0x00, 0xA4, 0x20, 0x01, 0x03}, BT_WII_TURNTABLE},
    {{0x00, 0x00, 0xA4, 0x20, 0x04, 0x02}, BT_WII_BALANCE_BOARD},
};

static uint32_t bt_get_subtype_from_wii_ext(const uint8_t* ext_type);
static void bt_hid_cmd_wii_set_rep_mode(struct bt_dev *device, void *report);
static void bt_hid_cmd_wii_read(struct bt_dev *device, void *report);
static void bt_hid_cmd_wii_write(struct bt_dev *device, void *report);
static void bt_hid_cmd_wii_conf(struct bt_dev *device, uint8_t report_id, uint8_t conf);

static uint8_t bt_wii_rumble_bit(struct bt_dev *device) {
    struct bt_data *bt_data = &bt_adapter.data[device->ids.id];
    const struct bt_hidp_wii_conf *set_conf = (const struct bt_hidp_wii_conf *)bt_data->base.output;
    return set_conf->conf & 0x01;
}

static bool bt_wii_subtype_uses_ir(uint32_t subtype) {
    return subtype == BT_SUBTYPE_DEFAULT || subtype == BT_WII_NUNCHUCK;
}

static bool bt_wii_subtype_has_fixed_body(uint32_t subtype) {
    return subtype == BT_WIIU_PRO || subtype == BT_WII_BALANCE_BOARD;
}

static uint32_t bt_get_subtype_from_wii_ext(const uint8_t* ext_type) {
    for (uint32_t i = 0; i < sizeof(bt_wii_ext_type)/sizeof(*bt_wii_ext_type); i++) {
        if (memcmp(ext_type, bt_wii_ext_type[i].ext_type, sizeof(bt_wii_ext_type[0].ext_type)) == 0) {
            return bt_wii_ext_type[i].subtype;
        }
    }
    return BT_SUBTYPE_DEFAULT;
}

static uint8_t bt_wii_expected_ack_report(uint32_t hid_state) {
    switch (hid_state) {
        case WII_IR_STATE_EN1:
            return BT_HIPD_WII_IR_CAM_EN1;
        case WII_IR_STATE_EN2:
            return BT_HIPD_WII_IR_CAM_EN2;
        case WII_IR_STATE_CFG_START:
        case WII_IR_STATE_SENS1:
        case WII_IR_STATE_SENS2:
        case WII_IR_STATE_MODE:
        case WII_IR_STATE_CFG_DONE:
        case WII_EXT_STATE_SET_INIT0:
        case WII_EXT_STATE_SET_INIT1:
        case WII_EXT_STATE_SET_8BIT:
#ifdef ADAPT_WII_MOTIONPLUS_TEST
        case WII_MP_INIT:
        case WII_MP_ENABLE:
#endif
            return BT_HIDP_WII_WR_MEM;
        case WII_IR_STATE_SET_REPORT:
            return BT_HIDP_WII_REP_MODE;
        default:
            return 0;
    }
}

static void bt_wii_exec_next_state(struct bt_dev *device) {
    switch (device->hid_state) {
        case WII_IR_STATE_EN1:
            bt_hid_cmd_wii_conf(device, BT_HIPD_WII_IR_CAM_EN1,
                                WII_CAMERA_ENABLE | WII_REQUEST_ACK | bt_wii_rumble_bit(device));
            break;
        case WII_IR_STATE_EN2:
            bt_hid_cmd_wii_conf(device, BT_HIPD_WII_IR_CAM_EN2,
                                WII_CAMERA_ENABLE | WII_REQUEST_ACK | bt_wii_rumble_bit(device));
            break;
        case WII_IR_STATE_CFG_START:
        case WII_IR_STATE_CFG_DONE:
            bt_hid_cmd_wii_write(device, (void *)&wii_ir_cfg_en);
            break;
        case WII_IR_STATE_SENS1:
            bt_hid_cmd_wii_write(device, (void *)&wii_ir_sens1);
            break;
        case WII_IR_STATE_SENS2:
            bt_hid_cmd_wii_write(device, (void *)&wii_ir_sens2);
            break;
        case WII_IR_STATE_MODE:
            bt_hid_cmd_wii_write(device, (void *)&wii_ir_mode_basic);
            break;
        case WII_IR_STATE_SET_REPORT:
            bt_hid_cmd_wii_set_rep_mode(device, (void *)&wii_rep_ir_conf);
            break;
        case WII_EXT_STATE_SET_INIT0:
            bt_hid_cmd_wii_write(device, (void *)&wii_ext_init0);
            break;
        case WII_EXT_STATE_SET_INIT1:
            bt_hid_cmd_wii_write(device, (void *)&wii_ext_init1);
            break;
        case WII_EXT_STATE_GET_TYPE:
            bt_hid_cmd_wii_read(device, (void *)&wii_ext_type);
            break;
        case WII_EXT_STATE_SET_8BIT:
            bt_hid_cmd_wii_write(device, (void *)&wii_ext_8bit);
            break;
        case WII_EXT_STATE_GET_8BIT:
            bt_hid_cmd_wii_read(device, (void *)&wii_ext_type);
            break;
#ifdef ADAPT_WII_MOTIONPLUS_TEST
        case WII_MP_PROBE:
            bt_hid_cmd_wii_read(device, (void *)&wii_mp_id);
            break;
        case WII_MP_INIT:
            bt_hid_cmd_wii_write(device, (void *)&wii_mp_init);
            break;
        case WII_MP_ENABLE:
            bt_hid_cmd_wii_write(device, device->ids.subtype == BT_WII_NUNCHUCK ?
                (void *)&wii_mp_passthrough : (void *)&wii_mp_enable);
            break;
        case WII_MP_INSPECT:
        case WII_MP_VERIFY:
            bt_hid_cmd_wii_read(device, (void *)&wii_ext_type);
            break;
#endif
        default:
            break;
    }
}

static void bt_hid_cmd_wii_conf(struct bt_dev *device, uint8_t report_id, uint8_t conf) {
    struct bt_hidp_wii_conf *wii_conf = (struct bt_hidp_wii_conf *)bt_hci_pkt_tmp.hidp_data;
    wii_conf->conf = conf;

    bt_hid_cmd(device->acl_handle, device->intr_chan.dcid, BT_HIDP_DATA_OUT, report_id, sizeof(*wii_conf));
}

static void bt_hid_cmd_wii_set_rep_mode(struct bt_dev *device, void *report) {
    struct bt_hidp_wii_rep_mode *wii_rep_mode = (struct bt_hidp_wii_rep_mode *)bt_hci_pkt_tmp.hidp_data;
    printf("# %s\n", __FUNCTION__);

    memcpy((void *)wii_rep_mode, report, sizeof(*wii_rep_mode));
    wii_rep_mode->options |= bt_wii_rumble_bit(device);
    if (device->hid_state == WII_IR_STATE_SET_REPORT) {
        wii_rep_mode->options |= WII_REQUEST_ACK;
    }

    bt_hid_cmd(device->acl_handle, device->intr_chan.dcid, BT_HIDP_DATA_OUT, BT_HIDP_WII_REP_MODE, sizeof(*wii_rep_mode));
}

static void bt_hid_cmd_wii_read(struct bt_dev *device, void *report) {
    struct bt_hidp_wii_rd_mem *wii_rd_mem = (struct bt_hidp_wii_rd_mem *)bt_hci_pkt_tmp.hidp_data;
    printf("# %s\n", __FUNCTION__);

    memcpy((void *)wii_rd_mem, report, sizeof(*wii_rd_mem));
    wii_rd_mem->bank |= bt_wii_rumble_bit(device);

    bt_hid_cmd(device->acl_handle, device->intr_chan.dcid, BT_HIDP_DATA_OUT, BT_HIDP_WII_RD_MEM, sizeof(*wii_rd_mem));
}

static void bt_hid_cmd_wii_write(struct bt_dev *device, void *report) {
    struct bt_hidp_wii_wr_mem *wii_wr_mem = (struct bt_hidp_wii_wr_mem *)bt_hci_pkt_tmp.hidp_data;
    printf("# %s\n", __FUNCTION__);

    memcpy((void *)wii_wr_mem, report, sizeof(*wii_wr_mem));
    wii_wr_mem->bank |= bt_wii_rumble_bit(device);

    bt_hid_cmd(device->acl_handle, device->intr_chan.dcid, BT_HIDP_DATA_OUT, BT_HIDP_WII_WR_MEM, sizeof(*wii_wr_mem));
}

#ifdef ADAPT_WII_MOTIONPLUS_TEST
static void bt_wii_mp_read(struct bt_dev *device, const struct bt_hidp_wii_rd_data *rd) {
    const uint8_t *id = rd->data;
    const bool probe = device->hid_state == WII_MP_PROBE;
    const bool valid = rd->len_err == 0x50 && rd->offset[0] == 0 && rd->offset[1] == 0xFA &&
        id[0] <= 1 && id[1] == 0 && id[3] == 0x20 && id[5] == 0x05;
    if (probe && valid && id[2] == 0xA6 && (id[4] == 0 || id[4] == 4 || id[4] == 5)) {
        device->hid_retry_cnt = 0;
        device->hid_state = WII_MP_INIT;
        bt_wii_exec_next_state(device);
    } else if (!probe && valid && id[2] == 0xA4 && (id[4] == 4 || id[4] == 5)) {
        bt_type_update(device->ids.id, BT_WII,
            id[4] == 5 ? BT_WII_MOTION_PLUS_NUNCHUK : BT_WII_MOTION_PLUS);
        device->hid_state = WII_STATE_IDLE;
        bt_hid_cmd_wii_set_rep_mode(device, (void *)&wii_rep_conf);
    } else if (device->hid_state == WII_MP_INSPECT) {
        // An ordinary extension may need initialization before its ID is readable.
        device->hid_state = WII_EXT_STATE_SET_INIT0;
        bt_wii_exec_next_state(device);
    } else if ((rd->len_err & 0x0F) && ++device->hid_retry_cnt < BT_MAX_RETRY) {
        // Bound retries while A6 powers up or the gyro moves to A4.
        bt_wii_exec_next_state(device);
    } else {
        device->hid_state = WII_STATE_IDLE;
        if (probe && device->ids.subtype == BT_WII_NUNCHUCK) {
            // Direct Nunchuk. Resume the ordinary IR + extension stream.
            bt_hid_cmd_wii_set_rep_mode(device, (void *)&wii_rep_ir_conf);
        } else if (!probe) {
            // Never feed an unverified gyro to the ordinary Nunchuk decoder.
            bt_type_update(device->ids.id, BT_WII, BT_SUBTYPE_DEFAULT);
            bt_hid_cmd_wii_set_rep_mode(device, (void *)&wii_rep_conf);
        }
    }
}
#endif

void bt_hid_cmd_wii_set_feedback(struct bt_dev *device, void *report) {
    struct bt_hidp_wii_conf *wii_conf = (struct bt_hidp_wii_conf *)bt_hci_pkt_tmp.hidp_data;
    //printf("# %s\n", __FUNCTION__);

    memcpy((void *)wii_conf, report, sizeof(*wii_conf));

    bt_hid_cmd(device->acl_handle, device->intr_chan.dcid, BT_HIDP_DATA_OUT, BT_HIDP_WII_LED_REPORT, sizeof(*wii_conf));
}

void bt_hid_wii_init(struct bt_dev *device) {
    struct bt_data *bt_data = &bt_adapter.data[device->ids.id];
    struct bt_hidp_wii_conf *set_conf = (struct bt_hidp_wii_conf *)bt_data->base.output;
    set_conf->conf = bt_hid_led_dev_id_map[device->ids.out_idx] << 4;

    struct bt_hidp_wii_conf wii_conf = {.conf = (bt_hid_led_dev_id_map[device->ids.out_idx] << 4)};
    printf("# %s\n", __FUNCTION__);

    device->hid_retry_cnt = 0;
    bt_hid_cmd_wii_set_feedback(device, (void *)&wii_conf);

    if (bt_wii_subtype_has_fixed_body(device->ids.subtype)) {
        device->hid_state = WII_STATE_IDLE;
        bt_hid_cmd_wii_set_rep_mode(device, (void *)&wii_rep_conf);
    } else {
        device->hid_state = WII_IR_STATE_EN1;
        bt_wii_exec_next_state(device);
    }

    atomic_set_bit(&device->flags, BT_DEV_HID_INIT_DONE);
}

void bt_hid_wii_hdlr(struct bt_dev *device, struct bt_hci_pkt *bt_hci_acl_pkt, uint32_t len) {
    const uint32_t header_len = BT_HCI_H4_HDR_SIZE + BT_HCI_ACL_HDR_SIZE
        + sizeof(struct bt_l2cap_hdr) + sizeof(struct bt_hidp_hdr);
    if (device == NULL || bt_hci_acl_pkt == NULL || len < header_len) {
        return;
    }
    uint32_t hidp_data_len = len - header_len;

    switch (bt_hci_acl_pkt->hidp_hdr.hdr) {
        case BT_HIDP_DATA_IN:
            switch (bt_hci_acl_pkt->hidp_hdr.protocol) {
                case BT_HIDP_WII_STATUS:
                {
                    if (hidp_data_len < sizeof(struct bt_hidp_wii_status)) {
                        break;
                    }
                    struct bt_hidp_wii_status *status = (struct bt_hidp_wii_status *)bt_hci_acl_pkt->hidp_data;
                    printf("# BT_HIDP_WII_STATUS\n");
                    if (!bt_wii_subtype_has_fixed_body(device->ids.subtype)) {
#ifdef ADAPT_WII_MOTIONPLUS_TEST
                        if ((status->flags & BT_HIDP_WII_FLAGS_EXT_CONN) &&
                            (device->hid_state == WII_MP_ENABLE || device->hid_state == WII_MP_VERIFY ||
                             bt_wii_mp_active(device->ids.subtype))) {
                            if (bt_wii_mp_active(device->ids.subtype)) {
                                bt_hid_cmd_wii_set_rep_mode(device, (void *)&wii_rep_conf);
                            } else if (device->hid_state == WII_MP_ENABLE) {
                                device->hid_state = WII_MP_VERIFY;
                                bt_wii_exec_next_state(device);
                            }
                            break;
                        }
#endif
                        struct bt_data *bt_data = &bt_adapter.data[device->ids.id];
                        device->hid_retry_cnt = 0;
                        if (bt_data->base.input != NULL && bt_data->base.input_len > 0) {
                            memset(bt_data->base.input, 0, bt_data->base.input_len);
                        }
                        bt_type_update(device->ids.id, BT_WII, BT_SUBTYPE_DEFAULT);
                        if (status->flags & BT_HIDP_WII_FLAGS_EXT_CONN) {
#ifdef ADAPT_WII_MOTIONPLUS_TEST
                            // An already active MotionPlus can survive a host reconnect.
                            device->hid_state = WII_MP_INSPECT;
#else
                            device->hid_state = WII_EXT_STATE_SET_INIT0;
#endif
                            bt_wii_exec_next_state(device);
                        } else {
                            device->hid_state = WII_STATE_IDLE;
                            if (status->flags & BT_HIDP_WII_FLAGS_IR_ON) {
                                bt_hid_cmd_wii_set_rep_mode(device, (void *)&wii_rep_ir_conf);
                            } else {
                                bt_hid_cmd_wii_set_rep_mode(device, (void *)&wii_rep_conf);
                            }
#ifdef ADAPT_WII_MOTIONPLUS_TEST
                            device->hid_state = WII_MP_PROBE;
                            bt_wii_exec_next_state(device);
#endif
                        }
                    }
                    break;
                }
                case BT_HIDP_WII_RD_DATA:
                {
                    if (hidp_data_len < sizeof(struct bt_hidp_wii_rd_data)) {
                        break;
                    }
                    struct bt_hidp_wii_rd_data *rd_data = (struct bt_hidp_wii_rd_data *)bt_hci_acl_pkt->hidp_data;
                    printf("# BT_HIDP_WII_RD_DATA\n");
#ifdef ADAPT_WII_MOTIONPLUS_TEST
                    if (device->hid_state == WII_MP_INSPECT ||
                        device->hid_state == WII_MP_PROBE || device->hid_state == WII_MP_VERIFY) {
                        bt_wii_mp_read(device, rd_data);
                        break;
                    }
                    if (device->hid_state != WII_EXT_STATE_GET_TYPE &&
                        device->hid_state != WII_EXT_STATE_GET_8BIT) break;
#endif
                    if ((rd_data->len_err & 0x0Fu) != 0) {
                        printf("# dev: %ld wii read err: 0x%02X\n", device->ids.id, rd_data->len_err);
                        device->hid_state = WII_STATE_IDLE;
                        device->hid_retry_cnt = 0;
                        bt_type_update(device->ids.id, BT_WII, BT_SUBTYPE_DEFAULT);
                        bt_hid_cmd_wii_set_rep_mode(device, (void *)&wii_rep_ir_conf);
                        break;
                    }

                    uint32_t subtype = bt_get_subtype_from_wii_ext(rd_data->data);
                    device->hid_retry_cnt = 0;
                    if (subtype > BT_SUBTYPE_DEFAULT) {
                        bt_type_update(device->ids.id, BT_WII, subtype);
                    }
                    printf("# dev: %ld wii ext: %ld\n", device->ids.id, device->ids.subtype);

#ifdef ADAPT_WII_MOTIONPLUS_TEST
                    // A Nunchuk is visible at A4 even behind a dormant gyro.
                    // Defer streaming until A6 rules it out or activation completes.
                    if (subtype == BT_WII_NUNCHUCK) {
                        device->hid_state = WII_MP_PROBE;
                        bt_wii_exec_next_state(device);
                        break;
                    }
#endif
#ifndef CONFIG_BLUERETRO_TEST_FALLBACK_REPORT
                    if ((subtype == BT_WII_CLASSIC || subtype == BT_WII_CLASSIC_PRO) && device->hid_state < WII_EXT_STATE_SET_8BIT) {
                        device->hid_state = WII_EXT_STATE_SET_8BIT;
                        bt_wii_exec_next_state(device);
                    }
                    else
#endif
                    {
                        device->hid_state = WII_STATE_IDLE;
                        if (bt_wii_subtype_uses_ir(subtype)) {
                            bt_hid_cmd_wii_set_rep_mode(device, (void *)&wii_rep_ir_conf);
                        } else {
                            bt_hid_cmd_wii_set_rep_mode(device, (void *)&wii_rep_conf);
                        }
                    }
                    break;
                }
                case BT_HIDP_WII_ACK:
                {
                    if (hidp_data_len < sizeof(struct bt_hidp_wii_ack)) {
                        break;
                    }
                    struct bt_hidp_wii_ack *ack = (struct bt_hidp_wii_ack *)bt_hci_acl_pkt->hidp_data;
                    printf("# BT_HIDP_WII_ACK\n");
                    if (device->hid_state == WII_STATE_IDLE) {
                        break;
                    }
                    const uint8_t expected_report = bt_wii_expected_ack_report(device->hid_state);
                    if (expected_report == 0 || ack->report != expected_report) {
                        break;
                    }
                    if (ack->err) {
                        printf("# dev: %ld ack err: 0x%02X\n", device->ids.id, ack->err);
                        device->hid_retry_cnt++;
                        if (device->hid_retry_cnt < BT_MAX_RETRY) {
                            bt_wii_exec_next_state(device);
                        } else {
                            device->hid_retry_cnt = 0;
                            device->hid_state = WII_STATE_IDLE;
                            bt_hid_cmd_wii_set_rep_mode(device, (void *)&wii_rep_conf);
                        }
                    } else {
                        device->hid_retry_cnt = 0;
                        if (device->hid_state == WII_IR_STATE_SET_REPORT) {
                            device->hid_state = WII_STATE_IDLE;
                            bt_hid_cmd_wii_conf(device, BT_HIDP_WII_STATUS_REQ, bt_wii_rumble_bit(device));
                        } else {
                            device->hid_state++;
                            bt_wii_exec_next_state(device);
                        }
                    }
                    break;
                }
                case BT_HIDP_WII_CORE_ACC_EXT:
                {
                    if (hidp_data_len <
                            sizeof(struct bt_hidp_wii_core_acc_ext)) {
                        break;
                    }
                    bt_host_bridge(device, bt_hci_acl_pkt->hidp_hdr.protocol, bt_hci_acl_pkt->hidp_data, hidp_data_len);
                    break;
                }
                case BT_HIDP_WII_CORE_ACC_IR_EXT:
                {
                    if (hidp_data_len <
                            sizeof(struct bt_hidp_wii_core_acc_ir_ext)) {
                        break;
                    }
                    bt_host_bridge(device, bt_hci_acl_pkt->hidp_hdr.protocol, bt_hci_acl_pkt->hidp_data, hidp_data_len);
                    break;
                }
            }
            break;
    }
}
