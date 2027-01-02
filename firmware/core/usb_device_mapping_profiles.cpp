#include "../product_config.h"
#include "usb_device_mapping_profiles.h"

#include <Arduino.h>
#include <string.h>

#include "controller_frame_state.h"
#include "device_runtime_state.h"
#include "modern2usb_analog_profiles.h"
#include "modern2usb_hotkey_profiles.h"
#include "remap_pairs.h"
#include "settings_persistence_deferred.h"
#include "../output/output_runtime_product_policy.h"
#include "../output/output_runtime_state.h"
#if defined(ENABLE_INPUT_USB_BT) && \
    !defined(REFLEX_HOST_TEST_SHARED_PROFILE_FLASH)
#include "../input/usb_bt_composite/Input_UsbBt.h"
#endif

#if defined(ADAPT_CAP_PER_DEVICE_OUTPUT_REMAPS) && \
    (defined(ARDUINO_ARCH_RP2040) || \
     defined(REFLEX_HOST_TEST_SHARED_PROFILE_FLASH))

namespace {

constexpr uint16_t kDeviceMappingMagic = 0x444D;  // DM
static_assert(MODERN2USB_AUX_DEVICE_REMAP_BASE +
                      2u * (10u + sizeof(UsbDeviceMappingProfileList)) <=
                  MODERN2USB_AUX_SECTOR_CAPACITY,
              "per-device mapping profiles exceed auxiliary sector capacity");

UsbDeviceMappingProfileList g_list{};
bool g_loaded = false;
bool g_dirty = false;
uint32_t g_revision = 1;
uint32_t g_lastEditMs = 0;
SettingsPersistenceSafeWindow g_persistenceWindow{};

// Batch back-to-back remap edits (serial sequences or Adapt.html clicks) into a
// single journaled flash write instead of stalling Core 1 PIO-USB mid-swap.
constexpr uint32_t kEditQuietMs = 600;

// A journaled flash write pauses Core 1 PIO-USB long enough for high-rate USB
// pads (e.g. Switch 2 Pro) to briefly detach and re-enumerate (~1 s). Keep each
// player's pre-flush identity across that window so follow-up edits still land
// on the controller's own map instead of silently falling through to Global.
constexpr uint32_t kPostFlushIdentityGraceMs = 2500;

struct PostFlushPlayerIdentity {
  bool valid = false;
  uint16_t vid = 0;
  uint16_t pid = 0;
  uint32_t fingerprint = 0;
  uint32_t token = 0;
};

PostFlushPlayerIdentity g_postFlushIdentity[MAX_USB_OUT]{};
bool g_postFlushGraceActive = false;
uint32_t g_postFlushAtMs = 0;

void clearPostFlushGrace() {
  g_postFlushGraceActive = false;
  g_postFlushAtMs = 0;
  for (auto& slot : g_postFlushIdentity) {
    slot = {};
  }
}

bool postFlushGraceValid(uint8_t logicalPlayer) {
  if (!g_postFlushGraceActive || logicalPlayer >= MAX_USB_OUT) return false;
  if (static_cast<uint32_t>(millis() - g_postFlushAtMs) >=
      kPostFlushIdentityGraceMs) {
    clearPostFlushGrace();
    return false;
  }
  return g_postFlushIdentity[logicalPlayer].valid;
}

// An identity lookup copies controller descriptors and hashes them, and a saved
// map is needed several times per frame. Between lookups, trust the answer while
// the same source owns the player.
constexpr uint32_t kIdentityRecheckMs = 50;

struct RuntimePortCache {
  uint32_t connection_token = 0;
  uint32_t revision = 0;
  uint32_t checked_ms = 0;
  uint32_t owner = 0;
  uint8_t active_output = 0xFF;
  uint8_t output = 0xFF;
  bool valid = false;
  bool has_custom = false;
  uint8_t remaps[REMAP_MAX_BUTTONS]{};
};

RuntimePortCache g_portCache[MAX_USB_OUT]{};

#if defined(REFLEX_HOST_TEST_SHARED_PROFILE_FLASH)
struct HostPlayerIdentity {
  bool active = false;
  uint16_t vid = 0;
  uint16_t pid = 0;
  uint32_t fingerprint = 0;
  uint32_t token = 0;
};
HostPlayerIdentity g_hostIdentities[MAX_USB_OUT]{};
#endif

#if !defined(REFLEX_HOST_TEST_SHARED_PROFILE_FLASH)
uint32_t fnvAppend(uint32_t hash, const void* data, size_t len) {
  const auto* bytes = static_cast<const uint8_t*>(data);
  for (size_t i = 0; i < len; ++i) {
    hash ^= bytes[i];
    hash *= 16777619u;
  }
  return hash;
}
#endif

outputMode_t normalizeDeviceMappingOutput(outputMode_t selectedOutput) {
#if defined(ADAPT_CAP_JVS_SLAVE_EGRESS)
  if (selectedOutput == OUTPUT_JVS) {
    return OUTPUT_JVS;
  }
#endif
  const outputMode_t canonical = canonicalizeOutputMode(selectedOutput);
  if (canonical == OUTPUT_AUTO) {
    return remapPairOutputFor(OUTPUT_AUTO);
  }
  const outputMode_t configured = sanitizeConfiguredOutputMode(canonical);
  if (configured == OUTPUT_XINPUT2P && !is_xinput2p_output_enabled()) {
    return OUTPUT_MISTER;
  }
  if (configured == OUTPUT_XBOXONE) {
    return productAllowsXboxOneRuntimeOutput() ? OUTPUT_XBOXONE : OUTPUT_MISTER;
  }
  return configured;
}

void resetEntry(UsbDeviceMappingProfile& entry) {
  memset(&entry, 0, sizeof(entry));
  entry.order = 0xFF;
  for (uint8_t i = 0; i < REMAP_RECORD_BUTTONS; ++i) {
    entry.remaps[i] = i;
  }
}

bool entryValid(const UsbDeviceMappingProfile& entry) {
  return (entry.flags & USB_DEVICE_MAPPING_VALID) != 0 &&
         (entry.flags & (USB_DEVICE_MAPPING_HAS_REMAP |
                         USB_DEVICE_MAPPING_HAS_JVS_PROFILE)) != 0 &&
         (entry.key.vid != 0 || entry.key.fingerprint != 0);
}

bool isDefaultRemapForOutput(uint8_t output, const uint8_t* remaps) {
  for (uint8_t i = 0; i < REMAP_RECORD_BUTTONS; ++i) {
    if (remaps[i] !=
        defaultRemapTargetForOutput(static_cast<outputMode_t>(output), i)) {
      return false;
    }
  }
  return true;
}

void sanitizeList(UsbDeviceMappingProfileList& list) {
  for (uint8_t i = 0; i < USB_DEVICE_MAPPING_PROFILE_COUNT; ++i) {
    UsbDeviceMappingProfile& entry = list.profiles[i];
    if (!entryValid(entry)) {
      resetEntry(entry);
      continue;
    }
    entry.flags &= static_cast<uint8_t>(
        USB_DEVICE_MAPPING_VALID | USB_DEVICE_MAPPING_HAS_REMAP |
        USB_DEVICE_MAPPING_HAS_JVS_PROFILE);
    if (entry.key.output != OUTPUT_JVS) {
      entry.flags &= ~USB_DEVICE_MAPPING_HAS_JVS_PROFILE;
      entry.jvs_profile = 0;
    }
    for (uint8_t b = 0; b < REMAP_RECORD_BUTTONS; ++b) {
      const bool allowJvsOff =
#if defined(ADAPT_CAP_JVS_SLAVE_EGRESS)
          (entry.key.output == OUTPUT_JVS && entry.remaps[b] == kJvsRemapOff);
#else
          false;
#endif
      if (entry.remaps[b] >= REMAP_MAX_BUTTONS && !allowJvsOff) {
        entry.remaps[b] = defaultRemapTargetForOutput(
            static_cast<outputMode_t>(entry.key.output), b);
      }
    }
    if ((entry.flags & (USB_DEVICE_MAPPING_HAS_REMAP |
                        USB_DEVICE_MAPPING_HAS_JVS_PROFILE)) == 0) {
      resetEntry(entry);
    }
  }
}

void ensureLoaded() {
  if (g_loaded) return;
  g_loaded = true;
  memset(&g_list, 0, sizeof(g_list));
  if (!modern2usbAuxRecordRead(MODERN2USB_AUX_DEVICE_REMAP_BASE,
                               kDeviceMappingMagic, &g_list, sizeof(g_list))) {
    memset(&g_list, 0, sizeof(g_list));
  }
  sanitizeList(g_list);
}

void compactOrder(uint8_t touchedSlot) {
  uint8_t touchedOld = touchedSlot < USB_DEVICE_MAPPING_PROFILE_COUNT
      ? g_list.profiles[touchedSlot].order
      : 0xFE;
  for (uint8_t i = 0; i < USB_DEVICE_MAPPING_PROFILE_COUNT; ++i) {
    if (!entryValid(g_list.profiles[i])) {
      g_list.profiles[i].order = 0xFF;
      continue;
    }
    if (i == touchedSlot) {
      g_list.profiles[i].order = 0;
    } else if (g_list.profiles[i].order <= touchedOld &&
               g_list.profiles[i].order < 0xFE) {
      ++g_list.profiles[i].order;
    }
  }
}

int findExactSlot(const UsbDeviceMappingKey& key) {
  for (uint8_t i = 0; i < USB_DEVICE_MAPPING_PROFILE_COUNT; ++i) {
    if (entryValid(g_list.profiles[i]) &&
        memcmp(&g_list.profiles[i].key, &key, sizeof(key)) == 0) {
      return i;
    }
  }
  return -1;
}

uint8_t allocateSlot() {
  uint8_t oldest = 0;
  uint8_t oldestOrder = 0;
  for (uint8_t i = 0; i < USB_DEVICE_MAPPING_PROFILE_COUNT; ++i) {
    if (!entryValid(g_list.profiles[i])) return i;
    if (g_list.profiles[i].order >= oldestOrder) {
      oldestOrder = g_list.profiles[i].order;
      oldest = i;
    }
  }
  resetEntry(g_list.profiles[oldest]);
  return oldest;
}

void markModified() {
  g_dirty = true;
  if (++g_revision == 0) g_revision = 1;
  g_lastEditMs = millis();
  g_persistenceWindow.reset();
}

// Which physical controller feeds a player. It changes at once when another
// pad takes the player over.
uint32_t playerOwnerTag(uint8_t port) {
#if defined(REFLEX_HOST_TEST_SHARED_PROFILE_FLASH)
  return g_hostIdentities[port].token;
#elif defined(ENABLE_INPUT_USB_BT)
  const UsbBtSlotOwner owner = usbBtLogicalPlayerOwner(port);
  return (static_cast<uint32_t>(owner.source) << 8) | owner.source_slot;
#else
  return port;
#endif
}

// Most adapters save no per-controller map, so the frame loop can skip the
// identity lookups.
bool anyRemapSaved() {
  static uint32_t countedRevision = 0;
  static bool saved = false;
  ensureLoaded();
  if (countedRevision != g_revision) {
    countedRevision = g_revision;
    saved = false;
    for (const UsbDeviceMappingProfile& entry : g_list.profiles) {
      if (entryValid(entry) && (entry.flags & USB_DEVICE_MAPPING_HAS_REMAP)) {
        saved = true;
      }
    }
  }
  return saved;
}

// A controller without its own entry uses the map shared by every controller.
bool sharedMapIsDefault(uint8_t output) {
  uint8_t shared[REMAP_MAX_BUTTONS];
  readRemapsForPair(RZORD_USB, static_cast<outputMode_t>(output), shared);
  uint8_t record[REMAP_RECORD_BUTTONS];
  remapTableToRecord(record, shared);
  return isDefaultRemapForOutput(output, record);
}

RuntimePortCache* refreshPortCache(uint8_t port) {
  if (port >= MAX_USB_OUT) return nullptr;
  RuntimePortCache& cache = g_portCache[port];
  if (deviceMode != RZORD_USB || port >= max_devices ||
      !controllerFrameConst(port).connected) {
    cache = RuntimePortCache{};
    return nullptr;
  }
  const outputMode_t activeOut = get_effective_output_mode();
  const uint32_t owner = playerOwnerTag(port);
  const uint32_t now = millis();
  if (cache.valid && cache.owner == owner && cache.revision == g_revision &&
      cache.active_output == static_cast<uint8_t>(activeOut) &&
      now - cache.checked_ms < kIdentityRecheckMs) {
    return &cache;
  }
  const outputMode_t resolvedOut = normalizeDeviceMappingOutput(activeOut);
  UsbDeviceMappingKey key{};
  uint32_t token = 0;
  if (!usbDeviceMappingKeyForPlayer(port, resolvedOut, key, &token) ||
      token == 0) {
    cache = RuntimePortCache{};
    return nullptr;
  }
  if (!cache.valid || cache.connection_token != token ||
      cache.revision != g_revision ||
      cache.output != static_cast<uint8_t>(resolvedOut)) {
    cache.connection_token = token;
    cache.revision = g_revision;
    cache.output = static_cast<uint8_t>(resolvedOut);
    cache.valid = true;
    cache.has_custom = usbDeviceMappingReadRemaps(key, cache.remaps);
  }
  cache.owner = owner;
  cache.active_output = static_cast<uint8_t>(activeOut);
  cache.checked_ms = now;
  return &cache;
}

bool liveIdentityForPlayer(uint8_t logicalPlayer, uint16_t& vid, uint16_t& pid,
                           uint32_t& fingerprint,
                           uint32_t* connectionToken = nullptr) {
  vid = 0;
  pid = 0;
  fingerprint = 0;
  if (connectionToken) *connectionToken = 0;
  if (logicalPlayer >= MAX_USB_OUT) return false;

#if defined(REFLEX_HOST_TEST_SHARED_PROFILE_FLASH)
  if (g_hostIdentities[logicalPlayer].active) {
    vid = g_hostIdentities[logicalPlayer].vid;
    pid = g_hostIdentities[logicalPlayer].pid;
    fingerprint = g_hostIdentities[logicalPlayer].fingerprint;
    if (connectionToken) {
      *connectionToken = g_hostIdentities[logicalPlayer].token;
    }
    return true;
  }
  return false;
#else
  Modern2UsbHotkeyProfileKey hkKey{};
  uint32_t known = 0, present = 0, token = 0;
  if (!modern2usbHotkeyKeyForController(logicalPlayer, hkKey) ||
      !modern2usbHotkeyControllerCapabilities(logicalPlayer, known, present,
                                              token) ||
      token == 0) {
    return false;
  }
  vid = hkKey.vid;
  pid = hkKey.pid;
  uint32_t hash = 2166136261u;
  hash = fnvAppend(hash, &hkKey.report_fingerprint,
                   sizeof(hkKey.report_fingerprint));
  hash = fnvAppend(hash, &hkKey.transport, sizeof(hkKey.transport));
  hash = fnvAppend(hash, &hkKey.protocol, sizeof(hkKey.protocol));
  hash = fnvAppend(hash, &hkKey.report_id, sizeof(hkKey.report_id));
  hash = fnvAppend(hash, hkKey.identity, sizeof(hkKey.identity));
  fingerprint = hash ? hash : 1u;
  if (connectionToken) *connectionToken = token;
  return true;
#endif
}

}  // namespace

bool usbDeviceMappingIdentityForPlayer(uint8_t logicalPlayer, uint16_t& vid,
                                       uint16_t& pid, uint32_t& fingerprint,
                                       uint32_t* connectionToken) {
  uint32_t liveToken = 0;
  if (liveIdentityForPlayer(logicalPlayer, vid, pid, fingerprint, &liveToken)) {
    if (connectionToken) *connectionToken = liveToken;
    // Keep the post-flush snapshot armed while the pre-flush token is still
    // lingering before Core 1 PIO-USB reports the detach; clear it once the
    // controller re-enumerates (new token) or another controller takes the slot.
    if (logicalPlayer < MAX_USB_OUT &&
        g_postFlushIdentity[logicalPlayer].valid &&
        liveToken != g_postFlushIdentity[logicalPlayer].token) {
      g_postFlushIdentity[logicalPlayer].valid = false;
    }
    return true;
  }
  if (postFlushGraceValid(logicalPlayer)) {
    const PostFlushPlayerIdentity& saved = g_postFlushIdentity[logicalPlayer];
    vid = saved.vid;
    pid = saved.pid;
    fingerprint = saved.fingerprint;
    if (connectionToken) *connectionToken = saved.token;
    return true;
  }
  return false;
}

bool usbDeviceMappingHasPostFlushGraceForPlayer(uint8_t logicalPlayer) {
  if (logicalPlayer >= MAX_USB_OUT) return false;
  uint16_t vid = 0, pid = 0;
  uint32_t fp = 0, liveToken = 0;
  if (liveIdentityForPlayer(logicalPlayer, vid, pid, fp, &liveToken)) {
    if (g_postFlushIdentity[logicalPlayer].valid &&
        liveToken != g_postFlushIdentity[logicalPlayer].token) {
      g_postFlushIdentity[logicalPlayer].valid = false;
    }
    return false;
  }
  return postFlushGraceValid(logicalPlayer);
}

bool usbDeviceMappingHasIdentityForPlayer(uint8_t logicalPlayer) {
  uint16_t vid = 0, pid = 0;
  uint32_t fp = 0;
  return usbDeviceMappingIdentityForPlayer(logicalPlayer, vid, pid, fp, nullptr);
}

bool usbDeviceMappingKeyForPlayer(uint8_t logicalPlayer,
                                  outputMode_t selectedOutput,
                                  UsbDeviceMappingKey& key,
                                  uint32_t* connectionToken) {
  key = {};
  uint16_t vid = 0, pid = 0;
  uint32_t fp = 0;
  if (!usbDeviceMappingIdentityForPlayer(logicalPlayer, vid, pid, fp,
                                         connectionToken)) {
    return false;
  }
  key.vid = vid;
  key.pid = pid;
  key.fingerprint = fp;
  key.output = static_cast<uint8_t>(normalizeDeviceMappingOutput(selectedOutput));
  return true;
}

bool usbDeviceMappingReadRemaps(const UsbDeviceMappingKey& key,
                                uint8_t (&remaps)[REMAP_MAX_BUTTONS]) {
  ensureLoaded();
  const int slot = findExactSlot(key);
  if (slot < 0 ||
      !(g_list.profiles[slot].flags & USB_DEVICE_MAPPING_HAS_REMAP)) {
    return false;
  }
  remapTableFromRecord(remaps, g_list.profiles[slot].remaps);
  sanitizeRemapValuesForMode(RZORD_USB, remaps);
  return true;
}

bool usbDeviceMappingWriteRemaps(const UsbDeviceMappingKey& key,
                                 const uint8_t (&remaps)[REMAP_MAX_BUTTONS]) {
  if (key.vid == 0 && key.fingerprint == 0) return false;
  ensureLoaded();
  uint8_t sanitized[REMAP_MAX_BUTTONS];
  memcpy(sanitized, remaps, sizeof(sanitized));
  sanitizeRemapValuesForMode(RZORD_USB, sanitized);

  uint8_t record[REMAP_RECORD_BUTTONS];
  remapTableToRecord(record, sanitized);
  const bool isDefault = isDefaultRemapForOutput(key.output, record);

  int slot = findExactSlot(key);
  // While the shared map holds something else, defaults need an entry too:
  // without one the controller would fall back to that shared map.
  if (isDefault && sharedMapIsDefault(key.output)) {
    if (slot >= 0) {
      g_list.profiles[slot].flags &= ~USB_DEVICE_MAPPING_HAS_REMAP;
      for (uint8_t i = 0; i < REMAP_RECORD_BUTTONS; ++i) {
        g_list.profiles[slot].remaps[i] = defaultRemapTargetForOutput(
            static_cast<outputMode_t>(key.output), i);
      }
      if ((g_list.profiles[slot].flags & USB_DEVICE_MAPPING_HAS_JVS_PROFILE) ==
          0) {
        resetEntry(g_list.profiles[slot]);
      }
      markModified();
    }
    return true;
  }

  if (slot >= 0 &&
      (g_list.profiles[slot].flags & USB_DEVICE_MAPPING_HAS_REMAP) &&
      memcmp(g_list.profiles[slot].remaps, record, sizeof(record)) == 0) {
    return true;
  }

  if (slot < 0) {
    slot = allocateSlot();
    resetEntry(g_list.profiles[slot]);
    g_list.profiles[slot].key = key;
  }
  memcpy(g_list.profiles[slot].remaps, record, sizeof(record));
  g_list.profiles[slot].flags |=
      static_cast<uint8_t>(USB_DEVICE_MAPPING_VALID |
                           USB_DEVICE_MAPPING_HAS_REMAP);
  compactOrder(static_cast<uint8_t>(slot));
  markModified();
  return true;
}

bool usbDeviceMappingReadJvsProfile(uint16_t vid, uint16_t pid,
                                    uint32_t fingerprint,
                                    uint8_t& jvsProfile) {
  ensureLoaded();
  const UsbDeviceMappingKey key{vid, pid, fingerprint,
                                static_cast<uint8_t>(OUTPUT_JVS)};
  const int slot = findExactSlot(key);
  if (slot < 0 ||
      !(g_list.profiles[slot].flags & USB_DEVICE_MAPPING_HAS_JVS_PROFILE)) {
    return false;
  }
  jvsProfile = g_list.profiles[slot].jvs_profile;
  return true;
}

bool usbDeviceMappingWriteJvsProfile(uint16_t vid, uint16_t pid,
                                     uint32_t fingerprint,
                                     uint8_t jvsProfile) {
  if (vid == 0 && fingerprint == 0) return false;
  ensureLoaded();
  const UsbDeviceMappingKey key{vid, pid, fingerprint,
                                static_cast<uint8_t>(OUTPUT_JVS)};
  int slot = findExactSlot(key);
  if (slot >= 0 &&
      (g_list.profiles[slot].flags & USB_DEVICE_MAPPING_HAS_JVS_PROFILE) &&
      g_list.profiles[slot].jvs_profile == jvsProfile) {
    return true;
  }
  if (slot < 0) {
    slot = allocateSlot();
    resetEntry(g_list.profiles[slot]);
    g_list.profiles[slot].key = key;
    for (uint8_t i = 0; i < REMAP_RECORD_BUTTONS; ++i) {
      g_list.profiles[slot].remaps[i] =
          defaultRemapTargetForOutput(OUTPUT_JVS, i);
    }
  }
  g_list.profiles[slot].jvs_profile = jvsProfile;
  g_list.profiles[slot].flags |=
      static_cast<uint8_t>(USB_DEVICE_MAPPING_VALID |
                           USB_DEVICE_MAPPING_HAS_JVS_PROFILE);
  compactOrder(static_cast<uint8_t>(slot));
  markModified();
  return true;
}

bool usbDeviceMappingReadForPlayer(uint8_t logicalPlayer,
                                   outputMode_t selectedOutput,
                                   uint8_t (&remaps)[REMAP_MAX_BUTTONS]) {
  UsbDeviceMappingKey key{};
  if (!usbDeviceMappingKeyForPlayer(logicalPlayer, selectedOutput, key)) {
    return false;
  }
  return usbDeviceMappingReadRemaps(key, remaps);
}

bool usbDeviceMappingWriteForPlayer(
    uint8_t logicalPlayer, outputMode_t selectedOutput,
    const uint8_t (&remaps)[REMAP_MAX_BUTTONS]) {
  UsbDeviceMappingKey key{};
  if (!usbDeviceMappingKeyForPlayer(logicalPlayer, selectedOutput, key)) {
    return false;
  }
  return usbDeviceMappingWriteRemaps(key, remaps);
}

bool usbDeviceMappingReadPlayerJvsProfile(uint8_t logicalPlayer,
                                          uint8_t& jvsProfile) {
  uint16_t vid = 0, pid = 0;
  uint32_t fp = 0;
  if (!usbDeviceMappingIdentityForPlayer(logicalPlayer, vid, pid, fp)) {
    return false;
  }
  return usbDeviceMappingReadJvsProfile(vid, pid, fp, jvsProfile);
}

bool usbDeviceMappingWritePlayerJvsProfile(uint8_t logicalPlayer,
                                           uint8_t jvsProfile) {
  uint16_t vid = 0, pid = 0;
  uint32_t fp = 0;
  if (!usbDeviceMappingIdentityForPlayer(logicalPlayer, vid, pid, fp)) {
    return false;
  }
  return usbDeviceMappingWriteJvsProfile(vid, pid, fp, jvsProfile);
}

const uint8_t* usbDeviceMappingRuntimeRemapsForPort(
    uint8_t port, const uint8_t (&fallback)[REMAP_MAX_BUTTONS]) {
  RuntimePortCache* cache = refreshPortCache(port);
  return (cache != nullptr && cache->has_custom) ? cache->remaps : fallback;
}

bool usbDeviceMappingAnyRuntimePortHasRemap() {
  if (deviceMode != RZORD_USB || !anyRemapSaved()) return false;
  for (uint8_t port = 0; port < max_devices && port < MAX_USB_OUT; ++port) {
    RuntimePortCache* cache = refreshPortCache(port);
    if (cache != nullptr && cache->has_custom) return true;
  }
  return false;
}

bool usbDeviceMappingClear() {
  ensureLoaded();
  for (uint8_t i = 0; i < USB_DEVICE_MAPPING_PROFILE_COUNT; ++i) {
    resetEntry(g_list.profiles[i]);
  }
  g_dirty = true;
  if (++g_revision == 0) g_revision = 1;
  return usbDeviceMappingPersistenceFlushNow();
}

uint32_t usbDeviceMappingRevision() {
  return g_revision;
}

void usbDeviceMappingPersistenceService() {
  const uint32_t now = millis();
  if (!g_dirty || static_cast<uint32_t>(now - g_lastEditMs) < kEditQuietMs) {
    g_persistenceWindow.reset();
    return;
  }
  if (g_persistenceWindow.shouldFlush(
          g_dirty, settingsPersistenceProtectedSessionActive(), now)) {
    (void)usbDeviceMappingPersistenceFlushNow();
  }
}

bool usbDeviceMappingPersistenceFlushNow() {
  if (!g_dirty) {
    g_persistenceWindow.reset();
    return true;
  }
  ensureLoaded();
  PostFlushPlayerIdentity snapshot[MAX_USB_OUT]{};
  bool anySnapshot = false;
  for (uint8_t player = 0; player < MAX_USB_OUT; ++player) {
    uint16_t vid = 0, pid = 0;
    uint32_t fp = 0, token = 0;
    if (liveIdentityForPlayer(player, vid, pid, fp, &token)) {
      snapshot[player] = {true, vid, pid, fp, token};
      anySnapshot = true;
    } else if (postFlushGraceValid(player)) {
      snapshot[player] = g_postFlushIdentity[player];
      anySnapshot = true;
    }
  }
  if (!modern2usbAuxRecordWrite(MODERN2USB_AUX_DEVICE_REMAP_BASE,
                                kDeviceMappingMagic, &g_list, sizeof(g_list))) {
    g_persistenceWindow.reset();
    return false;
  }
  if (anySnapshot) {
    for (uint8_t player = 0; player < MAX_USB_OUT; ++player) {
      g_postFlushIdentity[player] = snapshot[player];
    }
    g_postFlushAtMs = millis();
    g_postFlushGraceActive = true;
  }
  g_dirty = false;
  g_persistenceWindow.reset();
  return true;
}

void usbDeviceMappingPersistenceDiscardDeferred() {
  if (g_dirty) {
    g_loaded = false;
    g_dirty = false;
    if (++g_revision == 0) g_revision = 1;
  }
  g_persistenceWindow.reset();
}

bool usbDeviceMappingPersistenceHasPending() {
  return g_dirty;
}

#if defined(REFLEX_HOST_TEST_SHARED_PROFILE_FLASH)
void usbDeviceMappingHostReset() {
  g_loaded = false;
  g_dirty = false;
  g_lastEditMs = 0;
  ++g_revision;
  g_persistenceWindow.reset();
  clearPostFlushGrace();
  for (auto& entry : g_portCache) {
    entry = {};
  }
  for (auto& id : g_hostIdentities) {
    id = {};
  }
}

void usbDeviceMappingHostSetPlayerIdentity(uint8_t logicalPlayer, bool active,
                                           uint16_t vid, uint16_t pid,
                                           uint32_t fingerprint,
                                           uint32_t connectionToken) {
  if (logicalPlayer >= MAX_USB_OUT) return;
  g_hostIdentities[logicalPlayer] = {
      active, vid, pid, fingerprint, connectionToken ? connectionToken : 1u};
}
#endif

#else

bool usbDeviceMappingIdentityForPlayer(uint8_t, uint16_t& vid, uint16_t& pid,
                                       uint32_t& fingerprint,
                                       uint32_t* connectionToken) {
  vid = 0;
  pid = 0;
  fingerprint = 0;
  if (connectionToken) *connectionToken = 0;
  return false;
}
bool usbDeviceMappingHasIdentityForPlayer(uint8_t) { return false; }
bool usbDeviceMappingHasPostFlushGraceForPlayer(uint8_t) { return false; }
bool usbDeviceMappingKeyForPlayer(uint8_t, outputMode_t,
                                  UsbDeviceMappingKey& key,
                                  uint32_t* connectionToken) {
  key = {};
  if (connectionToken) *connectionToken = 0;
  return false;
}
bool usbDeviceMappingReadRemaps(const UsbDeviceMappingKey&,
                                uint8_t (&)[REMAP_MAX_BUTTONS]) {
  return false;
}
bool usbDeviceMappingWriteRemaps(const UsbDeviceMappingKey&,
                                 const uint8_t (&)[REMAP_MAX_BUTTONS]) {
  return false;
}
bool usbDeviceMappingReadJvsProfile(uint16_t, uint16_t, uint32_t, uint8_t&) {
  return false;
}
bool usbDeviceMappingWriteJvsProfile(uint16_t, uint16_t, uint32_t, uint8_t) {
  return false;
}
bool usbDeviceMappingReadForPlayer(uint8_t, outputMode_t,
                                   uint8_t (&)[REMAP_MAX_BUTTONS]) {
  return false;
}
bool usbDeviceMappingWriteForPlayer(uint8_t, outputMode_t,
                                    const uint8_t (&)[REMAP_MAX_BUTTONS]) {
  return false;
}
bool usbDeviceMappingReadPlayerJvsProfile(uint8_t, uint8_t&) { return false; }
bool usbDeviceMappingWritePlayerJvsProfile(uint8_t, uint8_t) { return false; }
const uint8_t* usbDeviceMappingRuntimeRemapsForPort(
    uint8_t, const uint8_t (&fallback)[REMAP_MAX_BUTTONS]) {
  return fallback;
}
bool usbDeviceMappingAnyRuntimePortHasRemap() { return false; }
bool usbDeviceMappingClear() { return true; }
uint32_t usbDeviceMappingRevision() { return 0; }
void usbDeviceMappingPersistenceService() {}
bool usbDeviceMappingPersistenceFlushNow() { return true; }
void usbDeviceMappingPersistenceDiscardDeferred() {}
bool usbDeviceMappingPersistenceHasPending() { return false; }
#if defined(REFLEX_HOST_TEST_SHARED_PROFILE_FLASH)
void usbDeviceMappingHostReset() {}
void usbDeviceMappingHostSetPlayerIdentity(uint8_t, bool, uint16_t, uint16_t,
                                           uint32_t, uint32_t) {}
#endif

#endif
