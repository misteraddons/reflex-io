/* Changed by MiSTer Addons from upstream BlueRetro; see UPSTREAM.md.
 * Copyright (c) 2019-2025, Jacques Gagnon
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>
#include "zephyr/types.h"
#include "tools/util.h"
#include "bluetooth/hidp/wii.h"
#include "tests/cmds.h"
#include "bluetooth/mon.h"
#include "wii.h"

#define WIIU_AXES_MAX 4
#define NUNCHUCK_AXES_MAX 2
enum {
    WII_CORE_D_LEFT = 0,
    WII_CORE_D_RIGHT,
    WII_CORE_D_DOWN,
    WII_CORE_D_UP,
    WII_CORE_PLUS,
    WII_CORE_2 = 8,
    WII_CORE_1,
    WII_CORE_B,
    WII_CORE_A,
    WII_CORE_MINUS,
    WII_CORE_HOME = 15,
};

enum {
    WII_CLASSIC_R = 1,
    WII_CLASSIC_PLUS,
    WII_CLASSIC_HOME,
    WII_CLASSIC_MINUS,
    WII_CLASSIC_L,
    WII_CLASSIC_D_DOWN,
    WII_CLASSIC_D_RIGHT,
    WII_CLASSIC_D_UP,
    WII_CLASSIC_D_LEFT,
    WII_CLASSIC_ZR,
    WII_CLASSIC_X,
    WII_CLASSIC_A,
    WII_CLASSIC_Y,
    WII_CLASSIC_B,
    WII_CLASSIC_ZL,
};

enum {
    WII_NUNCHUCK_Z = 0,
    WII_NUNCHUCK_C,
};

enum {
    WIIU_R = 1,
    WIIU_PLUS,
    WIIU_HOME,
    WIIU_MINUS,
    WIIU_L,
    WIIU_D_DOWN,
    WIIU_D_RIGHT,
    WIIU_D_UP,
    WIIU_D_LEFT,
    WIIU_ZR,
    WIIU_X,
    WIIU_A,
    WIIU_Y,
    WIIU_B,
    WIIU_ZL,
    WIIU_RJ,
    WIIU_LJ,
};

struct wiic_map {
    uint16_t core;
    uint8_t reserved[3];
    uint8_t axes[4];
    uint16_t buttons;
} __packed;

struct wiic_8bit_map {
    uint16_t core;
    uint8_t reserved[3];
    uint8_t axes[6];
    uint16_t buttons;
} __packed;

struct wiin_map {
    uint16_t core;
    uint8_t reserved[3];
    uint8_t axes[5];
    uint8_t buttons;
} __packed;

struct wiiu_map {
    uint8_t reserved[5];
    uint16_t axes[4];
    uint32_t buttons;
} __packed;

static const uint8_t led_dev_id_map[] = {
    0x1, 0x2, 0x4, 0x8, 0x3, 0x6, 0xC
};

static const uint8_t wiic_8bit_axes_idx[ADAPTER_MAX_AXES] =
{
/*  AXIS_LX, AXIS_LY, AXIS_RX, AXIS_RY, TRIG_L, TRIG_R  */
    0,       2,       1,       3,       4,      5
};

static const uint8_t wiiu_axes_idx[WIIU_AXES_MAX] =
{
/*  AXIS_LX, AXIS_LY, AXIS_RX, AXIS_RY  */
    0,       2,       1,       3
};

static const struct ctrl_meta wiin_axes_meta[NUNCHUCK_AXES_MAX] =
{
    {.neutral = 0x80, .abs_max = 0x63, .abs_min = 0x63},
    {.neutral = 0x80, .abs_max = 0x63, .abs_min = 0x63},
};

static const struct ctrl_meta wiic_axes_meta[ADAPTER_MAX_AXES] =
{
    {.neutral = 0x20, .abs_max = 0x1B, .abs_min = 0x1B},
    {.neutral = 0x20, .abs_max = 0x1B, .abs_min = 0x1B},
    {.neutral = 0x10, .abs_max = 0x0D, .abs_min = 0x0D},
    {.neutral = 0x10, .abs_max = 0x0D, .abs_min = 0x0D},
    {.neutral = 0x02, .abs_max = 0x1D, .abs_min = 0x00},
    {.neutral = 0x02, .abs_max = 0x1D, .abs_min = 0x00},
};

static const struct ctrl_meta wiic_8bit_axes_meta[ADAPTER_MAX_AXES] =
{
    {.neutral = 0x80, .abs_max = 0x66, .abs_min = 0x66},
    {.neutral = 0x80, .abs_max = 0x66, .abs_min = 0x66},
    {.neutral = 0x80, .abs_max = 0x66, .abs_min = 0x66},
    {.neutral = 0x80, .abs_max = 0x66, .abs_min = 0x66},
    {.neutral = 0x16, .abs_max = 0xDA, .abs_min = 0x00},
    {.neutral = 0x16, .abs_max = 0xDA, .abs_min = 0x00},
};

static const struct ctrl_meta wiiu_axes_meta[WIIU_AXES_MAX] =
{
    {.neutral = 0x800, .abs_max = 0x44C, .abs_min = 0x44C},
    {.neutral = 0x800, .abs_max = 0x44C, .abs_min = 0x44C},
    {.neutral = 0x800, .abs_max = 0x44C, .abs_min = 0x44C},
    {.neutral = 0x800, .abs_max = 0x44C, .abs_min = 0x44C},
};

static const struct ctrl_meta wiig_axes_meta[3] =
{
    {.neutral = 0x20, .abs_max = 0x1B, .abs_min = 0x1B},
    {.neutral = 0x20, .abs_max = 0x1B, .abs_min = 0x1B},
    {.neutral = 0x10, .abs_max = 0x0F, .abs_min = 0x0F},
};

static const struct ctrl_meta wiit_axes_meta[4] =
{
    {.neutral = 0x20, .abs_max = 0x1B, .abs_min = 0x1B},
    {.neutral = 0x20, .abs_max = 0x1B, .abs_min = 0x1B},
    {.neutral = 0x08, .abs_max = 0x07, .abs_min = 0x07},
    {.neutral = 0x00, .abs_max = 0x1F, .abs_min = 0x1F},
};

static const struct ctrl_meta wiib_axes_meta[2] =
{
    {.neutral = 0, .abs_max = 1000, .abs_min = 1000},
    {.neutral = 0, .abs_max = 1000, .abs_min = 1000},
};

static const uint32_t wii_mask[4] = {0x007F0F00, 0x00000000, 0x00000000, 0x00000000};
static const uint32_t wii_desc[4] = {0x00000000, 0x00000000, 0x00000000, 0x00000000};
static const uint32_t wiin_mask[4] = {0x13770F0F, 0x00000000, 0x00000000, 0x00000000};
static const uint32_t wiin_desc[4] = {0x0000000F, 0x00000000, 0x00000000, 0x00000000};
static const uint32_t wiic_mask[4] = {0xFFFFFFFF, 0x00000000, 0x00000000, 0x00000000};
static const uint32_t wiic_desc[4] = {0x110000FF, 0x00000000, 0x00000000, 0x00000000};
static const uint32_t wiic_pro_mask[4] = {0xBBFFFFFF, 0x00000000, 0x00000000, 0x00000000};
static const uint32_t wiic_pro_desc[4] = {0x000000FF, 0x00000000, 0x00000000, 0x00000000};
static const uint32_t wiiu_mask[4] = {0xBB7F0FFF, 0x00000000, 0x00000000, 0x00000000};
static const uint32_t wiiu_desc[4] = {0x000000FF, 0x00000000, 0x00000000, 0x00000000};
static const uint32_t wiig_mask[4] = {0x027F0F3F, 0x00000000, 0x00000000, 0x00000000};
static const uint32_t wiig_desc[4] = {0x0000003F, 0x00000000, 0x00000000, 0x00000000};
static const uint32_t wiid_mask[4] = {0x227F000F, 0x00000000, 0x00000000, 0x00000000};
static const uint32_t wiid_desc[4] = {0x0000000F, 0x00000000, 0x00000000, 0x00000000};
static const uint32_t wiit_mask[4] = {0x007F00FF, 0x00000000, 0x00000000, 0x00000000};
static const uint32_t wiit_desc[4] = {0x000000FF, 0x00000000, 0x00000000, 0x00000000};
static const uint32_t wiib_mask[4] = {0x0004000F, 0x00000000, 0x00000000, 0x00000000};
static const uint32_t wiib_desc[4] = {0x0000000F, 0x00000000, 0x00000000, 0x00000000};

static const uint32_t wii_btns_mask[32] = {
    0, 0, 0, 0,
    0, 0, 0, 0,
    BIT(WII_CORE_D_UP), BIT(WII_CORE_D_DOWN), BIT(WII_CORE_D_LEFT), BIT(WII_CORE_D_RIGHT),
    0, 0, 0, 0,
    BIT(WII_CORE_1), BIT(WII_CORE_B), BIT(WII_CORE_2), BIT(WII_CORE_A),
    BIT(WII_CORE_PLUS), BIT(WII_CORE_MINUS), BIT(WII_CORE_HOME), 0,
    0, 0, 0, 0,
    0, 0, 0, 0,
};
static const uint32_t wiin_btns_mask[32] = {
    0, 0, 0, 0,
    0, 0, 0, 0,
    0, 0, 0, 0,
    0, 0, 0, 0,
    0, 0, 0, 0,
    0, 0, 0, 0,
    BIT(WII_NUNCHUCK_Z), BIT(WII_NUNCHUCK_C), 0, 0,
    0, 0, 0, 0,
};
static const uint32_t wiin_core_btns_mask[32] = {
    0, 0, 0, 0,
    0, 0, 0, 0,
    BIT(WII_CORE_D_LEFT), BIT(WII_CORE_D_RIGHT), BIT(WII_CORE_D_DOWN), BIT(WII_CORE_D_UP),
    0, 0, 0, 0,
    BIT(WII_CORE_1), BIT(WII_CORE_2), BIT(WII_CORE_A), 0,
    BIT(WII_CORE_PLUS), BIT(WII_CORE_MINUS), BIT(WII_CORE_HOME), 0,
    0, 0, 0, 0,
    BIT(WII_CORE_B), 0, 0, 0,
};
static const uint32_t wiic_btns_mask[32] = {
    0, 0, 0, 0,
    0, 0, 0, 0,
    BIT(WII_CLASSIC_D_LEFT), BIT(WII_CLASSIC_D_RIGHT), BIT(WII_CLASSIC_D_DOWN), BIT(WII_CLASSIC_D_UP),
    0, 0, 0, 0,
    BIT(WII_CLASSIC_Y), BIT(WII_CLASSIC_A), BIT(WII_CLASSIC_B), BIT(WII_CLASSIC_X),
    BIT(WII_CLASSIC_PLUS), BIT(WII_CLASSIC_MINUS), BIT(WII_CLASSIC_HOME), 0,
    0, BIT(WII_CLASSIC_ZL), BIT(WII_CLASSIC_L), 0,
    0, BIT(WII_CLASSIC_ZR), BIT(WII_CLASSIC_R), 0,
};
static const uint32_t wiic_pro_btns_mask[32] = {
    0, 0, 0, 0,
    0, 0, 0, 0,
    BIT(WII_CLASSIC_D_LEFT), BIT(WII_CLASSIC_D_RIGHT), BIT(WII_CLASSIC_D_DOWN), BIT(WII_CLASSIC_D_UP),
    0, 0, 0, 0,
    BIT(WII_CLASSIC_Y), BIT(WII_CLASSIC_A), BIT(WII_CLASSIC_B), BIT(WII_CLASSIC_X),
    BIT(WII_CLASSIC_PLUS), BIT(WII_CLASSIC_MINUS), BIT(WII_CLASSIC_HOME), 0,
    BIT(WII_CLASSIC_ZL), BIT(WII_CLASSIC_L), 0, 0,
    BIT(WII_CLASSIC_ZR), BIT(WII_CLASSIC_R), 0, 0,
};
static const uint32_t wiic_core_btns_mask[32] = {
    0, 0, 0, 0,
    0, 0, 0, 0,
    0, 0, 0, 0,
    BIT(WII_CORE_D_UP), BIT(WII_CORE_D_DOWN), BIT(WII_CORE_D_LEFT), BIT(WII_CORE_D_RIGHT),
    0, 0, 0, 0,
    0, 0, 0, BIT(WII_CORE_B),
    0, 0, 0, BIT(WII_CORE_1),
    0, 0, 0, BIT(WII_CORE_2),
};
static const uint32_t wiiu_btns_mask[32] = {
    0, 0, 0, 0,
    0, 0, 0, 0,
    BIT(WIIU_D_LEFT), BIT(WIIU_D_RIGHT), BIT(WIIU_D_DOWN), BIT(WIIU_D_UP),
    0, 0, 0, 0,
    BIT(WIIU_Y), BIT(WIIU_A), BIT(WIIU_B), BIT(WIIU_X),
    BIT(WIIU_PLUS), BIT(WIIU_MINUS), BIT(WIIU_HOME), 0,
    BIT(WIIU_ZL), BIT(WIIU_L), 0, BIT(WIIU_LJ),
    BIT(WIIU_ZR), BIT(WIIU_R), 0, BIT(WIIU_RJ),
};

static const uint8_t *wii_ext_payload(const struct bt_data *bt_data, uint32_t min_ext_len) {
    const uint32_t offset =
        (bt_data->base.report_id == BT_HIDP_WII_CORE_ACC_IR_EXT) ? 15u : 5u;
    if (bt_data->base.input == NULL || bt_data->base.input_len < offset + min_ext_len) {
        return NULL;
    }
    return bt_data->base.input + offset;
}

static uint16_t wii_core_buttons(const struct bt_data *bt_data) {
    if (bt_data->base.input == NULL || bt_data->base.input_len < 2u) {
        return 0;
    }
    return (uint16_t)bt_data->base.input[0] | ((uint16_t)bt_data->base.input[1] << 8);
}

static int32_t wiimote_to_generic(struct bt_data *bt_data, struct wireless_ctrl *ctrl_data) {
    const uint16_t buttons = wii_core_buttons(bt_data);

    TESTS_CMDS_LOG("\"wireless_input\": {\"report_id\": %ld, \"btns\": %u},\n",
        bt_data->base.report_id, buttons);

    memset((void *)ctrl_data, 0, sizeof(*ctrl_data));

    ctrl_data->mask = (uint32_t *)wii_mask;
    ctrl_data->desc = (uint32_t *)wii_desc;

    for (uint32_t i = 0; i < ARRAY_SIZE(generic_btns_mask); i++) {
        if (buttons & wii_btns_mask[i]) {
            ctrl_data->btns[0].value |= generic_btns_mask[i];
        }
    }

    return 0;
}

static int32_t wiin_to_generic(struct bt_data *bt_data, struct wireless_ctrl *ctrl_data) {
    const uint8_t *ext = wii_ext_payload(bt_data, 6u);
    struct ctrl_meta *meta = bt_data->raw_src_mappings[PAD].meta;
    if (ext == NULL) {
        return -1;
    }
    const uint16_t core = wii_core_buttons(bt_data);
    uint8_t ext_btns = ext[5];

    TESTS_CMDS_LOG("\"wireless_input\": {\"report_id\": %ld, \"axes\": [%u, %u], \"btns\": [%u, %u]},\n",
        bt_data->base.report_id, ext[0], ext[1], core, ext_btns);

    memset((void *)ctrl_data, 0, sizeof(*ctrl_data));

    ctrl_data->mask = (uint32_t *)wiin_mask;
    ctrl_data->desc = (uint32_t *)wiin_desc;

    for (uint32_t i = 0; i < ARRAY_SIZE(generic_btns_mask); i++) {
        if (core & wiin_core_btns_mask[i]) {
            ctrl_data->btns[0].value |= generic_btns_mask[i];
        }
    }

#ifdef ADAPT_WII_MOTIONPLUS_TEST
    if (bt_data->base.pids->subtype == BT_WII_MOTION_PLUS_NUNCHUK) {
        // Only a connected passthrough sample can set the stick's neutral.
        // Remote buttons are present on both halves of the stream.
        if ((ext[5] & 3) != 0 || !(ext[4] & 1)) return 0;
        ext_btns >>= 2;
    }
#endif
    for (uint32_t i = 0; i < ARRAY_SIZE(generic_btns_mask); i++) {
        if (~ext_btns & wiin_btns_mask[i]) {
            ctrl_data->btns[0].value |= generic_btns_mask[i];
        }
    }

    if (!atomic_test_bit(&bt_data->base.flags[PAD], BT_INIT)) {
        memcpy(meta, wiin_axes_meta, sizeof(wiin_axes_meta));
        bt_mon_log(false, "%s: axes_cal: [", __FUNCTION__);
        for (uint32_t i = 0; i < NUNCHUCK_AXES_MAX; i++) {
            meta[i].abs_max *= MAX_PULL_BACK;
            meta[i].abs_min *= MAX_PULL_BACK;
            bt_data->base.axes_cal[i] = -(ext[i] - wiin_axes_meta[i].neutral);
            if (i) {
                bt_mon_log(false, ", ");
            }
            bt_mon_log(false, "%d", bt_data->base.axes_cal[i]);
        }
        atomic_set_bit(&bt_data->base.flags[PAD], BT_INIT);
        bt_mon_log(true, "]");
    }

    for (uint32_t i = 0; i < NUNCHUCK_AXES_MAX; i++) {
        ctrl_data->axes[i].meta = &meta[i];
        ctrl_data->axes[i].value = ext[i] - wiin_axes_meta[i].neutral + bt_data->base.axes_cal[i];
    }

    return 0;
}

static int32_t wiic_to_generic(struct bt_data *bt_data, struct wireless_ctrl *ctrl_data) {
    struct wiic_map *map = (struct wiic_map *)bt_data->base.input;
    struct ctrl_meta *meta = bt_data->raw_src_mappings[PAD].meta;
    uint8_t axes[6];
    const uint32_t *btns_mask = wiic_btns_mask;

    axes[0] = map->axes[0] & 0x3F;
    axes[1] = map->axes[1] & 0x3F;
    axes[2] = ((map->axes[0] & 0xC0) >> 3) | ((map->axes[1] & 0xC0) >> 5) | ((map->axes[2] & 0x80) >> 7);
    axes[3] = map->axes[2] & 0x1F;
    axes[4] = ((map->axes[2] & 0x60) >> 2) | ((map->axes[3] & 0xE0) >> 5);
    axes[5] = map->axes[3] & 0x1F;

    TESTS_CMDS_LOG("\"wireless_input\": {\"report_id\": %ld, \"axes\": [%u, %u, %u, %u, %u, %u], \"btns\": [%u, %u]},\n",
        bt_data->base.report_id, axes[0], axes[1], axes[2], axes[3], axes[4], axes[5], map->core, map->buttons);

    memset((void *)ctrl_data, 0, sizeof(*ctrl_data));

    switch (bt_data->base.pids->subtype) {
        case BT_WII_CLASSIC_PRO:
            ctrl_data->mask = (uint32_t *)wiic_pro_mask;
            ctrl_data->desc = (uint32_t *)wiic_pro_desc;
            btns_mask = wiic_pro_btns_mask;
            break;
        default:
            ctrl_data->mask = (uint32_t *)wiic_mask;
            ctrl_data->desc = (uint32_t *)wiic_desc;
            break;
    }

    if (!atomic_test_bit(&bt_data->base.flags[PAD], BT_INIT)) {
        struct wiic_8bit_map *map_8bit = (struct wiic_8bit_map *)bt_data->base.input;
        if (map_8bit->buttons != 0x0000) {
            bt_type_update(bt_data->base.pids->id, BT_WII, bt_data->base.pids->subtype + 1);
            return -1;
        }
        memcpy(meta, wiic_axes_meta, sizeof(wiic_axes_meta));
        bt_mon_log(false, "%s: axes_cal: [", __FUNCTION__);
        for (uint32_t i = 0; i < ADAPTER_MAX_AXES; i++) {
            meta[i].abs_max *= MAX_PULL_BACK;
            meta[i].abs_min *= MAX_PULL_BACK;
            bt_data->base.axes_cal[i] = -(axes[i] - wiic_axes_meta[i].neutral);
            if (i) {
                bt_mon_log(false, ", ");
            }
            bt_mon_log(false, "%d", bt_data->base.axes_cal[i]);
        }
        atomic_set_bit(&bt_data->base.flags[PAD], BT_INIT);
        bt_mon_log(true, "]");
    }

    for (uint32_t i = 0; i < ARRAY_SIZE(generic_btns_mask); i++) {
        if (map->core & wiic_core_btns_mask[i]) {
            ctrl_data->btns[0].value |= generic_btns_mask[i];
        }
    }

    for (uint32_t i = 0; i < ARRAY_SIZE(generic_btns_mask); i++) {
        if (~map->buttons & btns_mask[i]) {
            ctrl_data->btns[0].value |= generic_btns_mask[i];
        }
    }

    for (uint32_t i = 0; i < ADAPTER_MAX_AXES; i++) {
        ctrl_data->axes[i].meta = &meta[i];
        ctrl_data->axes[i].value = axes[i] - wiic_axes_meta[i].neutral + bt_data->base.axes_cal[i];
    }

    return 0;
}

static int32_t wiic_8bit_to_generic(struct bt_data *bt_data, struct wireless_ctrl *ctrl_data) {
    struct wiic_8bit_map *map = (struct wiic_8bit_map *)bt_data->base.input;
    struct ctrl_meta *meta = bt_data->raw_src_mappings[PAD].meta;
    const uint32_t *btns_mask = wiic_btns_mask;

    TESTS_CMDS_LOG("\"wireless_input\": {\"report_id\": %ld, \"axes\": [%u, %u, %u, %u, %u, %u], \"btns\": [%u, %u]},\n",
        bt_data->base.report_id, map->axes[wiic_8bit_axes_idx[0]], map->axes[wiic_8bit_axes_idx[1]],
        map->axes[wiic_8bit_axes_idx[2]], map->axes[wiic_8bit_axes_idx[3]], map->axes[wiic_8bit_axes_idx[4]],
        map->axes[wiic_8bit_axes_idx[5]], map->core, map->buttons);

    memset((void *)ctrl_data, 0, sizeof(*ctrl_data));

    switch (bt_data->base.pids->subtype) {
        case BT_WII_CLASSIC_PRO_8BIT:
            ctrl_data->mask = (uint32_t *)wiic_pro_mask;
            ctrl_data->desc = (uint32_t *)wiic_pro_desc;
            btns_mask = wiic_pro_btns_mask;
            break;
        default:
            ctrl_data->mask = (uint32_t *)wiic_mask;
            ctrl_data->desc = (uint32_t *)wiic_desc;
            break;
    }

    if (!atomic_test_bit(&bt_data->base.flags[PAD], BT_INIT)) {
        if (map->buttons == 0x0000) {
            bt_type_update(bt_data->base.pids->id, BT_WII, bt_data->base.pids->subtype - 1);
            return -1;
        }
        memcpy(meta, wiic_8bit_axes_meta, sizeof(wiic_8bit_axes_meta));
        bt_mon_log(false, "%s: axes_cal: [", __FUNCTION__);
        for (uint32_t i = 0; i < ADAPTER_MAX_AXES; i++) {
            meta[i].abs_max *= MAX_PULL_BACK;
            meta[i].abs_min *= MAX_PULL_BACK;
            bt_data->base.axes_cal[i] = -(map->axes[wiic_8bit_axes_idx[i]] - wiic_8bit_axes_meta[i].neutral);
            if (i) {
                bt_mon_log(false, ", ");
            }
            bt_mon_log(false, "%d", bt_data->base.axes_cal[i]);
        }
        atomic_set_bit(&bt_data->base.flags[PAD], BT_INIT);
        bt_mon_log(true, "]");
    }

    for (uint32_t i = 0; i < ARRAY_SIZE(generic_btns_mask); i++) {
        if (map->core & wiic_core_btns_mask[i]) {
            ctrl_data->btns[0].value |= generic_btns_mask[i];
        }
    }

    for (uint32_t i = 0; i < ARRAY_SIZE(generic_btns_mask); i++) {
        if (~map->buttons & btns_mask[i]) {
            ctrl_data->btns[0].value |= generic_btns_mask[i];
        }
    }

    for (uint32_t i = 0; i < ADAPTER_MAX_AXES; i++) {
        ctrl_data->axes[i].meta = &meta[i];
        ctrl_data->axes[i].value = map->axes[wiic_8bit_axes_idx[i]] - wiic_8bit_axes_meta[i].neutral + bt_data->base.axes_cal[i];
    }

    return 0;
}

static int32_t wiiu_to_generic(struct bt_data *bt_data, struct wireless_ctrl *ctrl_data) {
    struct wiiu_map *map = (struct wiiu_map *)bt_data->base.input;
    struct ctrl_meta *meta = bt_data->raw_src_mappings[PAD].meta;

    TESTS_CMDS_LOG("\"wireless_input\": {\"report_id\": %ld, \"axes\": [%u, %u, %u, %u], \"btns\": %lu},\n",
        bt_data->base.report_id, map->axes[wiiu_axes_idx[0]], map->axes[wiiu_axes_idx[1]],
        map->axes[wiiu_axes_idx[2]], map->axes[wiiu_axes_idx[3]], map->buttons);

    memset((void *)ctrl_data, 0, sizeof(*ctrl_data));

    ctrl_data->mask = (uint32_t *)wiiu_mask;
    ctrl_data->desc = (uint32_t *)wiiu_desc;

    for (uint32_t i = 0; i < ARRAY_SIZE(generic_btns_mask); i++) {
        if (~map->buttons & wiiu_btns_mask[i]) {
            ctrl_data->btns[0].value |= generic_btns_mask[i];
        }
    }

    if (!atomic_test_bit(&bt_data->base.flags[PAD], BT_INIT)) {
        memcpy(meta, wiiu_axes_meta, sizeof(wiiu_axes_meta));
        bt_mon_log(false, "%s: axes_cal: [", __FUNCTION__);
        for (uint32_t i = 0; i < WIIU_AXES_MAX; i++) {
            meta[i].abs_max *= MAX_PULL_BACK;
            meta[i].abs_min *= MAX_PULL_BACK;
            bt_data->base.axes_cal[i] = -(map->axes[wiiu_axes_idx[i]] - wiiu_axes_meta[i].neutral);
            if (i) {
                bt_mon_log(false, ", ");
            }
            bt_mon_log(false, "%d", bt_data->base.axes_cal[i]);
        }
        atomic_set_bit(&bt_data->base.flags[PAD], BT_INIT);
        bt_mon_log(true, "]");
    }

    for (uint32_t i = 0; i < WIIU_AXES_MAX; i++) {
        ctrl_data->axes[i].meta = &meta[i];
        ctrl_data->axes[i].value = map->axes[wiiu_axes_idx[i]] - wiiu_axes_meta[i].neutral + bt_data->base.axes_cal[i];
    }

    return 0;
}

static int32_t wiig_to_generic(struct bt_data *bt_data, struct wireless_ctrl *ctrl_data) {
    const uint8_t *ext = wii_ext_payload(bt_data, 6u);
    struct ctrl_meta *meta = bt_data->raw_src_mappings[PAD].meta;
    if (ext == NULL) {
        return -1;
    }
    const uint16_t core = wii_core_buttons(bt_data);
    const uint8_t axes[3] = {
        (uint8_t)(ext[0] & 0x3Fu),
        (uint8_t)(ext[1] & 0x3Fu),
        (uint8_t)(ext[3] & 0x1Fu),
    };
    const uint8_t b4 = (uint8_t)(~ext[4]);
    const uint8_t b5 = (uint8_t)(~ext[5]);

    memset((void *)ctrl_data, 0, sizeof(*ctrl_data));
    ctrl_data->mask = (uint32_t *)wiig_mask;
    ctrl_data->desc = (uint32_t *)wiig_desc;

    if (!atomic_test_bit(&bt_data->base.flags[PAD], BT_INIT)) {
        memcpy(meta, wiig_axes_meta, sizeof(wiig_axes_meta));
        for (uint32_t i = 0; i < 3u; i++) {
            meta[i].abs_max *= MAX_PULL_BACK;
            meta[i].abs_min *= MAX_PULL_BACK;
            bt_data->base.axes_cal[i] = -(int32_t)(axes[i] - wiig_axes_meta[i].neutral);
        }
        atomic_set_bit(&bt_data->base.flags[PAD], BT_INIT);
    }

    if ((b5 & 0x01u) || (core & BIT(WII_CORE_D_UP))) ctrl_data->btns[0].value |= BIT(PAD_LD_UP);
    if ((b4 & 0x40u) || (core & BIT(WII_CORE_D_DOWN))) ctrl_data->btns[0].value |= BIT(PAD_LD_DOWN);
    if (core & BIT(WII_CORE_D_LEFT)) ctrl_data->btns[0].value |= BIT(PAD_LD_LEFT);
    if (core & BIT(WII_CORE_D_RIGHT)) ctrl_data->btns[0].value |= BIT(PAD_LD_RIGHT);
    if (b5 & 0x10u) ctrl_data->btns[0].value |= BIT(PAD_RB_DOWN);   /* Green -> A */
    if (b5 & 0x40u) ctrl_data->btns[0].value |= BIT(PAD_RB_RIGHT);  /* Red -> B */
    if (b5 & 0x08u) ctrl_data->btns[0].value |= BIT(PAD_RB_UP);     /* Yellow -> Y */
    if (b5 & 0x20u) ctrl_data->btns[0].value |= BIT(PAD_RB_LEFT);   /* Blue -> X */
    if (b5 & 0x80u) ctrl_data->btns[0].value |= BIT(PAD_LS);        /* Orange -> L1 */
    if ((b4 & 0x04u) || (core & BIT(WII_CORE_PLUS))) ctrl_data->btns[0].value |= BIT(PAD_MM);
    if ((b4 & 0x10u) || (core & BIT(WII_CORE_MINUS))) ctrl_data->btns[0].value |= BIT(PAD_MS);
    if (core & BIT(WII_CORE_HOME)) ctrl_data->btns[0].value |= BIT(PAD_MT);

    for (uint32_t i = 0; i < 3u; i++) {
        ctrl_data->axes[i].meta = &meta[i];
        ctrl_data->axes[i].value = axes[i] - wiig_axes_meta[i].neutral + bt_data->base.axes_cal[i];
    }
    return 0;
}

static int32_t wiid_to_generic(struct bt_data *bt_data, struct wireless_ctrl *ctrl_data) {
    const uint8_t *ext = wii_ext_payload(bt_data, 6u);
    struct ctrl_meta *meta = bt_data->raw_src_mappings[PAD].meta;
    if (ext == NULL) {
        return -1;
    }
    const uint16_t core = wii_core_buttons(bt_data);
    const uint8_t axes[2] = {
        (uint8_t)(ext[0] & 0x3Fu),
        (uint8_t)(ext[1] & 0x3Fu),
    };
    const uint8_t b4 = (uint8_t)(~ext[4]);
    const uint8_t b5 = (uint8_t)(~ext[5]);

    memset((void *)ctrl_data, 0, sizeof(*ctrl_data));
    ctrl_data->mask = (uint32_t *)wiid_mask;
    ctrl_data->desc = (uint32_t *)wiid_desc;

    if (!atomic_test_bit(&bt_data->base.flags[PAD], BT_INIT)) {
        memcpy(meta, wiig_axes_meta, sizeof(struct ctrl_meta) * 2u);
        for (uint32_t i = 0; i < 2u; i++) {
            meta[i].abs_max *= MAX_PULL_BACK;
            meta[i].abs_min *= MAX_PULL_BACK;
            bt_data->base.axes_cal[i] = -(int32_t)(axes[i] - wiig_axes_meta[i].neutral);
        }
        atomic_set_bit(&bt_data->base.flags[PAD], BT_INIT);
    }

    if (b5 & 0x10u) ctrl_data->btns[0].value |= BIT(PAD_RB_DOWN);   /* Green -> A */
    if (b5 & 0x40u) ctrl_data->btns[0].value |= BIT(PAD_RB_RIGHT);  /* Red -> B */
    if (b5 & 0x20u) ctrl_data->btns[0].value |= BIT(PAD_RB_UP);     /* Yellow -> Y */
    if (b5 & 0x08u) ctrl_data->btns[0].value |= BIT(PAD_RB_LEFT);   /* Blue -> X */
    if (b5 & 0x80u) ctrl_data->btns[0].value |= BIT(PAD_RS);        /* Orange -> R1 */
    if (b5 & 0x04u) ctrl_data->btns[0].value |= BIT(PAD_LS);        /* Bass Pedal -> L1 */
    if ((b4 & 0x04u) || (core & BIT(WII_CORE_PLUS))) ctrl_data->btns[0].value |= BIT(PAD_MM);
    if ((b4 & 0x10u) || (core & BIT(WII_CORE_MINUS))) ctrl_data->btns[0].value |= BIT(PAD_MS);
    if (core & BIT(WII_CORE_HOME)) ctrl_data->btns[0].value |= BIT(PAD_MT);

    for (uint32_t i = 0; i < 2u; i++) {
        ctrl_data->axes[i].meta = &meta[i];
        ctrl_data->axes[i].value = axes[i] - wiig_axes_meta[i].neutral + bt_data->base.axes_cal[i];
    }
    return 0;
}

static int32_t wiit_signed_platter(uint8_t mag5, uint8_t sign_bit) {
    return sign_bit ? ((int32_t)mag5 - 32) : (int32_t)mag5;
}

static int32_t wiit_to_generic(struct bt_data *bt_data, struct wireless_ctrl *ctrl_data) {
    const uint8_t *ext = wii_ext_payload(bt_data, 6u);
    struct ctrl_meta *meta = bt_data->raw_src_mappings[PAD].meta;
    if (ext == NULL) {
        return -1;
    }
    const uint16_t core = wii_core_buttons(bt_data);
    const uint8_t sx = (uint8_t)(ext[0] & 0x3Fu);
    const uint8_t sy = (uint8_t)(ext[1] & 0x3Fu);
    const uint8_t crossfader = (uint8_t)((ext[2] & 0x1Eu) >> 1);
    const int32_t left_spin = wiit_signed_platter((uint8_t)(ext[3] & 0x1Fu), (uint8_t)(ext[4] & 0x01u));
    const uint8_t right_mag = (uint8_t)(((ext[0] & 0xC0u) >> 3) |
                                        ((ext[1] & 0xC0u) >> 5) |
                                        ((ext[2] & 0x80u) >> 7));
    const int32_t right_spin = wiit_signed_platter(right_mag, (uint8_t)(ext[2] & 0x01u));
    int32_t spin = left_spin + right_spin;
    if (spin > 31) spin = 31;
    if (spin < -31) spin = -31;

    const uint8_t b4 = (uint8_t)(~ext[4]);
    const uint8_t b5 = (uint8_t)(~ext[5]);

    memset((void *)ctrl_data, 0, sizeof(*ctrl_data));
    ctrl_data->mask = (uint32_t *)wiit_mask;
    ctrl_data->desc = (uint32_t *)wiit_desc;

    if (!atomic_test_bit(&bt_data->base.flags[PAD], BT_INIT)) {
        memcpy(meta, wiit_axes_meta, sizeof(wiit_axes_meta));
        meta[0].abs_max *= MAX_PULL_BACK;
        meta[0].abs_min *= MAX_PULL_BACK;
        meta[1].abs_max *= MAX_PULL_BACK;
        meta[1].abs_min *= MAX_PULL_BACK;
        bt_data->base.axes_cal[0] = -(int32_t)(sx - wiit_axes_meta[0].neutral);
        bt_data->base.axes_cal[1] = -(int32_t)(sy - wiit_axes_meta[1].neutral);
        bt_data->base.axes_cal[2] = 0;
        bt_data->base.axes_cal[3] = 0;
        atomic_set_bit(&bt_data->base.flags[PAD], BT_INIT);
    }

    if ((b5 & 0x08u) || (b5 & 0x20u)) ctrl_data->btns[0].value |= BIT(PAD_RB_DOWN);  /* Green -> A */
    if ((b4 & 0x20u) || (b4 & 0x02u)) ctrl_data->btns[0].value |= BIT(PAD_RB_RIGHT); /* Red -> B */
    if ((b5 & 0x80u) || (b5 & 0x04u)) ctrl_data->btns[0].value |= BIT(PAD_RB_LEFT);  /* Blue -> X */
    if (b5 & 0x10u) ctrl_data->btns[0].value |= BIT(PAD_RB_UP);                      /* Euphoria -> Y */
    if ((b4 & 0x04u) || (core & BIT(WII_CORE_PLUS))) ctrl_data->btns[0].value |= BIT(PAD_MM);
    if ((b4 & 0x10u) || (core & BIT(WII_CORE_MINUS))) ctrl_data->btns[0].value |= BIT(PAD_MS);
    if (core & BIT(WII_CORE_HOME)) ctrl_data->btns[0].value |= BIT(PAD_MT);

    ctrl_data->axes[AXIS_LX].meta = &meta[0];
    ctrl_data->axes[AXIS_LX].value = sx - wiit_axes_meta[0].neutral + bt_data->base.axes_cal[0];
    ctrl_data->axes[AXIS_LY].meta = &meta[1];
    ctrl_data->axes[AXIS_LY].value = sy - wiit_axes_meta[1].neutral + bt_data->base.axes_cal[1];
    ctrl_data->axes[AXIS_RX].meta = &meta[2];
    ctrl_data->axes[AXIS_RX].value = (int32_t)crossfader - wiit_axes_meta[2].neutral;
    ctrl_data->axes[AXIS_RY].meta = &meta[3];
    ctrl_data->axes[AXIS_RY].value = spin;
    return 0;
}

static int32_t wiib_to_generic(struct bt_data *bt_data, struct wireless_ctrl *ctrl_data) {
    const uint8_t *ext = wii_ext_payload(bt_data, 8u);
    struct ctrl_meta *meta = bt_data->raw_src_mappings[PAD].meta;
    if (ext == NULL) {
        return -1;
    }
    const uint16_t core = wii_core_buttons(bt_data);
    const int32_t tr = (int32_t)(((uint16_t)ext[0] << 8) | ext[1]);
    const int32_t br = (int32_t)(((uint16_t)ext[2] << 8) | ext[3]);
    const int32_t tl = (int32_t)(((uint16_t)ext[4] << 8) | ext[5]);
    const int32_t bl = (int32_t)(((uint16_t)ext[6] << 8) | ext[7]);

    memset((void *)ctrl_data, 0, sizeof(*ctrl_data));
    ctrl_data->mask = (uint32_t *)wiib_mask;
    ctrl_data->desc = (uint32_t *)wiib_desc;

    if (!atomic_test_bit(&bt_data->base.flags[PAD], BT_INIT)) {
        memcpy(meta, wiib_axes_meta, sizeof(wiib_axes_meta));
        bt_data->base.axes_cal[0] = tr;
        bt_data->base.axes_cal[1] = br;
        bt_data->base.axes_cal[2] = tl;
        bt_data->base.axes_cal[3] = bl;
        atomic_set_bit(&bt_data->base.flags[PAD], BT_INIT);
    }

    int32_t dtr = tr - bt_data->base.axes_cal[0];
    int32_t dbr = br - bt_data->base.axes_cal[1];
    int32_t dtl = tl - bt_data->base.axes_cal[2];
    int32_t dbl = bl - bt_data->base.axes_cal[3];
    if (dtr < 0) dtr = 0;
    if (dbr < 0) dbr = 0;
    if (dtl < 0) dtl = 0;
    if (dbl < 0) dbl = 0;

    const int32_t total = dtr + dbr + dtl + dbl;
    int32_t bx = 0;
    int32_t by = 0;
    if (total >= 200) {
        bx = ((dtr + dbr) - (dtl + dbl)) * 1000 / total;
        /* Forward lean -> negative Y (Up); backward lean -> positive Y (Down). */
        by = ((dbl + dbr) - (dtl + dtr)) * 1000 / total;
    }

    if (core & BIT(WII_CORE_A)) {
        ctrl_data->btns[0].value |= BIT(PAD_RB_DOWN);
    }

    ctrl_data->axes[AXIS_LX].meta = &meta[0];
    ctrl_data->axes[AXIS_LX].value = bx;
    ctrl_data->axes[AXIS_LY].meta = &meta[1];
    ctrl_data->axes[AXIS_LY].value = by;
    return 0;
}

int32_t wii_to_generic(struct bt_data *bt_data, struct wireless_ctrl *ctrl_data) {
    switch (bt_data->base.pids->subtype) {
#ifdef ADAPT_WII_MOTIONPLUS_TEST
        case BT_WII_MOTION_PLUS_NUNCHUK:
#endif
        case BT_WII_NUNCHUCK:
            return wiin_to_generic(bt_data, ctrl_data);
        case BT_WII_CLASSIC:
        case BT_WII_CLASSIC_PRO:
            return wiic_to_generic(bt_data, ctrl_data);
        case BT_WII_CLASSIC_8BIT:
        case BT_WII_CLASSIC_PRO_8BIT:
            return wiic_8bit_to_generic(bt_data, ctrl_data);
        case BT_WIIU_PRO:
            return wiiu_to_generic(bt_data, ctrl_data);
        case BT_WII_GUITAR:
            return wiig_to_generic(bt_data, ctrl_data);
        case BT_WII_DRUMS:
            return wiid_to_generic(bt_data, ctrl_data);
        case BT_WII_TURNTABLE:
            return wiit_to_generic(bt_data, ctrl_data);
        case BT_WII_BALANCE_BOARD:
            return wiib_to_generic(bt_data, ctrl_data);
        default:
            return wiimote_to_generic(bt_data, ctrl_data);
    }
}

bool wii_fb_from_generic(struct generic_fb *fb_data, struct bt_data *bt_data) {
    struct bt_hidp_wii_conf *set_conf = (struct bt_hidp_wii_conf *)bt_data->base.output;
    uint8_t cur_val = set_conf->conf;

    switch (fb_data->type) {
        case FB_TYPE_RUMBLE:
            if (fb_data->state) {
                set_conf->conf |= 0x01;
            }
            else {
                set_conf->conf &= ~0x01;
            }
            break;
        case FB_TYPE_PLAYER_LED:
            set_conf->conf &= 0x0F;
            if (fb_data->led != FB_PLAYER_LED_OFF) {
                set_conf->conf |= (led_dev_id_map[bt_data->base.pids->out_idx] << 4);
            }
            break;
    }
    return (cur_val != set_conf->conf);
}
