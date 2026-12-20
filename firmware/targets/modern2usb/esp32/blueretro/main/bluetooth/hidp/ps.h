/* Changed by MiSTer Addons from upstream BlueRetro; see UPSTREAM.md.
 * Copyright (c) 2019-2024, Jacques Gagnon
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _BT_HIDP_PS_H_
#define _BT_HIDP_PS_H_

#include <stddef.h>

#include "hidp.h"

#define BT_HIDP_HID_STATUS 0x01
#define BT_HIDP_PS4_STATUS 0x11
#define BT_HIDP_PS5_STATUS 0x31
struct bt_hidp_ps4_status {
    uint8_t data[77];
} __packed;

#define BT_HIDP_PS4_SET_CONF 0x11
struct bt_hidp_ps4_set_conf {
    uint8_t conf0;
    uint8_t tbd0;
    uint8_t conf1;
    uint8_t tbd1[2];
    uint8_t hf_motor_pwr;
    uint8_t lf_motor_pwr;
    union {
        struct {
            uint8_t rgb[3];
            uint8_t led_on_delay;
        };
        uint32_t leds;
    };
    uint8_t led_off_delay;
    uint8_t tbd2[61];
    uint32_t crc;
} __packed;

#define BT_HIDP_PS5_SET_CONF 0x31
struct bt_hidp_ps5_set_conf {
    uint8_t conf0; /* Bluetooth sequence/tag byte. */
    uint8_t tag;   /* Must be 0x10 for a DualSense Bluetooth output report. */
    uint8_t cmd;   /* DualSense common valid_flag0. */
    uint8_t conf1; /* DualSense common valid_flag1. */
    uint8_t hf_motor_pwr;
    uint8_t lf_motor_pwr;
    uint8_t tbd0[4];
    uint8_t mic_led;
    uint8_t tbd1; // Mic/audio mute
    uint8_t r2_trigger_motor_mode;
    uint8_t r2_trigger_start_resistance;
    uint8_t r2_trigger_effect_force;
    uint8_t r2_trigger_range_force;
    uint8_t r2_trigger_near_release_str;
    uint8_t r2_trigger_near_middle_str;
    uint8_t r2_trigger_pressed_str;
    uint8_t tbd2[2];
    uint8_t r2_trigger_actuation_freq;
    uint8_t tbd3;
    uint8_t l2_trigger_motor_mode;
    uint8_t l2_trigger_start_resistance;
    uint8_t l2_trigger_effect_force;
    uint8_t l2_trigger_range_force;
    uint8_t l2_trigger_near_release_str;
    uint8_t l2_trigger_near_middle_str;
    uint8_t l2_trigger_pressed_str;
    uint8_t tbd4[2];
    uint8_t l2_trigger_actuation_freq;
    uint8_t tbd5[5];
    uint8_t l2_haptic_power_level;
    uint8_t tbd6; // Internal speaker volume
    uint8_t valid_flag2;
    uint8_t tbd7[2];
    uint8_t lightbar_setup;
    uint8_t led_brightness;
    uint8_t player_leds;
    uint32_t leds;
    uint8_t tbd8[23];
    uint32_t crc;
} __packed;

#ifdef __cplusplus
static_assert(sizeof(bt_hidp_ps5_set_conf) == 77,
              "DualSense Bluetooth payload must remain 77 bytes");
static_assert(offsetof(bt_hidp_ps5_set_conf, cmd) == 2,
              "DualSense valid_flag0 offset changed");
static_assert(offsetof(bt_hidp_ps5_set_conf, conf1) == 3,
              "DualSense valid_flag1 offset changed");
static_assert(offsetof(bt_hidp_ps5_set_conf, valid_flag2) == 40,
              "DualSense valid_flag2 offset changed");
static_assert(offsetof(bt_hidp_ps5_set_conf, lightbar_setup) == 43,
              "DualSense lightbar setup offset changed");
static_assert(offsetof(bt_hidp_ps5_set_conf, player_leds) == 45,
              "DualSense player LED offset changed");
static_assert(offsetof(bt_hidp_ps5_set_conf, leds) == 46,
              "DualSense RGB offset changed");
#else
_Static_assert(sizeof(struct bt_hidp_ps5_set_conf) == 77,
               "DualSense Bluetooth payload must remain 77 bytes");
_Static_assert(offsetof(struct bt_hidp_ps5_set_conf, cmd) == 2,
               "DualSense valid_flag0 offset changed");
_Static_assert(offsetof(struct bt_hidp_ps5_set_conf, conf1) == 3,
               "DualSense valid_flag1 offset changed");
_Static_assert(offsetof(struct bt_hidp_ps5_set_conf, valid_flag2) == 40,
               "DualSense valid_flag2 offset changed");
_Static_assert(offsetof(struct bt_hidp_ps5_set_conf, lightbar_setup) == 43,
               "DualSense lightbar setup offset changed");
_Static_assert(offsetof(struct bt_hidp_ps5_set_conf, player_leds) == 45,
               "DualSense player LED offset changed");
_Static_assert(offsetof(struct bt_hidp_ps5_set_conf, leds) == 46,
               "DualSense RGB offset changed");
#endif

void bt_hid_cmd_ps_set_conf(struct bt_dev *device, void *report);
void bt_hid_ps_init(struct bt_dev *device);
void bt_hid_ps_hdlr(struct bt_dev *device, struct bt_hci_pkt *bt_hci_acl_pkt, uint32_t len);

#endif /* _BT_HIDP_PS_H_ */
