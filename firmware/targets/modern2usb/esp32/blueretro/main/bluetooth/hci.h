/* Changed by MiSTer Addons from upstream BlueRetro; see UPSTREAM.md.
 * Copyright (c) 2019-2023, Jacques Gagnon
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _BT_HCI_H_
#define _BT_HCI_H_

#include <stdbool.h>
#include <stdint.h>
#include "zephyr/hci.h"

typedef void (*bt_hci_le_cb_t)(struct bt_dev *device, uint8_t *data, uint32_t len);

int32_t bt_hci_init(void);
const char *bt_hci_get_device_name(void);
bool bt_hci_get_local_addr(uint8_t addr[6]);
bool bt_hci_connect_bonded(uint8_t addr[6]);
void bt_hci_start_inquiry(void);
void bt_hci_stop_inquiry(void);
uint32_t bt_hci_get_inquiry(void);
void bt_hci_inquiry_override(uint32_t state);
void bt_hci_set_input_suspended(bool suspended);
bool bt_hci_try_suspend_input_if_idle(void);
void bt_hci_input_event_dispatch_begin(void);
void bt_hci_input_event_dispatch_end(void);
void bt_hci_service_config(void);
void bt_hci_service_input_transition(void);
bool bt_hci_config_ready(void);
bool bt_hci_input_suspend_requested(void);
bool bt_hci_input_suspended(void);
bool bt_hci_input_suspend_transitioning(void);
void bt_hci_prepare_output_mode(void);
void bt_hci_set_output_mode(bool enabled);
void bt_hci_output_radio_task(void);
void bt_hci_service_output_classic(void);
void bt_hci_recover_output_mode(void);
void bt_hci_cancel_input_for_output(struct bt_dev *device);
void bt_hci_disconnect(struct bt_dev *device);
#ifdef ADAPT_BLUERETRO_BRIDGE
bool bt_hci_try_disconnect_input(uint8_t slot, uint32_t generation,
                                 uint16_t handle);
#endif
void bt_hci_sniff_mode(struct bt_dev *device, uint16_t interval);
void bt_hci_exit_sniff_mode(struct bt_dev *device);
void bt_hci_write_link_supervision_timeout(struct bt_dev *device);
void bt_hci_get_le_local_addr(bt_addr_le_t *le_local);
int32_t bt_hci_get_random(struct bt_dev *device, bt_hci_le_cb_t cb);
int32_t bt_hci_get_encrypt(struct bt_dev *device, bt_hci_le_cb_t cb, const uint8_t *key, uint8_t *plaintext);
void bt_hci_start_encryption(uint16_t handle, uint64_t rand, uint16_t ediv, uint8_t *ltk);
void bt_hci_add_to_accept_list(bt_addr_le_t *le_bdaddr);
void bt_hci_le_conn_update(struct hci_cp_le_conn_update *cp);
void bt_hci_evt_hdlr(struct bt_hci_pkt *bt_hci_evt_pkt);

#endif /* _BT_HCI_H_ */
