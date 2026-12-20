#include "../../product_config.h"

#include "jvs_panel_map.h"

#ifdef ENABLE_INPUT_JVS

#include "jvs_analog_config.h"
#include "../../core/eeprom_helper.h"
#if defined(ADAPT_CAP_JVS_DUAL_ROLE)
#include "../../core/modern2usb_analog_profiles.h"
#endif
#if defined(ADAPT_CAP_DEFERRED_SETTINGS_PERSISTENCE) || defined(REFLEX_HOST_TEST_DEFERRED_SETTINGS)
#include <Arduino.h>

#include "../../core/settings_persistence_deferred.h"
#include "../../core/settings_persistence_policy.h"
#endif

namespace {

#if !(defined(PRODUCT_JVSIO2USB_PS5DIAG) && \
      !defined(PS5_DIAG_USE_PERSISTED_SETTINGS))
constexpr uint16_t kJvsPanelMapMagic = 0x4a50;  // JP
#if !defined(ADAPT_CAP_JVS_DUAL_ROLE)
constexpr uint16_t kJvsPanelMapRecordSize =
    PERSISTED_BLOCK_HEADER_SIZE + sizeof(JvsPanelMap);
#endif
#endif

JvsPanelMap activeMap = jvsPanelMapEmpty();

#if !(defined(PRODUCT_JVSIO2USB_PS5DIAG) && \
      !defined(PS5_DIAG_USE_PERSISTED_SETTINGS))
#if defined(ADAPT_CAP_JVS_DUAL_ROLE)
bool writeMapNow(const JvsPanelMap& map) {
  return modern2usbAuxRecordWrite(
      MODERN2USB_AUX_JVS_PANEL_BASE, kJvsPanelMapMagic, &map, sizeof(map));
}
#else
// Follows the JVS Analog A/B pair, which already ends the EEPROM chain on
// JVSIO2USB (it has no appended input modes), so no stored record moves.
uint16_t recordBase() {
  return jvsAnalogStorageRequiredEnd();
}

bool writeMapNow(const JvsPanelMap& map) {
  return ensurePersistedRecordAB(recordBase(), kJvsPanelMapRecordSize,
                                 kJvsPanelMapMagic, map);
}
#endif

#if defined(ADAPT_CAP_DEFERRED_SETTINGS_PERSISTENCE) || defined(REFLEX_HOST_TEST_DEFERRED_SETTINGS)
// A PS4/PS5 session holds the save in RAM, like every other setting
// (settings_persistence_deferred.cpp); activeMap is already live.
bool mapPending = false;
SettingsPersistenceSafeWindow mapWindow{};
#endif
#endif

}  // namespace

const JvsPanelMap& jvsPanelGetMap() {
  return activeMap;
}

#if !(defined(PRODUCT_JVSIO2USB_PS5DIAG) && \
      !defined(PS5_DIAG_USE_PERSISTED_SETTINGS))

void jvsPanelLoadMap() {
#if defined(ADAPT_CAP_DEFERRED_SETTINGS_PERSISTENCE) || defined(REFLEX_HOST_TEST_DEFERRED_SETTINGS)
  if (mapPending) {
    return;  // The held save is newer than the stored record.
  }
#endif
  JvsPanelMap loaded{};
#if defined(ADAPT_CAP_JVS_DUAL_ROLE)
  if (!modern2usbAuxRecordRead(
          MODERN2USB_AUX_JVS_PANEL_BASE, kJvsPanelMapMagic,
          &loaded, sizeof(loaded))) {
    activeMap = jvsPanelMapEmpty();
    return;
  }
#else
  uint8_t slot = 0;
  uint16_t generation = 0;
  if (!readLatestPersistedRecordAB(
          recordBase(),
          kJvsPanelMapRecordSize,
          kJvsPanelMapMagic,
          slot,
          generation,
          loaded)) {
    activeMap = jvsPanelMapEmpty();
    return;
  }
#endif
  jvsPanelMapSanitize(loaded);
  activeMap = loaded;
}

void jvsPanelSaveMap(const JvsPanelMap& map) {
  JvsPanelMap sanitized = map;
  jvsPanelMapSanitize(sanitized);
  activeMap = sanitized;
#if defined(ADAPT_CAP_DEFERRED_SETTINGS_PERSISTENCE) || defined(REFLEX_HOST_TEST_DEFERRED_SETTINGS)
  if (mapPending || settingsPersistenceProtectedSessionActive()) {
    mapPending = true;
    mapWindow.reset();
    return;
  }
  if (!writeMapNow(sanitized)) {
    mapPending = true;  // Retried by the persistence service.
    mapWindow.reset();
  }
#else
  (void)writeMapNow(sanitized);
#endif
}

void jvsPanelClearMap() {
  jvsPanelSaveMap(jvsPanelMapEmpty());
}

uint16_t jvsPanelStorageRequiredEnd() {
#if defined(ADAPT_CAP_JVS_DUAL_ROLE)
  return 0;
#else
  return recordBase() + PERSISTED_AB_SLOT_COUNT * kJvsPanelMapRecordSize;
#endif
}

void jvsPanelPersistenceService() {
#if defined(ADAPT_CAP_DEFERRED_SETTINGS_PERSISTENCE) || defined(REFLEX_HOST_TEST_DEFERRED_SETTINGS)
  if (mapWindow.shouldFlush(mapPending,
                            settingsPersistenceProtectedSessionActive(),
                            millis())) {
    (void)jvsPanelPersistenceFlushNow();
  }
#endif
}

bool jvsPanelPersistenceFlushNow() {
#if defined(ADAPT_CAP_DEFERRED_SETTINGS_PERSISTENCE) || defined(REFLEX_HOST_TEST_DEFERRED_SETTINGS)
  mapWindow.reset();
  if (!mapPending) {
    return true;
  }
  if (!writeMapNow(activeMap)) {
    return false;
  }
  mapPending = false;
#endif
  return true;
}

void jvsPanelPersistenceDiscardDeferred() {
#if defined(ADAPT_CAP_DEFERRED_SETTINGS_PERSISTENCE) || defined(REFLEX_HOST_TEST_DEFERRED_SETTINGS)
  mapPending = false;
  mapWindow.reset();
#endif
}

bool jvsPanelPersistenceHasPending() {
#if defined(ADAPT_CAP_DEFERRED_SETTINGS_PERSISTENCE) || defined(REFLEX_HOST_TEST_DEFERRED_SETTINGS)
  return mapPending;
#else
  return false;
#endif
}

#else

// PS5 timing diagnostics begin only the compact settings region (see
// jvs_analog_config_storage.cpp): a learned panel lasts for this boot.
void jvsPanelLoadMap() {
  activeMap = jvsPanelMapEmpty();
}

void jvsPanelSaveMap(const JvsPanelMap& map) {
  activeMap = map;
  jvsPanelMapSanitize(activeMap);
}

void jvsPanelClearMap() {
  activeMap = jvsPanelMapEmpty();
}

uint16_t jvsPanelStorageRequiredEnd() {
  return 0;
}

void jvsPanelPersistenceService() {}
bool jvsPanelPersistenceFlushNow() { return true; }
void jvsPanelPersistenceDiscardDeferred() {}
bool jvsPanelPersistenceHasPending() { return false; }

#endif

#else

const JvsPanelMap& jvsPanelGetMap() {
  static const JvsPanelMap empty = jvsPanelMapEmpty();
  return empty;
}

void jvsPanelLoadMap() {}
void jvsPanelSaveMap(const JvsPanelMap&) {}
void jvsPanelClearMap() {}
uint16_t jvsPanelStorageRequiredEnd() { return 0; }
void jvsPanelPersistenceService() {}
bool jvsPanelPersistenceFlushNow() { return true; }
void jvsPanelPersistenceDiscardDeferred() {}
bool jvsPanelPersistenceHasPending() { return false; }

#endif
