#include "../../product_config.h"

#include "jvs_analog_config.h"

#ifdef ENABLE_INPUT_JVS

#include "../../core/button_chord_remap.h"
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
constexpr uint16_t kJvsAnalogConfigMagic = 0x4a41;  // JA
#if !defined(ADAPT_CAP_JVS_DUAL_ROLE)
constexpr uint16_t kJvsAnalogConfigRecordSize =
    PERSISTED_BLOCK_HEADER_SIZE + sizeof(JvsAnalogConfig);
#endif
#endif

JvsAnalogConfig activeConfig = jvsAnalogDefaultConfig();

#if !(defined(PRODUCT_JVSIO2USB_PS5DIAG) && \
      !defined(PS5_DIAG_USE_PERSISTED_SETTINGS))
#if defined(ADAPT_CAP_JVS_DUAL_ROLE)
bool writeConfigNow(const JvsAnalogConfig& config) {
  return modern2usbAuxRecordWrite(
      MODERN2USB_AUX_JVS_ANALOG_BASE, kJvsAnalogConfigMagic,
      &config, sizeof(config));
}
#else
uint16_t recordBase() {
  return buttonChordStorageRequiredEnd();
}

bool writeConfigNow(const JvsAnalogConfig& config) {
  return ensurePersistedRecordAB(recordBase(), kJvsAnalogConfigRecordSize,
                                 kJvsAnalogConfigMagic, config);
}
#endif

#if defined(ADAPT_CAP_DEFERRED_SETTINGS_PERSISTENCE) || defined(REFLEX_HOST_TEST_DEFERRED_SETTINGS)
// A PS4/PS5 session holds the save in RAM, like every other setting
// (settings_persistence_deferred.cpp); activeConfig is already live.
bool configPending = false;
SettingsPersistenceSafeWindow configWindow{};
#endif
#endif

}  // namespace

const JvsAnalogConfig& jvsAnalogGetConfig() {
  return activeConfig;
}

#if !(defined(PRODUCT_JVSIO2USB_PS5DIAG) && \
      !defined(PS5_DIAG_USE_PERSISTED_SETTINGS))

void jvsAnalogLoadConfig() {
#if defined(ADAPT_CAP_DEFERRED_SETTINGS_PERSISTENCE) || defined(REFLEX_HOST_TEST_DEFERRED_SETTINGS)
  if (configPending) {
    return;  // The held save is newer than the stored record.
  }
#endif
  JvsAnalogConfig loaded{};
#if defined(ADAPT_CAP_JVS_DUAL_ROLE)
  if (!modern2usbAuxRecordRead(
          MODERN2USB_AUX_JVS_ANALOG_BASE, kJvsAnalogConfigMagic,
          &loaded, sizeof(loaded))) {
    activeConfig = jvsAnalogDefaultConfig();
    return;
  }
#else
  uint8_t slot = 0;
  uint16_t generation = 0;
  if (!readLatestPersistedRecordAB(
          recordBase(),
          kJvsAnalogConfigRecordSize,
          kJvsAnalogConfigMagic,
          slot,
          generation,
          loaded)) {
    activeConfig = jvsAnalogDefaultConfig();
    return;
  }
#endif
  jvsAnalogSanitize(loaded);
  activeConfig = loaded;
}

void jvsAnalogSaveConfig(const JvsAnalogConfig& config) {
  JvsAnalogConfig sanitized = config;
  jvsAnalogSanitize(sanitized);
  activeConfig = sanitized;
#if defined(ADAPT_CAP_DEFERRED_SETTINGS_PERSISTENCE) || defined(REFLEX_HOST_TEST_DEFERRED_SETTINGS)
  if (configPending || settingsPersistenceProtectedSessionActive()) {
    configPending = true;
    configWindow.reset();
    return;
  }
  if (!writeConfigNow(sanitized)) {
    configPending = true;  // Retried by the persistence service.
    configWindow.reset();
  }
#else
  (void)writeConfigNow(sanitized);
#endif
}

void jvsAnalogClearConfig() {
  jvsAnalogSaveConfig(jvsAnalogDefaultConfig());
}

uint16_t jvsAnalogStorageRequiredEnd() {
#if defined(ADAPT_CAP_JVS_DUAL_ROLE)
  return 0;
#else
  return recordBase() +
         PERSISTED_AB_SLOT_COUNT * kJvsAnalogConfigRecordSize;
#endif
}

void jvsAnalogPersistenceService() {
#if defined(ADAPT_CAP_DEFERRED_SETTINGS_PERSISTENCE) || defined(REFLEX_HOST_TEST_DEFERRED_SETTINGS)
  if (configWindow.shouldFlush(configPending,
                               settingsPersistenceProtectedSessionActive(),
                               millis())) {
    (void)jvsAnalogPersistenceFlushNow();
  }
#endif
}

bool jvsAnalogPersistenceFlushNow() {
#if defined(ADAPT_CAP_DEFERRED_SETTINGS_PERSISTENCE) || defined(REFLEX_HOST_TEST_DEFERRED_SETTINGS)
  configWindow.reset();
  if (!configPending) {
    return true;
  }
  if (!writeConfigNow(activeConfig)) {
    return false;
  }
  configPending = false;
#endif
  return true;
}

void jvsAnalogPersistenceDiscardDeferred() {
#if defined(ADAPT_CAP_DEFERRED_SETTINGS_PERSISTENCE) || defined(REFLEX_HOST_TEST_DEFERRED_SETTINGS)
  configPending = false;
  configWindow.reset();
#endif
}

bool jvsAnalogPersistenceHasPending() {
#if defined(ADAPT_CAP_DEFERRED_SETTINGS_PERSISTENCE) || defined(REFLEX_HOST_TEST_DEFERRED_SETTINGS)
  return configPending;
#else
  return false;
#endif
}

#else

// PS5 timing diagnostics intentionally begin only the compact settings EEPROM
// region. Keep JVS menu experiments live for the current boot without reading
// or writing the normal record at the end of the 4 KiB allocation.
void jvsAnalogLoadConfig() {
  activeConfig = jvsAnalogDefaultConfig();
}

void jvsAnalogSaveConfig(const JvsAnalogConfig& config) {
  activeConfig = config;
  jvsAnalogSanitize(activeConfig);
}

void jvsAnalogClearConfig() {
  activeConfig = jvsAnalogDefaultConfig();
}

uint16_t jvsAnalogStorageRequiredEnd() {
  return 0;
}

void jvsAnalogPersistenceService() {}
bool jvsAnalogPersistenceFlushNow() { return true; }
void jvsAnalogPersistenceDiscardDeferred() {}
bool jvsAnalogPersistenceHasPending() { return false; }

#endif

#else

const JvsAnalogConfig& jvsAnalogGetConfig() {
  static const JvsAnalogConfig empty = jvsAnalogDefaultConfig();
  return empty;
}

void jvsAnalogLoadConfig() {}
void jvsAnalogSaveConfig(const JvsAnalogConfig&) {}
void jvsAnalogClearConfig() {}
uint16_t jvsAnalogStorageRequiredEnd() { return 0; }
void jvsAnalogPersistenceService() {}
bool jvsAnalogPersistenceFlushNow() { return true; }
void jvsAnalogPersistenceDiscardDeferred() {}
bool jvsAnalogPersistenceHasPending() { return false; }

#endif
