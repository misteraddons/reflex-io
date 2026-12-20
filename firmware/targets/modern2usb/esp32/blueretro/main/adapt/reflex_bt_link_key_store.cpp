#include "reflex_bt_link_key_store.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "../../../reflex/main/adapt_checksum.h"

#if defined(ADAPT_BT_KEY_STORE_TEST_HOOKS)
// Host fault injection. Returns 0 to proceed, 1 to lose power after
// `*write_limit` bytes of this mutation, 2 to skip it (power already gone, or
// a failed fopen that leaves the file as it was).
extern "C" int adapt_bt_key_store_test_cut(size_t* write_limit);
#endif

#ifndef ADAPT_BT_KEY_STORE_DIRECTORY
#define ADAPT_BT_KEY_STORE_DIRECTORY "/fs"
#endif

namespace {

constexpr uint32_t kMagic = 0x4B4C4252u;  // "RBLK"
constexpr uint8_t kVersion = 2;
constexpr size_t kMaxTableSize = 0xFFFFu;
constexpr uint32_t kCopyMissing = 0xFFFFFFFFu;

// What the compatibility copy held when a generation was written. A copy that
// still matches it was not changed since, so it is never adopted, even when
// the save could not rewrite it.
struct CopyPrint {
  uint32_t length;
  uint32_t crc32;
};

struct __attribute__((packed)) SlotHeader {
  uint32_t magic;
  uint8_t version;
  uint8_t store_id;
  uint16_t payload_size;
  uint32_t generation;
  uint32_t copy_length;
  uint32_t copy_crc32;
  // CRC-32 over the header bytes before this field, then the payload.
  uint32_t crc32;
};
static_assert(sizeof(SlotHeader) == 24, "Link-key slot header changed");

struct StoreFiles {
  const char* name;
  const char* legacy;
  const char* slot[2];
};

// The legacy names must stay equal to LINK_KEYS_FILE and LE_LINK_KEYS_FILE
// in system/fs.h; host_tests check it.
constexpr StoreFiles kFiles[2] = {
    {"classic",
     ADAPT_BT_KEY_STORE_DIRECTORY "/linkkeys.bin",
     {ADAPT_BT_KEY_STORE_DIRECTORY "/linkkeys_a.bin",
      ADAPT_BT_KEY_STORE_DIRECTORY "/linkkeys_b.bin"}},
    {"LE",
     ADAPT_BT_KEY_STORE_DIRECTORY "/le_linkkeys.bin",
     {ADAPT_BT_KEY_STORE_DIRECTORY "/le_linkkeys_a.bin",
      ADAPT_BT_KEY_STORE_DIRECTORY "/le_linkkeys_b.bin"}},
};

enum class Fate : int { Proceed = 0, CutNow = 1, Skip = 2 };

Fate mutationFate(size_t* writeLimit) {
#if defined(ADAPT_BT_KEY_STORE_TEST_HOOKS)
  return static_cast<Fate>(adapt_bt_key_store_test_cut(writeLimit));
#else
  (void)writeLimit;
  return Fate::Proceed;
#endif
}

bool validId(AdaptBtKeyStoreId id) {
  return id == ADAPT_BT_KEY_STORE_CLASSIC || id == ADAPT_BT_KEY_STORE_LE;
}

uint32_t headerCrcSeed(const SlotHeader& header) {
  return adapt_checksum::crc32ReflectedUpdate(
      0xFFFFFFFFu, &header, offsetof(SlotHeader, crc32));
}

SlotHeader makeHeader(AdaptBtKeyStoreId id, uint32_t generation,
                      const CopyPrint& copy, const void* table, size_t size) {
  SlotHeader header = {};
  header.magic = kMagic;
  header.version = kVersion;
  header.store_id = static_cast<uint8_t>(id);
  header.payload_size = static_cast<uint16_t>(size);
  header.generation = generation;
  header.copy_length = copy.length;
  header.copy_crc32 = copy.crc32;
  header.crc32 = ~adapt_checksum::crc32ReflectedUpdate(
      headerCrcSeed(header), table, size);
  return header;
}

bool headerMatches(const SlotHeader& header, AdaptBtKeyStoreId id,
                   size_t size) {
  return header.magic == kMagic && header.version == kVersion &&
      header.store_id == static_cast<uint8_t>(id) &&
      header.payload_size == size;
}

// Read one slot. With `table` null only the CRC is checked; otherwise the
// payload is copied there. The file must end at the payload.
bool readSlot(AdaptBtKeyStoreId id, uint8_t slot, size_t size,
              SlotHeader* headerOut, void* table) {
  FILE* file = fopen(kFiles[id].slot[slot], "rb");
  if (file == nullptr) return false;
  SlotHeader header = {};
  bool valid = fread(&header, sizeof(header), 1, file) == 1 &&
      headerMatches(header, id, size);
  uint32_t crc = headerCrcSeed(header);
  uint8_t chunk[64];
  uint8_t* destination = static_cast<uint8_t*>(table);
  size_t remaining = size;
  while (valid && remaining != 0) {
    const size_t step = remaining < sizeof(chunk) ? remaining : sizeof(chunk);
    uint8_t* target = destination != nullptr
        ? destination + (size - remaining) : chunk;
    valid = fread(target, 1, step, file) == step;
    if (valid) crc = adapt_checksum::crc32ReflectedUpdate(crc, target, step);
    remaining -= step;
  }
  valid = valid && fgetc(file) == EOF && ~crc == header.crc32;
  fclose(file);
  if (valid && headerOut != nullptr) *headerOut = header;
  return valid;
}

bool slotEquals(AdaptBtKeyStoreId id, uint8_t slot, const SlotHeader& expected,
                const void* table, size_t size) {
  FILE* file = fopen(kFiles[id].slot[slot], "rb");
  if (file == nullptr) return false;
  SlotHeader header = {};
  bool same = fread(&header, sizeof(header), 1, file) == 1 &&
      memcmp(&header, &expected, sizeof(header)) == 0;
  const uint8_t* source = static_cast<const uint8_t*>(table);
  uint8_t chunk[64];
  size_t offset = 0;
  while (same && offset < size) {
    const size_t step =
        size - offset < sizeof(chunk) ? size - offset : sizeof(chunk);
    same = fread(chunk, 1, step, file) == step &&
        memcmp(chunk, source + offset, step) == 0;
    offset += step;
  }
  same = same && fgetc(file) == EOF;
  fclose(file);
  return same;
}

// Length (up to size + 1, so an oversized file shows) and CRC-32 of the
// compatibility copy; kCopyMissing when there is none.
CopyPrint copyPrint(AdaptBtKeyStoreId id, size_t size) {
  CopyPrint print = {kCopyMissing, 0};
  FILE* file = fopen(kFiles[id].legacy, "rb");
  if (file == nullptr) return print;
  uint32_t crc = 0xFFFFFFFFu;
  uint8_t chunk[64];
  size_t length = 0;
  while (length <= size) {
    const size_t want = size + 1 - length < sizeof(chunk)
        ? size + 1 - length : sizeof(chunk);
    const size_t got = fread(chunk, 1, want, file);
    crc = adapt_checksum::crc32ReflectedUpdate(crc, chunk, got);
    length += got;
    if (got != want) break;
  }
  fclose(file);
  print.length = static_cast<uint32_t>(length);
  print.crc32 = ~crc;
  return print;
}

bool writeSlot(AdaptBtKeyStoreId id, uint8_t slot, uint32_t generation,
               const CopyPrint& copy, const void* table, size_t size) {
  const SlotHeader header = makeHeader(id, generation, copy, table, size);
  size_t writeLimit = 0;
  const Fate fate = mutationFate(&writeLimit);
  if (fate == Fate::Skip) return false;
  FILE* file = fopen(kFiles[id].slot[slot], "wb");
  if (file == nullptr) return false;
  if (fate == Fate::CutNow) {
    // Test only: the flash keeps whatever reached it before power failed.
    const size_t headerBytes =
        writeLimit < sizeof(header) ? writeLimit : sizeof(header);
    const size_t payloadLimit = writeLimit - headerBytes;
    const size_t payloadBytes = payloadLimit < size ? payloadLimit : size;
    (void)fwrite(&header, 1, headerBytes, file);
    (void)fwrite(table, 1, payloadBytes, file);
    (void)fflush(file);
    (void)fclose(file);
    return false;
  }
  bool written = fwrite(&header, sizeof(header), 1, file) == 1 &&
      fwrite(table, 1, size, file) == size;
  written = written && fflush(file) == 0 && fsync(fileno(file)) == 0;
  written = fclose(file) == 0 && written;
  return written && slotEquals(id, slot, header, table, size);
}

int newestSlot(const bool valid[2], const SlotHeader header[2]) {
  if (valid[0] && valid[1]) {
    return static_cast<int32_t>(
               header[1].generation - header[0].generation) > 0 ? 1 : 0;
  }
  if (valid[0]) return 0;
  if (valid[1]) return 1;
  return -1;
}

bool fileExists(const char* path) {
  FILE* file = fopen(path, "rb");
  if (file == nullptr) return false;
  fclose(file);
  return true;
}

// The original single-file table, kept current as a compatibility copy for
// an older ESP32 image after a downgrade. It is rewritten in place, so it can
// tear or be left unchanged by a failed write; the generations stay
// authoritative and record what the copy held (CopyPrint).
bool writeLegacy(AdaptBtKeyStoreId id, const void* table, size_t size) {
  size_t writeLimit = 0;
  const Fate fate = mutationFate(&writeLimit);
  if (fate == Fate::Skip) return false;
  FILE* file = fopen(kFiles[id].legacy, "wb");
  if (file == nullptr) return false;
  const size_t length =
      fate == Fate::CutNow && writeLimit < size ? writeLimit : size;
  bool written = fwrite(table, 1, length, file) == length;
  written = written && fflush(file) == 0 &&
      (fate == Fate::CutNow || fsync(fileno(file)) == 0);
  written = fclose(file) == 0 && written;
  return fate == Fate::Proceed && written;
}

enum class LegacyCopy : uint8_t { First, After, Keep };

// First: the normal save order (compatibility copy, then both generations),
// so whichever complete copy survives a cut is the newest table.
// After / Keep: the table came from the original file; commit generations
// first so a cut never damages the only copy, then refresh or keep it.
bool saveTable(AdaptBtKeyStoreId id, const void* table, size_t size,
               LegacyCopy legacy) {
  if (legacy == LegacyCopy::First && !writeLegacy(id, table, size)) {
    printf("# link key store: %s compatibility copy not written\n",
           kFiles[id].name);
  }
  // Record what the copy really holds now, written or not.
  const CopyPrint copy = copyPrint(id, size);
  SlotHeader header[2] = {};
  const bool valid[2] = {
      readSlot(id, 0, size, &header[0], nullptr),
      readSlot(id, 1, size, &header[1], nullptr),
  };
  const int newest = newestSlot(valid, header);
  const uint8_t first = newest == 0 ? 1 : 0;
  const uint32_t next = newest < 0 ? 1u : header[newest].generation + 1u;
  if (!writeSlot(id, first, next, copy, table, size)) {
    printf("# link key store: %s slot %u write failed\n",
           kFiles[id].name, static_cast<unsigned>(first));
    return false;
  }
  // The new table is durable. Mirror it so the older slot cannot bring back a
  // key this save removed if the new slot is later damaged.
  if (!writeSlot(id, static_cast<uint8_t>(first ^ 1u), next + 1u, copy,
                 table, size)) {
    printf("# link key store: %s mirror write failed\n", kFiles[id].name);
  }
  if (legacy == LegacyCopy::After) (void)writeLegacy(id, table, size);
  return true;
}

enum class CopyState : uint8_t { Same, Newer, Stale };

// Same: the copy holds the loaded table. Newer: it is complete and changed
// since the generation recorded it, so an older image paired or forgot after
// our last save, or power failed between the copy and the generations.
// Stale: anything else, including a copy our last save could not rewrite.
CopyState compareCopy(AdaptBtKeyStoreId id, const SlotHeader& header,
                      const void* table, size_t size) {
  const CopyPrint copy = copyPrint(id, size);
  if (copy.length != size) return CopyState::Stale;
  FILE* file = fopen(kFiles[id].legacy, "rb");
  if (file == nullptr) return CopyState::Stale;
  const uint8_t* current = static_cast<const uint8_t*>(table);
  uint8_t chunk[64];
  size_t offset = 0;
  bool differs = false;
  while (offset < size) {
    const size_t want =
        size - offset < sizeof(chunk) ? size - offset : sizeof(chunk);
    if (fread(chunk, 1, want, file) != want) break;
    differs |= memcmp(chunk, current + offset, want) != 0;
    offset += want;
  }
  fclose(file);
  if (offset != size) return CopyState::Stale;
  if (!differs) return CopyState::Same;
  const bool recorded =
      copy.length == header.copy_length && copy.crc32 == header.copy_crc32;
  return recorded ? CopyState::Stale : CopyState::Newer;
}

}  // namespace

extern "C" const char* adapt_bt_key_store_result_name(
    AdaptBtKeyStoreLoadResult result) {
  switch (result) {
    case ADAPT_BT_KEY_STORE_LOADED: return "loaded";
    case ADAPT_BT_KEY_STORE_MIGRATED: return "migrated";
    case ADAPT_BT_KEY_STORE_PARTIAL: return "partial";
    case ADAPT_BT_KEY_STORE_EMPTY: return "empty";
    case ADAPT_BT_KEY_STORE_FAILED:
    default: return "failed";
  }
}

extern "C" bool adapt_bt_key_store_save(
    AdaptBtKeyStoreId id, const void* table, size_t size) {
  if (!validId(id) || table == nullptr || size == 0 ||
      size > kMaxTableSize) {
    return false;
  }
  return saveTable(id, table, size, LegacyCopy::First);
}

extern "C" AdaptBtKeyStoreLoadResult adapt_bt_key_store_load(
    AdaptBtKeyStoreId id, void* table, size_t size,
    size_t prefix_size, size_t entry_size) {
  if (!validId(id) || table == nullptr || size == 0 ||
      size > kMaxTableSize) {
    return ADAPT_BT_KEY_STORE_FAILED;
  }
  memset(table, 0, size);
  const StoreFiles& files = kFiles[id];
  uint8_t* bytes = static_cast<uint8_t*>(table);

  SlotHeader header[2] = {};
  const bool valid[2] = {
      readSlot(id, 0, size, &header[0], nullptr),
      readSlot(id, 1, size, &header[1], nullptr),
  };
  int newest = newestSlot(valid, header);
  if (newest >= 0 && !readSlot(id, static_cast<uint8_t>(newest), size,
                               nullptr, table)) {
    memset(table, 0, size);
    const int other = newest ^ 1;
    newest = valid[other] &&
            readSlot(id, static_cast<uint8_t>(other), size, nullptr, table)
        ? other : -1;
  }

  if (newest >= 0) {
    CopyState copy = compareCopy(id, header[newest], table, size);
    if (copy == CopyState::Newer) {
      FILE* legacy = fopen(files.legacy, "rb");
      const bool reread =
          legacy != nullptr && fread(table, 1, size, legacy) == size;
      if (legacy != nullptr) fclose(legacy);
      if (reread) {
        printf("# link key store: %s compatibility copy is newer; "
               "adopted\n", files.name);
        (void)saveTable(id, table, size, LegacyCopy::Keep);
        return ADAPT_BT_KEY_STORE_MIGRATED;
      }
      memset(table, 0, size);
      (void)readSlot(id, static_cast<uint8_t>(newest), size, nullptr, table);
      copy = CopyState::Stale;
    }
    // Save the loaded table again when the copy is stale (refreshing it and
    // its record) or a cut hit the last mirror write (restoring redundancy).
    if (copy == CopyState::Stale || !valid[newest ^ 1]) {
      (void)saveTable(id, table, size,
                      copy == CopyState::Stale ? LegacyCopy::First
                                               : LegacyCopy::Keep);
    }
    return ADAPT_BT_KEY_STORE_LOADED;
  }

  const CopyPrint copy = copyPrint(id, size);
  if (copy.length != kCopyMissing) {
    if (copy.length > size) {
      printf("# link key store: %s legacy file is oversized; ignored\n",
             files.name);
      return ADAPT_BT_KEY_STORE_FAILED;
    }
    size_t got = 0;
    if (FILE* legacy = fopen(files.legacy, "rb")) {
      got = fread(table, 1, size, legacy);
      fclose(legacy);
    }
    AdaptBtKeyStoreLoadResult result = ADAPT_BT_KEY_STORE_MIGRATED;
    if (got < size) {
      // A cut during the old in-place save. Keep the whole entries that
      // reached flash and drop the torn one.
      size_t keep = 0;
      if (got >= prefix_size && entry_size != 0) {
        keep = prefix_size + ((got - prefix_size) / entry_size) * entry_size;
      }
      memset(bytes + keep, 0, size - keep);
      result = ADAPT_BT_KEY_STORE_PARTIAL;
      printf("# link key store: %s legacy table truncated at %u of %u "
             "bytes; kept %u\n",
             files.name, static_cast<unsigned>(got),
             static_cast<unsigned>(size), static_cast<unsigned>(keep));
    }
    if (!saveTable(id, table, size,
                   result == ADAPT_BT_KEY_STORE_PARTIAL ? LegacyCopy::After
                                                        : LegacyCopy::Keep)) {
      printf("# link key store: %s migration not committed\n", files.name);
    }
    return result;
  }

  if (fileExists(files.slot[0]) || fileExists(files.slot[1])) {
    printf("# link key store: %s table unreadable; starting empty\n",
           files.name);
    return ADAPT_BT_KEY_STORE_FAILED;
  }
  return ADAPT_BT_KEY_STORE_EMPTY;
}
