#include "reflex_bt_sony_association.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "esp32_spi_protocol.h"
#include "../../../reflex/main/adapt_byte_rules.h"
#include "../../../reflex/main/adapt_checksum.h"

#if defined(ADAPT_BT_SONY_ASSOCIATION_STORE_TEST_HOOKS)
extern "C" bool adapt_bt_sony_association_store_test_should_fail(
    uint8_t slot, uint8_t phase);
#endif

namespace {

constexpr uint32_t kStoreMagic = 0x41534252u;  // "RBSA"
constexpr uint8_t kStoreVersion = 1;
constexpr uint8_t kStoreFlagForgotten = 1u << 0;
constexpr uint8_t kEntryCount = 3;
#if defined(ADAPT_BT_SONY_ASSOCIATION_STORE_TEST_HOOKS)
constexpr uint8_t kStoreTestFailureWrite = 1;
constexpr uint8_t kStoreTestFailureFlush = 2;
#endif
#ifndef ADAPT_BT_SONY_ASSOCIATION_DIRECTORY
#define ADAPT_BT_SONY_ASSOCIATION_DIRECTORY "/fs"
#endif
constexpr const char* kStoreFiles[] = {
    ADAPT_BT_SONY_ASSOCIATION_DIRECTORY "/bt_sony_assoc0.bin",
    ADAPT_BT_SONY_ASSOCIATION_DIRECTORY "/bt_sony_assoc1.bin",
};

struct __attribute__((packed)) AssociationEntry {
  uint8_t console;
  uint8_t flags;
  uint8_t reserved[2];
  uint8_t host_address[6];
  uint8_t local_address[6];
  uint8_t link_key[16];
};
static_assert(sizeof(AssociationEntry) == 32,
              "Sony association entry layout changed");

struct __attribute__((packed)) AssociationRecord {
  uint32_t magic;
  uint8_t version;
  uint8_t flags;
  uint8_t last_console;
  uint8_t reserved;
  uint32_t generation;
  AssociationEntry entries[kEntryCount];
  uint16_t crc16;
};
static_assert(sizeof(AssociationRecord) == 110,
              "Sony association record layout changed");

uint16_t crc16CcittFalse(const uint8_t* data, size_t length) {
  return adapt_checksum::crc16CcittFalse(data, length);
}

bool bytesZero(const uint8_t* data, size_t length) {
  return adapt_bytes::zero(data, length);
}

bool bytesUsable(const uint8_t* data, size_t length) {
  return adapt_bytes::usable(data, length);
}

bool consoleValid(uint8_t console) {
  return console >= ESP32_SPI_SONY_ASSOCIATION_PS3 &&
      console <= ESP32_SPI_SONY_ASSOCIATION_PS5;
}

bool associationValid(const AdaptBtSonyAssociation& association) {
  if (!consoleValid(association.console) ||
      (association.flags &
       ~ESP32_SPI_SONY_ASSOCIATION_HAS_LINK_KEY) != 0 ||
      !bytesUsable(association.host_address,
                   sizeof(association.host_address)) ||
      !bytesUsable(association.local_address,
                   sizeof(association.local_address))) {
    return false;
  }
  const bool hasLinkKey =
      (association.flags & ESP32_SPI_SONY_ASSOCIATION_HAS_LINK_KEY) != 0;
  if (association.console == ESP32_SPI_SONY_ASSOCIATION_PS3) {
    return !hasLinkKey &&
        bytesZero(association.link_key, sizeof(association.link_key));
  }
  return hasLinkKey &&
      bytesUsable(association.link_key, sizeof(association.link_key));
}

bool entryZero(const AssociationEntry& entry) {
  return bytesZero(reinterpret_cast<const uint8_t*>(&entry), sizeof(entry));
}

bool recordForgotten(const AssociationRecord& record) {
  return record.version == kStoreVersion &&
      (record.flags & kStoreFlagForgotten) != 0;
}

bool recordValid(const AssociationRecord& record) {
  if (record.magic != kStoreMagic || record.version != kStoreVersion ||
      (record.flags & ~kStoreFlagForgotten) != 0 ||
      record.reserved != 0 ||
      record.crc16 != crc16CcittFalse(
          reinterpret_cast<const uint8_t*>(&record),
          sizeof(record) - sizeof(record.crc16))) {
    return false;
  }
  if (recordForgotten(record)) {
    if (record.flags != kStoreFlagForgotten ||
        record.last_console != ESP32_SPI_SONY_ASSOCIATION_NONE) {
      return false;
    }
    for (const AssociationEntry& entry : record.entries) {
      if (!entryZero(entry)) return false;
    }
    return true;
  }
  if (record.flags != 0 || !consoleValid(record.last_console)) return false;

  bool hasEntry = false;
  for (uint8_t index = 0; index < kEntryCount; ++index) {
    const AssociationEntry& entry = record.entries[index];
    if (entry.console == ESP32_SPI_SONY_ASSOCIATION_NONE) {
      if (!entryZero(entry)) return false;
      continue;
    }
    AdaptBtSonyAssociation association = {};
    association.console = entry.console;
    association.flags = entry.flags;
    memcpy(association.host_address, entry.host_address,
           sizeof(association.host_address));
    memcpy(association.local_address, entry.local_address,
           sizeof(association.local_address));
    memcpy(association.link_key, entry.link_key,
           sizeof(association.link_key));
    if (entry.console != static_cast<uint8_t>(index + 1u) ||
        entry.reserved[0] != 0 || entry.reserved[1] != 0 ||
        !associationValid(association)) {
      return false;
    }
    hasEntry = true;
  }
  const uint8_t lastIndex = static_cast<uint8_t>(record.last_console - 1u);
  return hasEntry && record.entries[lastIndex].console == record.last_console;
}

bool readRecord(uint8_t slot, AssociationRecord* record) {
  if (slot >= 2 || record == nullptr) return false;
  FILE* file = fopen(kStoreFiles[slot], "rb");
  if (file == nullptr) return false;
  const bool complete = fread(record, sizeof(*record), 1, file) == 1;
  const int trailing = complete ? fgetc(file) : EOF;
  fclose(file);
  return complete && trailing == EOF && recordValid(*record);
}

int newestRecord(const AssociationRecord records[2], const bool valid[2]) {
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

bool writeRecord(uint8_t slot, const AssociationRecord& record) {
  if (slot >= 2) return false;
  FILE* file = fopen(kStoreFiles[slot], "wb");
  if (file == nullptr) return false;
#if defined(ADAPT_BT_SONY_ASSOCIATION_STORE_TEST_HOOKS)
  const bool failWrite =
      adapt_bt_sony_association_store_test_should_fail(
          slot, kStoreTestFailureWrite);
#else
  constexpr bool failWrite = false;
#endif
  const bool written = !failWrite &&
      fwrite(&record, sizeof(record), 1, file) == 1;
#if defined(ADAPT_BT_SONY_ASSOCIATION_STORE_TEST_HOOKS)
  const bool failFlush = written &&
      adapt_bt_sony_association_store_test_should_fail(
          slot, kStoreTestFailureFlush);
#else
  constexpr bool failFlush = false;
#endif
  const bool flushed = written && !failFlush && fflush(file) == 0;
  const bool synced = flushed && fsync(fileno(file)) == 0;
  const bool closed = fclose(file) == 0;
  if (!written || !flushed || !synced || !closed) return false;

  AssociationRecord verified = {};
  return readRecord(slot, &verified) &&
      memcmp(&verified, &record, sizeof(record)) == 0;
}

AssociationRecord forgottenRecord(uint32_t generation) {
  AssociationRecord record = {};
  record.magic = kStoreMagic;
  record.version = kStoreVersion;
  record.flags = kStoreFlagForgotten;
  record.generation = generation;
  record.crc16 = crc16CcittFalse(
      reinterpret_cast<const uint8_t*>(&record),
      sizeof(record) - sizeof(record.crc16));
  return record;
}

void copyEntry(const AssociationEntry& entry,
               AdaptBtSonyAssociation* association) {
  *association = {};
  association->console = entry.console;
  association->flags = entry.flags;
  memcpy(association->host_address, entry.host_address,
         sizeof(association->host_address));
  memcpy(association->local_address, entry.local_address,
         sizeof(association->local_address));
  memcpy(association->link_key, entry.link_key,
         sizeof(association->link_key));
}

bool loadActiveRecord(AssociationRecord* record) {
  if (record == nullptr) return false;
  AssociationRecord records[2] = {};
  const bool valid[2] = {
      readRecord(0, &records[0]),
      readRecord(1, &records[1]),
  };
  const int newest = newestRecord(records, valid);
  if (newest < 0 || recordForgotten(records[newest])) return false;
  *record = records[newest];
  return true;
}

}  // namespace

bool adapt_bt_sony_association_store(
    const AdaptBtSonyAssociation* association) {
  if (association == nullptr || !associationValid(*association)) return false;

  AssociationRecord records[2] = {};
  const bool valid[2] = {
      readRecord(0, &records[0]),
      readRecord(1, &records[1]),
  };
  const int newest = newestRecord(records, valid);
  AssociationRecord next = {};
  if (newest >= 0 && !recordForgotten(records[newest])) {
    next = records[newest];
  } else {
    next.magic = kStoreMagic;
    next.version = kStoreVersion;
  }

  const uint8_t entryIndex = static_cast<uint8_t>(association->console - 1u);
  AssociationEntry replacement = {};
  replacement.console = association->console;
  replacement.flags = association->flags;
  memcpy(replacement.host_address, association->host_address,
         sizeof(replacement.host_address));
  memcpy(replacement.local_address, association->local_address,
         sizeof(replacement.local_address));
  memcpy(replacement.link_key, association->link_key,
         sizeof(replacement.link_key));

  if (next.last_console == association->console &&
      memcmp(&next.entries[entryIndex], &replacement,
             sizeof(replacement)) == 0) {
    return true;  // Repeated SPI delivery must not consume flash endurance.
  }

  next.flags = 0;
  next.last_console = association->console;
  next.reserved = 0;
  next.generation = newest < 0 ? 1u : records[newest].generation + 1u;
  next.entries[entryIndex] = replacement;
  next.crc16 = crc16CcittFalse(
      reinterpret_cast<const uint8_t*>(&next),
      sizeof(next) - sizeof(next.crc16));
  const uint8_t target = newest == 0 ? 1 : 0;
  return writeRecord(target, next);
}

bool adapt_bt_sony_association_load(
    uint8_t console, AdaptBtSonyAssociation* association) {
  if (!consoleValid(console) || association == nullptr) return false;
  *association = {};
  AssociationRecord record = {};
  if (!loadActiveRecord(&record)) return false;
  const AssociationEntry& entry = record.entries[console - 1u];
  if (entry.console != console) return false;
  copyEntry(entry, association);
  return true;
}

bool adapt_bt_sony_association_load_last(
    AdaptBtSonyAssociation* association) {
  if (association == nullptr) return false;
  *association = {};
  AssociationRecord record = {};
  if (!loadActiveRecord(&record)) return false;
  copyEntry(record.entries[record.last_console - 1u], association);
  return true;
}

bool adapt_bt_sony_association_forget_all(void) {
  AssociationRecord records[2] = {};
  const bool valid[2] = {
      readRecord(0, &records[0]),
      readRecord(1, &records[1]),
  };
  const int newest = newestRecord(records, valid);
  if (newest >= 0 && recordForgotten(records[newest])) {
    const uint8_t other = static_cast<uint8_t>(newest ^ 1);
    if (valid[other] && recordForgotten(records[other])) return true;
    return writeRecord(
        other, forgottenRecord(records[newest].generation + 1u));
  }

  const uint8_t first = newest == 0 ? 1 : 0;
  const uint8_t second = first == 0 ? 1 : 0;
  const uint32_t generation =
      newest < 0 ? 1u : records[newest].generation + 1u;
  const bool firstSaved = writeRecord(first, forgottenRecord(generation));
  const bool secondSaved = writeRecord(
      second, forgottenRecord(generation + 1u));
  return firstSaved && secondSaved;
}
