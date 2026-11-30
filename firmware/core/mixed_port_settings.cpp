#include "../product_config.h"

#include "mixed_port_settings.h"

#if ADAPT_POLICY_MIXED_RETRO_INPUT
#include "button_chord_remap.h"
#include "eeprom_helper.h"
#include "persisted_input_mode.h"
#include "settings_persistence_deferred.h"
#include "../input/mixed/input_mixed_runtime_state.h"

namespace {

struct MixedPortRecord {
  uint8_t port[2];
};

constexpr uint16_t kMixedPortMagic = 0x4D50;  // MP
constexpr uint16_t kRecordSize = PERSISTED_BLOCK_HEADER_SIZE + sizeof(MixedPortRecord);
constexpr uint16_t kRecordBase = SETTINGS_SPARE_RECORD_REGION_BASE + SETTINGS_SPARE_MIXED_PORT_OFFSET;
constexpr uint16_t kRecordEnd = kRecordBase + PERSISTED_AB_SLOT_COUNT * kRecordSize;
static_assert(kRecordEnd <= SETTINGS_SPARE_RECORD_REGION_BASE + SETTINGS_SPARE_DUAL_MERGE_OFFSET,
              "mixed ports must fit before the other spare settings slots");

bool storageAvailable() {
  return buttonChordStorageOccupiedEnd() == buttonChordStorageRequiredEnd() &&
         EEPROM.length() >= kRecordEnd;
}

DeviceEnum decodeMode(uint8_t persistedId) {
  const DeviceEnum mode = deviceModeFromPersistedInputModeId(persistedId);
  return inputMixedPortChoiceSupported(mode) ? mode : RZORD_AUTODETECT;
}

}  // namespace

MixedPortSettings readMixedPortSettings() {
  MixedPortRecord record{};
  uint8_t slot = 0;
  uint16_t generation = 0;
  if (!storageAvailable() ||
      !readLatestPersistedRecordAB(kRecordBase, kRecordSize, kMixedPortMagic,
                                   slot, generation, record)) {
    return {};
  }
  const MixedPortSettings settings{{decodeMode(record.port[0]), decodeMode(record.port[1])}};
  return inputMixedPortChoicesCompatible(settings.port[0], settings.port[1])
      ? settings : MixedPortSettings{};
}

bool saveMixedPortSettings(const MixedPortSettings& settings) {
  const auto p1 = settings.port[0];
  const auto p2 = settings.port[1];
  if (!storageAvailable() || settingsPersistenceProtectedSessionActive() ||
      !inputMixedPortChoiceSupported(p1) || !inputMixedPortChoiceSupported(p2) ||
      !inputMixedPortChoicesCompatible(p1, p2)) {
    return false;
  }
  const MixedPortRecord record{{persistedInputModeId(p1), persistedInputModeId(p2)}};
  return ensurePersistedRecordAB(kRecordBase, kRecordSize, kMixedPortMagic, record);
}
#endif
