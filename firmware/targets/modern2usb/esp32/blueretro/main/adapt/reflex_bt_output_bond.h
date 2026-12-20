#pragma once

#include <stdbool.h>
#include <stdint.h>

struct AdaptBtOutputBond {
  uint8_t peer_addr_type;
  uint8_t peer_addr[6];
  uint8_t ltk[16];
  uint8_t rand[8];
  uint16_t ediv;
  uint8_t input_notify_enabled;
  uint8_t is_classic;
};

bool adapt_bt_output_bond_load(AdaptBtOutputBond* bond);
bool adapt_bt_output_bond_save(const AdaptBtOutputBond* bond);
bool adapt_bt_output_bond_forget(void);
