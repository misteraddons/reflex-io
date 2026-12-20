#pragma once

#include <stdbool.h>
#include <stdint.h>

struct AdaptBtSonyAssociation {
  uint8_t console;
  uint8_t flags;
  uint8_t host_address[6];
  uint8_t local_address[6];
  uint8_t link_key[16];
};

// Stores one association per native Sony persona and records the most recent
// console. These records are staging data only; loading one does not advertise
// or enable a native Bluetooth persona.
bool adapt_bt_sony_association_store(
    const AdaptBtSonyAssociation* association);
bool adapt_bt_sony_association_load(
    uint8_t console, AdaptBtSonyAssociation* association);
bool adapt_bt_sony_association_load_last(
    AdaptBtSonyAssociation* association);
bool adapt_bt_sony_association_forget_all(void);
