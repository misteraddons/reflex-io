#include "../product_config.h"
#include "modern2usb_hotkey_profiles.h"

#include <Arduino.h>
#include <string.h>

#include "directional_hotkey_policy.h"
#include "bluetooth_bond_storage.h"
#include "eeprom_helper.h"
#include "settings_persistence_deferred.h"
#include "remap_pair_store.h"
#include "shared_profile_flash_storage.h"

#if defined(ADAPT_CAP_CONTROLLER_HOTKEY_PROFILES) && \
    (defined(ARDUINO_ARCH_RP2040) || \
     defined(REFLEX_HOST_TEST_SHARED_PROFILE_FLASH))

namespace {

constexpr uint16_t kMagic = 0x4B50;  // KP
constexpr uint16_t kRecordSize =
    PERSISTED_BLOCK_HEADER_SIZE + sizeof(Modern2UsbHotkeyProfile);
constexpr uint32_t kStorageBytes =
    uint32_t(MODERN2USB_HOTKEY_PROFILE_COUNT) *
    PERSISTED_AB_SLOT_COUNT * kRecordSize;
constexpr uint16_t kStorageOffset = 512;
constexpr uint16_t kStorageEnd = kStorageOffset + kStorageBytes;

static_assert(kRecordSize == 34, "hotkey A/B record size changed");
static_assert(kStorageOffset >=
                  PERSISTED_AB_SLOT_COUNT *
                      (PERSISTED_BLOCK_HEADER_SIZE +
                       sizeof(BluetoothBondListRecord)),
              "hotkey profiles overlap Bluetooth bond A/B records");
static_assert(kStorageEnd <= SHARED_PROFILE_FLASH_SECTOR_SIZE,
              "hotkey profiles exceed shared raw-flash sector");
static_assert(kStorageEnd <= REMAP_PAIR_REGION_OFFSET,
              "hotkey profiles overlap the remap pair region");

Modern2UsbHotkeyProfile pending[MODERN2USB_HOTKEY_PROFILE_COUNT]{};
bool pendingValid[MODERN2USB_HOTKEY_PROFILE_COUNT]{};
SettingsPersistenceSafeWindow persistenceWindow{};
uint32_t revision = 1;

bool storageLayoutValid() {
  return kStorageEnd <= SHARED_PROFILE_FLASH_SECTOR_SIZE;
}

uint16_t recordBase(uint8_t index) {
  return kStorageOffset + index * PERSISTED_AB_SLOT_COUNT * kRecordSize;
}

bool hasValidFlag(const Modern2UsbHotkeyProfile& profile) {
  return (profile.flags & MODERN2USB_HOTKEY_PROFILE_VALID) != 0;
}

bool anyNonzero(const uint8_t* bytes, size_t size) {
  for (size_t i = 0; i < size; ++i) {
    if (bytes[i] != 0) {
      return true;
    }
  }
  return false;
}

bool anyNotValue(const uint8_t* bytes, size_t size, uint8_t value) {
  for (size_t i = 0; i < size; ++i) {
    if (bytes[i] != value) {
      return true;
    }
  }
  return false;
}

bool keyValid(const Modern2UsbHotkeyProfileKey& key) {
  if (key.transport == MODERN2USB_HOTKEY_TRANSPORT_USB) {
    // USB VID zero is reserved. The remaining report fields and optional
    // stable identity may legitimately be zero for simple devices.
    return key.vid != 0;
  }
  if (key.transport == MODERN2USB_HOTKEY_TRANSPORT_BLUETOOTH) {
    // Bluetooth profiles must be tied to an exact, initialized remote address.
    return anyNonzero(key.identity, sizeof(key.identity)) &&
           anyNotValue(key.identity, sizeof(key.identity), 0xFF);
  }
  return false;
}

bool sameKey(const Modern2UsbHotkeyProfileKey& lhs,
             const Modern2UsbHotkeyProfileKey& rhs) {
  return memcmp(&lhs, &rhs, sizeof(lhs)) == 0;
}

void resetProfile(Modern2UsbHotkeyProfile& profile) {
  memset(&profile, 0, sizeof(profile));
  profile.order = 0xFF;
}

bool sanitizeProfile(Modern2UsbHotkeyProfile& profile) {
  if (!hasValidFlag(profile) || !keyValid(profile.key)) {
    resetProfile(profile);
    return false;
  }
  for (uint8_t i = 0; i < MODERN2USB_HOTKEY_ACTION_COUNT; ++i) {
    if (profile.actions[i] >= direction_hotkey::Count) {
      resetProfile(profile);
      return false;
    }
  }
  profile.flags = MODERN2USB_HOTKEY_PROFILE_VALID;
  if (profile.home_preference > MODERN2USB_HOTKEY_HOME_ON) {
    profile.home_preference = MODERN2USB_HOTKEY_HOME_AUTO;
  }
  return true;
}

bool sameProfile(const Modern2UsbHotkeyProfile& lhs,
                 const Modern2UsbHotkeyProfile& rhs) {
  return memcmp(&lhs, &rhs, sizeof(lhs)) == 0;
}

bool sameUserContent(const Modern2UsbHotkeyProfile& lhs,
                     const Modern2UsbHotkeyProfile& rhs) {
  return sameKey(lhs.key, rhs.key) &&
         memcmp(lhs.actions, rhs.actions, sizeof(lhs.actions)) == 0 &&
         lhs.home_preference == rhs.home_preference;
}

bool readRecordFrom(const uint8_t* sector, uint16_t address,
                    Modern2UsbHotkeyProfile& profile,
                    uint16_t& generation) {
  PersistedBlockHeader header{};
  memcpy(&header, sector + address, sizeof(header));
  if (!isPersistedBlockHeaderValid(
          header, kMagic, sizeof(Modern2UsbHotkeyProfile))) {
    return false;
  }
  memcpy(&profile, sector + address + PERSISTED_BLOCK_HEADER_SIZE,
         sizeof(profile));
  if (header.payload_crc16 != calculateEepromBlockCrc(profile)) {
    return false;
  }
  generation = header.generation;
  return true;
}

bool readLatestFrom(const uint8_t* sector, uint8_t index,
                    Modern2UsbHotkeyProfile& profile, uint8_t* activeSlot,
                    uint16_t* activeGeneration) {
  Modern2UsbHotkeyProfile values[PERSISTED_AB_SLOT_COUNT]{};
  uint16_t generations[PERSISTED_AB_SLOT_COUNT]{};
  bool valid[PERSISTED_AB_SLOT_COUNT]{};
  const uint16_t base = recordBase(index);
  for (uint8_t slot = 0; slot < PERSISTED_AB_SLOT_COUNT; ++slot) {
    valid[slot] = readRecordFrom(
        sector, base + slot * kRecordSize, values[slot], generations[slot]);
  }
  if (!valid[0] && !valid[1]) {
    return false;
  }
  uint8_t selected = valid[0] ? 0 : 1;
  if (valid[0] && valid[1] &&
      isGenerationNewer(generations[1], generations[0])) {
    selected = 1;
  }
  profile = values[selected];
  if (activeSlot) *activeSlot = selected;
  if (activeGeneration) *activeGeneration = generations[selected];
  return true;
}

void stageRecord(uint8_t* sector, uint8_t index,
                 const Modern2UsbHotkeyProfile& profile) {
  uint8_t activeSlot = 0;
  uint16_t generation = 0;
  Modern2UsbHotkeyProfile current{};
  const bool exists = readLatestFrom(
      sector, index, current, &activeSlot, &generation);
  if (exists && sameProfile(current, profile)) return;
  const uint8_t targetSlot = exists ? activeSlot ^ 1u : 0;
  const uint16_t nextGeneration = exists ? generation + 1u : 1u;
  const uint16_t address = recordBase(index) + targetSlot * kRecordSize;
  memset(sector + address, 0xFF, kRecordSize);
  memcpy(sector + address + PERSISTED_BLOCK_HEADER_SIZE, &profile,
         sizeof(profile));
  const PersistedBlockHeader header = buildPersistedBlockHeader(
      kMagic, sizeof(profile), nextGeneration,
      calculateEepromBlockCrc(profile));
  memcpy(sector + address, &header, sizeof(header));
}

bool readStoredProfile(uint8_t index, Modern2UsbHotkeyProfile& profile) {
  if (!storageLayoutValid() ||
      !readLatestFrom(sharedProfileFlashData(), index, profile, nullptr,
                      nullptr)) {
    resetProfile(profile);
    return false;
  }
  return sanitizeProfile(profile);
}

bool readProfile(uint8_t index, Modern2UsbHotkeyProfile& profile) {
  if (pendingValid[index]) {
    profile = pending[index];
    return hasValidFlag(profile);
  }
  return readStoredProfile(index, profile);
}

void readAllProfiles(
    Modern2UsbHotkeyProfile (&profiles)[MODERN2USB_HOTKEY_PROFILE_COUNT]) {
  for (uint8_t i = 0; i < MODERN2USB_HOTKEY_PROFILE_COUNT; ++i) {
    (void)readProfile(i, profiles[i]);
  }
}

bool queueProfile(uint8_t index, const Modern2UsbHotkeyProfile& profile) {
  Modern2UsbHotkeyProfile current{};
  (void)readProfile(index, current);
  if (sameProfile(current, profile)) {
    return false;
  }
  pending[index] = profile;
  pendingValid[index] = true;
  persistenceWindow.reset();
  return true;
}

void queueChangedProfiles(
    const Modern2UsbHotkeyProfile (&before)[MODERN2USB_HOTKEY_PROFILE_COUNT],
    const Modern2UsbHotkeyProfile (&after)[MODERN2USB_HOTKEY_PROFILE_COUNT]) {
  for (uint8_t i = 0; i < MODERN2USB_HOTKEY_PROFILE_COUNT; ++i) {
    if (!sameProfile(before[i], after[i])) {
      pending[i] = after[i];
      pendingValid[i] = true;
    }
  }
  persistenceWindow.reset();
}

void flushIfAllowed() {
  if (!settingsPersistenceProtectedSessionActive()) {
    // Mutations are accepted into the RAM overlay even if this immediate flash
    // publication fails. The explicit flush API reports failure and retries.
    (void)modern2usbHotkeyProfilesPersistenceFlushNow();
  }
}

}  // namespace

bool modern2usbHotkeyProfileRead(const Modern2UsbHotkeyProfileKey& key,
                                 Modern2UsbHotkeyProfile& profile) {
  if (!keyValid(key) || !storageLayoutValid()) {
    return false;
  }
  for (uint8_t i = 0; i < MODERN2USB_HOTKEY_PROFILE_COUNT; ++i) {
    Modern2UsbHotkeyProfile candidate{};
    if (readProfile(i, candidate) && sameKey(candidate.key, key)) {
      profile = candidate;
      return true;
    }
  }
  return false;
}

bool modern2usbHotkeyProfileUpsert(
    const Modern2UsbHotkeyProfile& input) {
  if (!storageLayoutValid()) {
    return false;
  }

  Modern2UsbHotkeyProfile next = input;
  next.flags |= MODERN2USB_HOTKEY_PROFILE_VALID;
  if (!sanitizeProfile(next)) {
    return false;
  }

  Modern2UsbHotkeyProfile before[MODERN2USB_HOTKEY_PROFILE_COUNT]{};
  readAllProfiles(before);

  uint8_t target = 0xFF;
  uint8_t firstEmpty = 0xFF;
  uint8_t oldest = 0;
  uint8_t oldestOrder = 0;
  for (uint8_t i = 0; i < MODERN2USB_HOTKEY_PROFILE_COUNT; ++i) {
    if (hasValidFlag(before[i])) {
      if (sameKey(before[i].key, next.key)) {
        target = i;
        break;
      }
      if (before[i].order >= oldestOrder) {
        oldest = i;
        oldestOrder = before[i].order;
      }
    } else if (firstEmpty == 0xFF) {
      firstEmpty = i;
    }
  }

  if (target != 0xFF && sameUserContent(before[target], next)) {
    // Re-saving identical content is a true no-op: no revision change, no LRU
    // churn, and no EEPROM transaction.
    return true;
  }
  if (target == 0xFF) {
    target = firstEmpty != 0xFF ? firstEmpty : oldest;
  }

  Modern2UsbHotkeyProfile after[MODERN2USB_HOTKEY_PROFILE_COUNT]{};
  memcpy(after, before, sizeof(after));
  next.order = 0;
  after[target] = next;
  for (uint8_t i = 0; i < MODERN2USB_HOTKEY_PROFILE_COUNT; ++i) {
    if (i == target || !hasValidFlag(after[i])) {
      continue;
    }
    if (after[i].order < 0xFE) {
      ++after[i].order;
    }
  }

  queueChangedProfiles(before, after);
  ++revision;
  flushIfAllowed();
  return true;
}

bool modern2usbHotkeyProfileRemove(
    const Modern2UsbHotkeyProfileKey& key) {
  if (!keyValid(key) || !storageLayoutValid()) {
    return false;
  }
  for (uint8_t i = 0; i < MODERN2USB_HOTKEY_PROFILE_COUNT; ++i) {
    Modern2UsbHotkeyProfile profile{};
    if (!readProfile(i, profile) || !sameKey(profile.key, key)) {
      continue;
    }
    resetProfile(profile);
    if (queueProfile(i, profile)) {
      ++revision;
      flushIfAllowed();
    }
    return true;
  }
  return true;
}

bool modern2usbHotkeyProfilesClear() {
  if (!storageLayoutValid()) {
    return false;
  }
  bool changed = false;
  for (uint8_t i = 0; i < MODERN2USB_HOTKEY_PROFILE_COUNT; ++i) {
    Modern2UsbHotkeyProfile current{};
    (void)readProfile(i, current);
    Modern2UsbHotkeyProfile empty{};
    resetProfile(empty);
    changed = queueProfile(i, empty) || changed;
  }
  if (changed) {
    ++revision;
    flushIfAllowed();
  }
  return true;
}

uint32_t modern2usbHotkeyProfilesRevision() {
  return revision;
}

bool modern2usbHotkeyProfilesStorageLayoutValid() {
  return storageLayoutValid();
}

uint16_t modern2usbHotkeyProfilesStorageRequiredEnd() {
  // Profiles live in the existing raw Bluetooth-bond sector, not EEPROM.
  return 0;
}

uint16_t modern2usbHotkeyProfilesStorageRegionOffset() {
  return kStorageOffset;
}

uint16_t modern2usbHotkeyProfilesStorageRegionEnd() {
  return kStorageEnd;
}

void modern2usbHotkeyProfilesPersistenceService() {
  if (persistenceWindow.shouldFlush(
          modern2usbHotkeyProfilesPersistenceHasPending(),
          settingsPersistenceProtectedSessionActive(), millis())) {
    (void)modern2usbHotkeyProfilesPersistenceFlushNow();
  }
}

bool modern2usbHotkeyProfilesPersistenceFlushNow() {
  if (!storageLayoutValid()) {
    return false;
  }
  if (!modern2usbHotkeyProfilesPersistenceHasPending()) {
    persistenceWindow.reset();
    return true;
  }

  // Stage every changed profile into its inactive A/B slot, then publish the
  // shared sector once. The common sector editor preserves bond records.
  uint8_t* sector = nullptr;
  if (!sharedProfileFlashBeginEdit(sector)) return false;
  for (uint8_t i = 0; i < MODERN2USB_HOTKEY_PROFILE_COUNT; ++i) {
    if (pendingValid[i]) {
      stageRecord(sector, i, pending[i]);
    }
  }
  if (!sharedProfileFlashCommitEdit()) {
    persistenceWindow.reset();
    return false;
  }

  memset(pendingValid, 0, sizeof(pendingValid));
  persistenceWindow.reset();
  return true;
}

void modern2usbHotkeyProfilesPersistenceDiscardDeferred() {
  const bool changed = modern2usbHotkeyProfilesPersistenceHasPending();
  memset(pendingValid, 0, sizeof(pendingValid));
  persistenceWindow.reset();
  if (changed) {
    ++revision;
  }
}

bool modern2usbHotkeyProfilesPersistenceHasPending() {
  for (bool value : pendingValid) {
    if (value) {
      return true;
    }
  }
  return false;
}

#else

bool modern2usbHotkeyProfileRead(const Modern2UsbHotkeyProfileKey&,
                                 Modern2UsbHotkeyProfile&) { return false; }
bool modern2usbHotkeyProfileUpsert(const Modern2UsbHotkeyProfile&) { return false; }
bool modern2usbHotkeyProfileRemove(const Modern2UsbHotkeyProfileKey&) { return false; }
bool modern2usbHotkeyProfilesClear() { return true; }
uint32_t modern2usbHotkeyProfilesRevision() { return 0; }
bool modern2usbHotkeyProfilesStorageLayoutValid() { return true; }
uint16_t modern2usbHotkeyProfilesStorageRequiredEnd() { return 0; }
uint16_t modern2usbHotkeyProfilesStorageRegionOffset() { return 0; }
uint16_t modern2usbHotkeyProfilesStorageRegionEnd() { return 0; }
void modern2usbHotkeyProfilesPersistenceService() {}
bool modern2usbHotkeyProfilesPersistenceFlushNow() { return true; }
void modern2usbHotkeyProfilesPersistenceDiscardDeferred() {}
bool modern2usbHotkeyProfilesPersistenceHasPending() { return false; }

#endif
