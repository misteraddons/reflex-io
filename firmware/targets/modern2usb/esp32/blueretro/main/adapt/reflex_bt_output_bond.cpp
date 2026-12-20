#include "reflex_bt_output_bond.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "../../../reflex/main/adapt_checksum.h"

#if defined(ADAPT_BT_OUTPUT_BOND_STORE_TEST_HOOKS)
extern "C" bool adapt_bt_output_bond_store_test_should_fail(
    uint8_t slot, uint8_t phase);
#endif

namespace {

constexpr uint32_t kBondMagic = 0x424F4252u;  // "RBOB"
constexpr uint8_t kBondVersionLegacy = 1;
constexpr uint8_t kBondVersionSubscription = 2;
constexpr uint8_t kBondVersion = 3;
constexpr uint8_t kBondFlagInputNotifyEnabled = 1u << 0;
constexpr uint8_t kBondFlagForgotten = 1u << 1;
constexpr uint8_t kBondFlagClassic = 1u << 2;
#if defined(ADAPT_BT_OUTPUT_BOND_STORE_TEST_HOOKS)
constexpr uint8_t kStoreTestFailureWrite = 1;
constexpr uint8_t kStoreTestFailureFlush = 2;
#endif
#ifndef ADAPT_BT_OUTPUT_BOND_DIRECTORY
#define ADAPT_BT_OUTPUT_BOND_DIRECTORY "/fs"
#endif
constexpr const char* kBondFiles[] = {
    ADAPT_BT_OUTPUT_BOND_DIRECTORY "/bt_output_bond0.bin",
    ADAPT_BT_OUTPUT_BOND_DIRECTORY "/bt_output_bond1.bin",
};

struct __attribute__((packed)) BondRecord {
  uint32_t magic;
  uint8_t version;
  uint8_t peer_addr_type;
  uint8_t flags;
  uint8_t reserved;
  uint32_t generation;
  uint8_t peer_addr[6];
  uint8_t ltk[16];
  uint8_t rand[8];
  uint16_t ediv;
  uint16_t crc16;
};
static_assert(sizeof(BondRecord) == 46, "Output bond record layout changed");

uint16_t crc16CcittFalse(const uint8_t* data, size_t length) {
  return adapt_checksum::crc16CcittFalse(data, length);
}

bool addressValid(const uint8_t address[6]) {
  uint8_t any = 0;
  for (uint8_t i = 0; i < 6; ++i) any |= address[i];
  return any != 0;
}

bool bytesZero(const uint8_t* data, size_t length) {
  uint8_t any = 0;
  for (size_t i = 0; i < length; ++i) any |= data[i];
  return any == 0;
}

bool recordForgotten(const BondRecord& record) {
  return record.version == kBondVersion &&
      (record.flags & kBondFlagForgotten) != 0;
}

bool recordValid(const BondRecord& record) {
  if (record.magic != kBondMagic ||
      (record.version != kBondVersionLegacy &&
       record.version != kBondVersionSubscription &&
       record.version != kBondVersion)) {
    return false;
  }
  if (record.version == kBondVersionSubscription &&
      (record.flags & ~kBondFlagInputNotifyEnabled) != 0) {
    return false;
  }
  if (record.version == kBondVersion &&
      (record.flags &
       ~(kBondFlagInputNotifyEnabled | kBondFlagForgotten |
         kBondFlagClassic)) != 0) {
    return false;
  }
  if (recordForgotten(record)) {
    if (record.flags != kBondFlagForgotten ||
        record.peer_addr_type != 0 || record.ediv != 0 ||
        !bytesZero(record.peer_addr, sizeof(record.peer_addr)) ||
        !bytesZero(record.ltk, sizeof(record.ltk)) ||
        !bytesZero(record.rand, sizeof(record.rand))) {
      return false;
    }
  } else if (!addressValid(record.peer_addr)) {
    return false;
  }
  return record.crc16 == crc16CcittFalse(
      reinterpret_cast<const uint8_t*>(&record),
      sizeof(record) - sizeof(record.crc16));
}

bool readRecord(uint8_t slot, BondRecord* record) {
  if (slot >= 2 || record == nullptr) return false;
  FILE* file = fopen(kBondFiles[slot], "rb");
  if (file == nullptr) return false;
  const bool complete = fread(record, sizeof(*record), 1, file) == 1;
  const int trailing = complete ? fgetc(file) : EOF;
  fclose(file);
  return complete && trailing == EOF && recordValid(*record);
}

int newestRecord(const BondRecord records[2], const bool valid[2]) {
  if (valid[0] && valid[1]) {
    return static_cast<int32_t>(
               records[1].generation - records[0].generation) > 0
        ? 1
        : 0;
  }
  if (valid[0]) return 0;
  if (valid[1]) return 1;
  return -1;
}

void copyPayload(const BondRecord& record, AdaptBtOutputBond* bond) {
  bond->peer_addr_type = record.peer_addr_type;
  memcpy(bond->peer_addr, record.peer_addr, sizeof(bond->peer_addr));
  memcpy(bond->ltk, record.ltk, sizeof(bond->ltk));
  memcpy(bond->rand, record.rand, sizeof(bond->rand));
  bond->ediv = record.ediv;
  // Version 1 did not store CCCD state. Migrate it as subscribed for
  // compatibility with Windows' cached HOGP subscription; otherwise a bonded
  // reconnect can remain secure while silently suppressing every input report.
  bond->input_notify_enabled =
      record.version == kBondVersionLegacy ||
      (record.flags & kBondFlagInputNotifyEnabled) != 0;
  bond->is_classic =
      (record.version == kBondVersion &&
       (record.flags & kBondFlagClassic) != 0) ? 1 : 0;
}

bool writeRecord(uint8_t slot, const BondRecord& record) {
  if (slot >= 2) return false;
  FILE* file = fopen(kBondFiles[slot], "wb");
  if (file == nullptr) return false;
#if defined(ADAPT_BT_OUTPUT_BOND_STORE_TEST_HOOKS)
  const bool failWrite = adapt_bt_output_bond_store_test_should_fail(
      slot, kStoreTestFailureWrite);
#else
  constexpr bool failWrite = false;
#endif
  const bool written = !failWrite &&
      fwrite(&record, sizeof(record), 1, file) == 1;
#if defined(ADAPT_BT_OUTPUT_BOND_STORE_TEST_HOOKS)
  const bool failFlush = written &&
      adapt_bt_output_bond_store_test_should_fail(
          slot, kStoreTestFailureFlush);
#else
  constexpr bool failFlush = false;
#endif
  const bool flushed = written && !failFlush && fflush(file) == 0;
  const bool synced = flushed && fsync(fileno(file)) == 0;
  const bool closed = fclose(file) == 0;
  if (!written || !flushed || !synced || !closed) return false;

  BondRecord verified = {};
  return readRecord(slot, &verified) &&
      memcmp(&verified, &record, sizeof(record)) == 0;
}

BondRecord forgottenRecord(uint32_t generation) {
  BondRecord record = {};
  record.magic = kBondMagic;
  record.version = kBondVersion;
  record.flags = kBondFlagForgotten;
  record.generation = generation;
  record.crc16 = crc16CcittFalse(
      reinterpret_cast<const uint8_t*>(&record),
      sizeof(record) - sizeof(record.crc16));
  return record;
}

}  // namespace

bool adapt_bt_output_bond_load(AdaptBtOutputBond* bond) {
  if (bond == nullptr) return false;
  *bond = {};
  BondRecord records[2] = {};
  const bool valid[2] = {
      readRecord(0, &records[0]),
      readRecord(1, &records[1]),
  };
  const int newest = newestRecord(records, valid);
  if (newest < 0 || recordForgotten(records[newest])) return false;
  copyPayload(records[newest], bond);
  return true;
}

bool adapt_bt_output_bond_save(const AdaptBtOutputBond* bond) {
  if (bond == nullptr || !addressValid(bond->peer_addr)) return false;

  BondRecord records[2] = {};
  const bool valid[2] = {
      readRecord(0, &records[0]),
      readRecord(1, &records[1]),
  };
  const int newest = newestRecord(records, valid);
  const uint8_t target = newest == 0 ? 1 : 0;
  const uint32_t generation =
      newest < 0 ? 1u : records[newest].generation + 1u;

  BondRecord next = {};
  next.magic = kBondMagic;
  next.version = kBondVersion;
  next.peer_addr_type = bond->peer_addr_type;
  if (bond->input_notify_enabled) {
    next.flags |= kBondFlagInputNotifyEnabled;
  }
  if (bond->is_classic) {
    next.flags |= kBondFlagClassic;
  }
  next.generation = generation;
  memcpy(next.peer_addr, bond->peer_addr, sizeof(next.peer_addr));
  memcpy(next.ltk, bond->ltk, sizeof(next.ltk));
  memcpy(next.rand, bond->rand, sizeof(next.rand));
  next.ediv = bond->ediv;
  next.crc16 = crc16CcittFalse(
      reinterpret_cast<const uint8_t*>(&next),
      sizeof(next) - sizeof(next.crc16));

  return writeRecord(target, next);
}

bool adapt_bt_output_bond_forget(void) {
  BondRecord records[2] = {};
  const bool valid[2] = {
      readRecord(0, &records[0]),
      readRecord(1, &records[1]),
  };
  const int newest = newestRecord(records, valid);
  if (newest >= 0 && recordForgotten(records[newest])) {
    const uint8_t other = static_cast<uint8_t>(newest ^ 1);
    if (valid[other] && recordForgotten(records[other])) return true;
    // A prior attempt may have published only one durable tombstone. Repair
    // the redundant slot on retry instead of treating that partial state as
    // fully complete.
    return writeRecord(
        other, forgottenRecord(records[newest].generation + 1u));
  }

  const uint8_t first = newest == 0 ? 1 : 0;
  const uint8_t second = first == 0 ? 1 : 0;
  const uint32_t generation =
      newest < 0 ? 1u : records[newest].generation + 1u;

  // Forget is a durable state transition, not two file deletions. Write a
  // newer tombstone to both A/B slots so a reset between writes, a failed
  // unlink, or later corruption of one slot cannot resurrect an older key.
  const bool firstSaved = writeRecord(first, forgottenRecord(generation));
  const bool secondSaved = writeRecord(
      second, forgottenRecord(generation + 1u));
  return firstSaved && secondSaved;
}
