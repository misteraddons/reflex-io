#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Durable storage for BlueRetro's fixed-size Classic and LE link-key tables.
//
// Each table lives in two generation files (`<name>_a.bin`, `<name>_b.bin`),
// each a header with a generation number and a CRC-32 over the payload. A
// save writes the slot that does not hold the newest valid generation, reads
// it back, then mirrors the same payload into the other slot. A power cut
// therefore leaves either the previous table or the new one, never a
// truncated table, and a forgotten key cannot come back from the older slot.
//
// The original single file (`/fs/linkkeys.bin`, `/fs/le_linkkeys.bin`) is
// migrated on first boot and then kept as a compatibility copy, written
// before the generations on every save, so an older ESP32 image still finds
// its bonds after a downgrade. Each generation records the length and CRC-32
// the copy had when it was written. A complete copy that differs from the
// newest generation and from that record (an older image changed it) is
// adopted. A torn copy, or one a failed write left unchanged, is rewritten.
// A truncated original with no generations keeps its whole entries.
enum AdaptBtKeyStoreId {
  ADAPT_BT_KEY_STORE_CLASSIC = 0,
  ADAPT_BT_KEY_STORE_LE = 1,
};

enum AdaptBtKeyStoreLoadResult {
  ADAPT_BT_KEY_STORE_LOADED = 0,
  ADAPT_BT_KEY_STORE_MIGRATED = 1,
  ADAPT_BT_KEY_STORE_PARTIAL = 2,
  ADAPT_BT_KEY_STORE_EMPTY = 3,
  ADAPT_BT_KEY_STORE_FAILED = 4,
};

// `table` receives the newest valid generation, or zeros when there is none.
// `prefix_size` and `entry_size` describe the table so a truncated original
// file can keep its whole entries. The result is also logged.
enum AdaptBtKeyStoreLoadResult adapt_bt_key_store_load(
    enum AdaptBtKeyStoreId id, void* table, size_t size,
    size_t prefix_size, size_t entry_size);

// True once the new table is durable in at least one verified slot.
bool adapt_bt_key_store_save(
    enum AdaptBtKeyStoreId id, const void* table, size_t size);

const char* adapt_bt_key_store_result_name(
    enum AdaptBtKeyStoreLoadResult result);

#ifdef __cplusplus
}
#endif
