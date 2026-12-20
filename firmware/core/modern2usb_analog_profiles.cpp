#include "../product_config.h"

#include "modern2usb_analog_profiles.h"

#include <limits.h>
#include <string.h>

#ifdef ADAPT_CAP_USB_INPUT_ANALOG_PROFILES

#include <Arduino.h>
#include <hardware/flash.h>
#include <hardware/sync.h>

#include "eeprom_helper.h"
#include "reserved_flash_layout.h"
#include "settings_persistence_deferred.h"

namespace {

constexpr uint32_t kAnalogProfileMagic = 0x4C414E41u;  // ANAL
constexpr uint16_t kAnalogProfileSchema = 1;
// MODERN2USB does not store PS4 auth in raw flash. Keep the analog records in the
// upper portion of the legacy auth sector so an older Bluetooth-bond record at
// the beginning of that sector can still be migrated during bring-up.
constexpr uint16_t kAnalogProfileRegionOffset = 1536;
constexpr uint8_t kAnalogProfileRecordCount = 2;

struct AnalogProfileSectorHeader {
  uint32_t magic;
  uint16_t schema;
  uint16_t payload_size;
  uint16_t generation;
  uint16_t payload_crc16;
  uint16_t header_crc16;
  uint16_t reserved;
};

constexpr uint16_t kAnalogProfileRecordSize =
    sizeof(AnalogProfileSectorHeader) + sizeof(Modern2UsbAnalogProfileList);
static_assert(sizeof(AnalogProfileSectorHeader) == 16,
              "MODERN2USB analog profile header must remain 16 bytes");
static_assert(
    kAnalogProfileRegionOffset +
        kAnalogProfileRecordCount * kAnalogProfileRecordSize <=
        FLASH_SECTOR_SIZE,
    "MODERN2USB analog profiles exceed the reserved raw-flash sector");

alignas(4) uint8_t g_flashScratch[FLASH_SECTOR_SIZE];
#if defined(REFLEX_HOST_TEST_SHARED_PROFILE_FLASH)
alignas(4) uint8_t g_hostProfileSector[FLASH_SECTOR_SIZE];
bool g_hostProfileSectorInitialized = false;
void ensureHostProfileSector() {
  if (!g_hostProfileSectorInitialized) {
    memset(g_hostProfileSector, 0xFF, sizeof(g_hostProfileSector));
    g_hostProfileSectorInitialized = true;
  }
}
#endif
Modern2UsbAnalogProfileList g_listScratch{};
bool g_listPending = false;
SettingsPersistenceSafeWindow g_persistenceWindow{};

const uint8_t* profileSector() {
#if defined(REFLEX_HOST_TEST_SHARED_PROFILE_FLASH)
  ensureHostProfileSector();
  return g_hostProfileSector;
#else
  return reinterpret_cast<const uint8_t*>(reflexAuthFlashSectorAddress());
#endif
}

const uint8_t* legacyProfileSector() {
#if defined(REFLEX_HOST_TEST_SHARED_PROFILE_FLASH)
  ensureHostProfileSector();
  return g_hostProfileSector;
#else
  return reinterpret_cast<const uint8_t*>(
      reflexLegacyAuthFlashSectorAddress());
#endif
}

uint16_t headerCrc(const AnalogProfileSectorHeader& header) {
  return calculateEepromBlockCrc(
      reinterpret_cast<const uint8_t*>(&header),
      offsetof(AnalogProfileSectorHeader, header_crc16));
}

bool generationNewer(uint16_t candidate, uint16_t current) {
  return static_cast<int16_t>(candidate - current) > 0;
}

uint32_t recordOffset(uint8_t slot) {
  return kAnalogProfileRegionOffset +
         static_cast<uint32_t>(slot) * kAnalogProfileRecordSize;
}

bool profileValid(const Modern2UsbAnalogProfile& profile) {
  return (profile.flags & MODERN2USB_ANALOG_PROFILE_VALID) != 0;
}

bool keyMatches(const Modern2UsbAnalogProfileKey& lhs,
                const Modern2UsbAnalogProfileKey& rhs) {
  return memcmp(&lhs, &rhs, sizeof(lhs)) == 0;
}

void resetProfile(Modern2UsbAnalogProfile& profile) {
  memset(&profile, 0, sizeof(profile));
  for (uint8_t axis = 0; axis < MODERN2USB_ANALOG_AXIS_COUNT; ++axis) {
    profile.minimum[axis] = INT16_MIN;
    profile.maximum[axis] = INT16_MAX;
  }
  profile.order = 0xFF;
}

void sanitizeList(Modern2UsbAnalogProfileList& list) {
  for (uint8_t index = 0; index < MODERN2USB_ANALOG_PROFILE_COUNT; ++index) {
    Modern2UsbAnalogProfile& profile = list.profiles[index];
    if (!profileValid(profile)) {
      resetProfile(profile);
      continue;
    }
    profile.flags &= MODERN2USB_ANALOG_PROFILE_VALID |
                     MODERN2USB_ANALOG_PROFILE_CENTER_VALID |
                     MODERN2USB_ANALOG_PROFILE_RANGE_VALID;
    if (profile.key.transport < MODERN2USB_ANALOG_TRANSPORT_USB ||
        profile.key.transport > MODERN2USB_ANALOG_TRANSPORT_BLUETOOTH ||
        profile.key.family > MODERN2USB_ANALOG_FAMILY_8BITDO) {
      resetProfile(profile);
      continue;
    }
    for (uint8_t axis = 0; axis < MODERN2USB_ANALOG_AXIS_COUNT; ++axis) {
      if (profile.minimum[axis] >= profile.center[axis]) {
        profile.minimum[axis] = INT16_MIN;
      }
      if (profile.maximum[axis] <= profile.center[axis]) {
        profile.maximum[axis] = INT16_MAX;
      }
    }
  }
}

bool validateRecordFrom(const uint8_t* sector, uint8_t slot,
                        AnalogProfileSectorHeader* validatedHeader = nullptr) {
  if (slot >= kAnalogProfileRecordCount) return false;
  const uint8_t* record = sector + recordOffset(slot);
  AnalogProfileSectorHeader header{};
  memcpy(&header, record, sizeof(header));
  if (header.magic != kAnalogProfileMagic ||
      header.schema != kAnalogProfileSchema ||
      header.payload_size != sizeof(Modern2UsbAnalogProfileList) ||
      header.header_crc16 != headerCrc(header)) {
    return false;
  }
  if (header.payload_crc16 != calculateEepromBlockCrc(
          record + sizeof(header), sizeof(Modern2UsbAnalogProfileList))) {
    return false;
  }
  if (validatedHeader) *validatedHeader = header;
  return true;
}

bool validateRecord(uint8_t slot,
                    AnalogProfileSectorHeader* validatedHeader = nullptr) {
  return validateRecordFrom(profileSector(), slot, validatedHeader);
}

bool readLatestFrom(const uint8_t* sector, Modern2UsbAnalogProfileList& list,
                    uint8_t* activeSlot = nullptr,
                    uint16_t* generation = nullptr) {
  AnalogProfileSectorHeader headers[kAnalogProfileRecordCount]{};
  bool valid[kAnalogProfileRecordCount]{};
  for (uint8_t slot = 0; slot < kAnalogProfileRecordCount; ++slot) {
    valid[slot] = validateRecordFrom(sector, slot, &headers[slot]);
  }
  if (!valid[0] && !valid[1]) return false;

  uint8_t selected = valid[0] ? 0 : 1;
  if (valid[0] && valid[1] &&
      generationNewer(headers[1].generation, headers[0].generation)) {
    selected = 1;
  }
  memcpy(&list,
         sector + recordOffset(selected) + sizeof(headers[selected]),
         sizeof(list));
  sanitizeList(list);
  if (activeSlot) *activeSlot = selected;
  if (generation) *generation = headers[selected].generation;
  return true;
}

bool readLatest(Modern2UsbAnalogProfileList& list,
                uint8_t* activeSlot = nullptr,
                uint16_t* generation = nullptr) {
  return readLatestFrom(profileSector(), list, activeSlot, generation);
}

void programSector() {
#if defined(REFLEX_HOST_TEST_SHARED_PROFILE_FLASH)
  ensureHostProfileSector();
  memcpy(g_hostProfileSector, g_flashScratch, FLASH_SECTOR_SIZE);
#elif defined(ADAPT_SETTINGS_JOURNAL_ACTIVE) && ADAPT_POLICY_FIXED_END_RESERVED_FLASH_LAYOUT
  // Both A/B copies share this sector; the journal makes the save all or
  // nothing. The readback in writeListNow() still reports a failure.
  (void)settingsJournalWriteSector(SettingsJournalTarget::kAuthSector,
                                   g_flashScratch, FLASH_SECTOR_SIZE);
#else
#ifndef __FREERTOS
  noInterrupts();
#endif
  rp2040.idleOtherCore();
  const uint32_t offset = reflexFlashOffset(reflexAuthFlashSectorAddress());
  flash_range_erase(offset, FLASH_SECTOR_SIZE);
  flash_range_program(offset, g_flashScratch, FLASH_SECTOR_SIZE);
  rp2040.resumeOtherCore();
#ifndef __FREERTOS
  interrupts();
#endif
#endif
}

bool writeListNow(const Modern2UsbAnalogProfileList& input) {
  g_listScratch = input;
  sanitizeList(g_listScratch);

  uint8_t currentSlot = 0;
  uint16_t generation = 0;
  Modern2UsbAnalogProfileList current{};
  const bool hasCurrent = readLatest(current, &currentSlot, &generation);
  if (hasCurrent &&
      memcmp(&current, &g_listScratch, sizeof(current)) == 0) {
    return true;
  }

  const uint8_t targetSlot = hasCurrent ? currentSlot ^ 1u : 0;
  const uint16_t nextGeneration = hasCurrent ? generation + 1u : 1u;
  memcpy(g_flashScratch, profileSector(), sizeof(g_flashScratch));
  uint8_t* target = g_flashScratch + recordOffset(targetSlot);
  memset(target, 0xFF, kAnalogProfileRecordSize);
  memcpy(target + sizeof(AnalogProfileSectorHeader),
         &g_listScratch, sizeof(g_listScratch));

  AnalogProfileSectorHeader header{};
  header.magic = kAnalogProfileMagic;
  header.schema = kAnalogProfileSchema;
  header.payload_size = sizeof(Modern2UsbAnalogProfileList);
  header.generation = nextGeneration;
  header.payload_crc16 = calculateEepromBlockCrc(g_listScratch);
  header.header_crc16 = headerCrc(header);
  memcpy(target, &header, sizeof(header));
  programSector();

  Modern2UsbAnalogProfileList verify{};
  uint8_t verifySlot = 0;
  uint16_t verifyGeneration = 0;
  return readLatest(verify, &verifySlot, &verifyGeneration) &&
         verifySlot == targetSlot &&
         verifyGeneration == nextGeneration &&
         memcmp(&verify, &g_listScratch, sizeof(verify)) == 0;
}

bool writeList(const Modern2UsbAnalogProfileList& input) {
  if (g_listPending || settingsPersistenceProtectedSessionActive()) {
    g_listScratch = input;
    sanitizeList(g_listScratch);
    g_listPending = true;
    g_persistenceWindow.reset();
    return true;
  }
  const bool wrote = writeListNow(input);
  if (!wrote) {
    // Preserve the already-sanitized scratch image for runtime/reset retry.
    g_listPending = true;
    g_persistenceWindow.reset();
  }
  return wrote;
}

void compactOrder(Modern2UsbAnalogProfileList& list, uint8_t newestIndex) {
  bool assigned[MODERN2USB_ANALOG_PROFILE_COUNT]{};
  if (newestIndex < MODERN2USB_ANALOG_PROFILE_COUNT) {
    assigned[newestIndex] = true;
  }
  uint8_t nextOrder = 1;
  for (uint8_t pass = 0; pass < MODERN2USB_ANALOG_PROFILE_COUNT; ++pass) {
    uint8_t best = 0xFF;
    uint8_t bestOrder = 0xFF;
    for (uint8_t index = 0; index < MODERN2USB_ANALOG_PROFILE_COUNT; ++index) {
      if (assigned[index] || !profileValid(list.profiles[index])) continue;
      const uint8_t order = list.profiles[index].order;
      if (order < bestOrder) {
        bestOrder = order;
        best = index;
      }
    }
    if (best == 0xFF) break;
    assigned[best] = true;
    list.profiles[best].order = nextOrder++;
  }
  if (newestIndex < MODERN2USB_ANALOG_PROFILE_COUNT) {
    list.profiles[newestIndex].order = 0;
  }
}

struct AuxRecordHeader {
  uint16_t magic;
  uint16_t payload_size;
  uint16_t generation;
  uint16_t payload_crc16;
  uint16_t header_crc16;
};
static_assert(sizeof(AuxRecordHeader) == 10,
              "Aux record header must remain 10 bytes");

uint16_t auxHeaderCrc(const AuxRecordHeader& header) {
  return calculateEepromBlockCrc(
      reinterpret_cast<const uint8_t*>(&header),
      offsetof(AuxRecordHeader, header_crc16));
}

bool validateAuxSlot(const uint8_t* sector, uint16_t baseOffset, uint8_t slot,
                     uint16_t magic, uint16_t payloadSize,
                     AuxRecordHeader* outHeader = nullptr) {
  const uint32_t stride = sizeof(AuxRecordHeader) + payloadSize;
  if (slot >= 2 || baseOffset + 2u * stride > kAnalogProfileRegionOffset) {
    return false;
  }
  const uint8_t* record = sector + baseOffset + slot * stride;
  AuxRecordHeader header{};
  memcpy(&header, record, sizeof(header));
  if (header.magic != magic || header.payload_size != payloadSize ||
      header.header_crc16 != auxHeaderCrc(header)) {
    return false;
  }
  if (header.payload_crc16 !=
      calculateEepromBlockCrc(record + sizeof(header), payloadSize)) {
    return false;
  }
  if (outHeader) *outHeader = header;
  return true;
}

bool readLatestAuxRecord(const uint8_t* sector, uint16_t baseOffset,
                         uint16_t magic, void* payload, uint16_t payloadSize,
                         uint8_t* activeSlot = nullptr,
                         uint16_t* generation = nullptr) {
  if (!payload || payloadSize == 0) return false;
  AuxRecordHeader headers[2]{};
  const bool v0 = validateAuxSlot(sector, baseOffset, 0, magic, payloadSize, &headers[0]);
  const bool v1 = validateAuxSlot(sector, baseOffset, 1, magic, payloadSize, &headers[1]);
  if (!v0 && !v1) return false;
  uint8_t selected = v0 ? 0 : 1;
  if (v0 && v1 && generationNewer(headers[1].generation, headers[0].generation)) {
    selected = 1;
  }
  const uint32_t stride = sizeof(AuxRecordHeader) + payloadSize;
  memcpy(payload,
         sector + baseOffset + selected * stride + sizeof(AuxRecordHeader),
         payloadSize);
  if (activeSlot) *activeSlot = selected;
  if (generation) *generation = headers[selected].generation;
  return true;
}

}  // namespace

#if defined(REFLEX_HOST_TEST_SHARED_PROFILE_FLASH)
void modern2usbAuxSectorHostReset(uint8_t fill) {
  memset(g_hostProfileSector, fill, sizeof(g_hostProfileSector));
  g_hostProfileSectorInitialized = true;
}
#endif

bool modern2usbAuxRecordRead(
    uint16_t baseOffset, uint16_t magic, void* payload, uint16_t payloadSize) {
  return readLatestAuxRecord(
      profileSector(), baseOffset, magic, payload, payloadSize);
}

bool modern2usbAuxRecordWrite(
    uint16_t baseOffset, uint16_t magic, const void* payload, uint16_t payloadSize) {
  if (!payload || payloadSize == 0) return false;
  const uint32_t stride = sizeof(AuxRecordHeader) + payloadSize;
  if (baseOffset + 2u * stride > kAnalogProfileRegionOffset) return false;

  uint8_t currentSlot = 0;
  uint16_t generation = 0;
  const uint8_t* sector = profileSector();
  AuxRecordHeader headers[2]{};
  const bool v0 = validateAuxSlot(sector, baseOffset, 0, magic, payloadSize, &headers[0]);
  const bool v1 = validateAuxSlot(sector, baseOffset, 1, magic, payloadSize, &headers[1]);
  const bool hasCurrent = v0 || v1;
  if (hasCurrent) {
    currentSlot = v0 ? 0 : 1;
    if (v0 && v1 && generationNewer(headers[1].generation, headers[0].generation)) {
      currentSlot = 1;
    }
    generation = headers[currentSlot].generation;
    const uint8_t* existing =
        sector + baseOffset + currentSlot * stride + sizeof(AuxRecordHeader);
    if (memcmp(existing, payload, payloadSize) == 0) return true;
  }

  const uint8_t targetSlot = hasCurrent ? (currentSlot ^ 1u) : 0u;
  const uint16_t nextGeneration = hasCurrent ? static_cast<uint16_t>(generation + 1u) : 1u;
  memcpy(g_flashScratch, sector, sizeof(g_flashScratch));
  uint8_t* target = g_flashScratch + baseOffset + targetSlot * stride;
  memset(target, 0xFF, stride);
  memcpy(target + sizeof(AuxRecordHeader), payload, payloadSize);

  AuxRecordHeader header{};
  header.magic = magic;
  header.payload_size = payloadSize;
  header.generation = nextGeneration;
  header.payload_crc16 = calculateEepromBlockCrc(
      static_cast<const uint8_t*>(payload), payloadSize);
  header.header_crc16 = auxHeaderCrc(header);
  memcpy(target, &header, sizeof(header));
  programSector();

  uint8_t verifySlot = 0;
  uint16_t verifyGeneration = 0;
  const uint8_t* after = profileSector();
  AuxRecordHeader afterHeaders[2]{};
  const bool av0 = validateAuxSlot(after, baseOffset, 0, magic, payloadSize, &afterHeaders[0]);
  const bool av1 = validateAuxSlot(after, baseOffset, 1, magic, payloadSize, &afterHeaders[1]);
  if (!av0 && !av1) return false;
  verifySlot = av0 ? 0 : 1;
  if (av0 && av1 && generationNewer(afterHeaders[1].generation, afterHeaders[0].generation)) {
    verifySlot = 1;
  }
  verifyGeneration = afterHeaders[verifySlot].generation;
  return verifySlot == targetSlot &&
         verifyGeneration == nextGeneration &&
         memcmp(after + baseOffset + verifySlot * stride + sizeof(AuxRecordHeader),
                payload, payloadSize) == 0;
}

bool modern2usbAnalogProfilesRead(Modern2UsbAnalogProfileList& list) {
  if (g_listPending) {
    list = g_listScratch;
    return true;
  }
  if (readLatest(list)) return true;
#if ADAPT_POLICY_FIXED_END_RESERVED_FLASH_LAYOUT
  if (readLatestFrom(legacyProfileSector(), list)) {
    return writeList(list);
  }
#endif
  memset(&list, 0, sizeof(list));
  sanitizeList(list);
  return false;
}

bool modern2usbAnalogProfilesUpdaterStorageReady() {
#if ADAPT_POLICY_FIXED_END_RESERVED_FLASH_LAYOUT
  Modern2UsbAnalogProfileList current{};
  if (readLatest(current)) return true;
  Modern2UsbAnalogProfileList legacy{};
  if (!readLatestFrom(legacyProfileSector(), legacy)) return true;
  if (!writeListNow(legacy)) return false;
  Modern2UsbAnalogProfileList verify{};
  return readLatest(verify) &&
         memcmp(&verify, &legacy, sizeof(verify)) == 0;
#else
  return true;
#endif
}

bool modern2usbAnalogProfileFind(
    const Modern2UsbAnalogProfileKey& key, Modern2UsbAnalogProfile& profile) {
  Modern2UsbAnalogProfileList list{};
  modern2usbAnalogProfilesRead(list);
  for (uint8_t index = 0; index < MODERN2USB_ANALOG_PROFILE_COUNT; ++index) {
    if (profileValid(list.profiles[index]) &&
        keyMatches(list.profiles[index].key, key)) {
      profile = list.profiles[index];
      return true;
    }
  }
  return false;
}

bool modern2usbAnalogProfileUpsert(const Modern2UsbAnalogProfile& input) {
  Modern2UsbAnalogProfileList list{};
  modern2usbAnalogProfilesRead(list);

  uint8_t target = 0xFF;
  uint8_t oldest = 0;
  uint8_t oldestOrder = 0;
  for (uint8_t index = 0; index < MODERN2USB_ANALOG_PROFILE_COUNT; ++index) {
    if (profileValid(list.profiles[index]) &&
        keyMatches(list.profiles[index].key, input.key)) {
      target = index;
      break;
    }
    if (!profileValid(list.profiles[index]) && target == 0xFF) {
      target = index;
    }
    if (profileValid(list.profiles[index]) &&
        list.profiles[index].order >= oldestOrder) {
      oldestOrder = list.profiles[index].order;
      oldest = index;
    }
  }
  if (target == 0xFF) target = oldest;
  list.profiles[target] = input;
  list.profiles[target].flags |= MODERN2USB_ANALOG_PROFILE_VALID;
  compactOrder(list, target);
  return writeList(list);
}

bool modern2usbAnalogProfileRemove(const Modern2UsbAnalogProfileKey& key) {
  Modern2UsbAnalogProfileList list{};
  modern2usbAnalogProfilesRead(list);
  for (uint8_t index = 0; index < MODERN2USB_ANALOG_PROFILE_COUNT; ++index) {
    if (profileValid(list.profiles[index]) &&
        keyMatches(list.profiles[index].key, key)) {
      resetProfile(list.profiles[index]);
      compactOrder(list, 0xFF);
      return writeList(list);
    }
  }
  return true;
}

bool modern2usbAnalogProfilesClear() {
  Modern2UsbAnalogProfileList list{};
  sanitizeList(list);
  return writeList(list);
}

void modern2usbAnalogProfilesPersistenceService() {
  if (!g_persistenceWindow.shouldFlush(
        g_listPending,
        settingsPersistenceProtectedSessionActive(),
        millis())) {
    return;
  }
  (void)modern2usbAnalogProfilesPersistenceFlushNow();
}

bool modern2usbAnalogProfilesPersistenceFlushNow() {
  if (!g_listPending) {
    g_persistenceWindow.reset();
    return true;
  }
  if (!writeListNow(g_listScratch)) {
    g_persistenceWindow.reset();
    return false;
  }
  g_listPending = false;
  g_persistenceWindow.reset();
  return true;
}

void modern2usbAnalogProfilesPersistenceDiscardDeferred() {
  g_listPending = false;
  g_persistenceWindow.reset();
}

bool modern2usbAnalogProfilesPersistenceHasPending() {
  return g_listPending;
}

#else

bool modern2usbAnalogProfilesRead(Modern2UsbAnalogProfileList& list) {
  (void)list;
  return false;
}
bool modern2usbAnalogProfileFind(
    const Modern2UsbAnalogProfileKey&, Modern2UsbAnalogProfile&) {
  return false;
}
bool modern2usbAnalogProfileUpsert(const Modern2UsbAnalogProfile&) {
  return false;
}
bool modern2usbAnalogProfileRemove(const Modern2UsbAnalogProfileKey&) {
  return false;
}
bool modern2usbAnalogProfilesClear() { return true; }
bool modern2usbAnalogProfilesUpdaterStorageReady() { return true; }
void modern2usbAnalogProfilesPersistenceService() {}
bool modern2usbAnalogProfilesPersistenceFlushNow() { return true; }
void modern2usbAnalogProfilesPersistenceDiscardDeferred() {}
bool modern2usbAnalogProfilesPersistenceHasPending() { return false; }
bool modern2usbAuxRecordRead(uint16_t, uint16_t, void*, uint16_t) { return false; }
bool modern2usbAuxRecordWrite(uint16_t, uint16_t, const void*, uint16_t) { return false; }
#if defined(REFLEX_HOST_TEST_SHARED_PROFILE_FLASH)
void modern2usbAuxSectorHostReset(uint8_t) {}
#endif

#endif
