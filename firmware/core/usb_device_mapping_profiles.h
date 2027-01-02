#pragma once

#include <stdint.h>

#include "remap_table.h"

constexpr uint8_t USB_DEVICE_MAPPING_PROFILE_COUNT = 16;

enum UsbDeviceMappingFlags : uint8_t {
  USB_DEVICE_MAPPING_VALID = 0x01,
  USB_DEVICE_MAPPING_HAS_REMAP = 0x02,
  USB_DEVICE_MAPPING_HAS_JVS_PROFILE = 0x04,
};

struct __attribute__((packed, aligned(1))) UsbDeviceMappingKey {
  uint16_t vid;
  uint16_t pid;
  uint32_t fingerprint;
  uint8_t output;
};

struct __attribute__((packed, aligned(1))) UsbDeviceMappingProfile {
  UsbDeviceMappingKey key;
  uint8_t flags;
  uint8_t jvs_profile;
  uint8_t order;
  uint8_t remaps[REMAP_RECORD_BUTTONS];
};

struct __attribute__((packed, aligned(1))) UsbDeviceMappingProfileList {
  UsbDeviceMappingProfile profiles[USB_DEVICE_MAPPING_PROFILE_COUNT];
};

static_assert(sizeof(UsbDeviceMappingKey) == 9,
              "UsbDeviceMappingKey layout changed");
static_assert(sizeof(UsbDeviceMappingProfile) == 31,
              "UsbDeviceMappingProfile layout changed");
static_assert(sizeof(UsbDeviceMappingProfileList) == 496,
              "UsbDeviceMappingProfileList layout changed");

bool usbDeviceMappingIdentityForPlayer(uint8_t logical_player, uint16_t& vid,
                                       uint16_t& pid, uint32_t& fingerprint,
                                       uint32_t* connection_token = nullptr);
bool usbDeviceMappingHasIdentityForPlayer(uint8_t logical_player);
bool usbDeviceMappingHasPostFlushGraceForPlayer(uint8_t logical_player);
bool usbDeviceMappingKeyForPlayer(uint8_t logical_player,
                                  outputMode_t selected_output,
                                  UsbDeviceMappingKey& key,
                                  uint32_t* connection_token = nullptr);

bool usbDeviceMappingReadRemaps(const UsbDeviceMappingKey& key,
                                uint8_t (&remaps)[REMAP_MAX_BUTTONS]);
bool usbDeviceMappingWriteRemaps(const UsbDeviceMappingKey& key,
                                 const uint8_t (&remaps)[REMAP_MAX_BUTTONS]);
bool usbDeviceMappingReadJvsProfile(uint16_t vid, uint16_t pid,
                                    uint32_t fingerprint, uint8_t& jvs_profile);
bool usbDeviceMappingWriteJvsProfile(uint16_t vid, uint16_t pid,
                                     uint32_t fingerprint, uint8_t jvs_profile);

bool usbDeviceMappingReadForPlayer(uint8_t logical_player,
                                   outputMode_t selected_output,
                                   uint8_t (&remaps)[REMAP_MAX_BUTTONS]);
bool usbDeviceMappingWriteForPlayer(uint8_t logical_player,
                                    outputMode_t selected_output,
                                    const uint8_t (&remaps)[REMAP_MAX_BUTTONS]);
bool usbDeviceMappingReadPlayerJvsProfile(uint8_t logical_player,
                                          uint8_t& jvs_profile);
bool usbDeviceMappingWritePlayerJvsProfile(uint8_t logical_player,
                                           uint8_t jvs_profile);

const uint8_t* usbDeviceMappingRuntimeRemapsForPort(
    uint8_t port, const uint8_t (&fallback)[REMAP_MAX_BUTTONS]);
bool usbDeviceMappingAnyRuntimePortHasRemap();

bool usbDeviceMappingClear();
uint32_t usbDeviceMappingRevision();
void usbDeviceMappingPersistenceService();
bool usbDeviceMappingPersistenceFlushNow();
void usbDeviceMappingPersistenceDiscardDeferred();
bool usbDeviceMappingPersistenceHasPending();

#if defined(REFLEX_HOST_TEST_SHARED_PROFILE_FLASH)
void usbDeviceMappingHostReset();
void usbDeviceMappingHostSetPlayerIdentity(uint8_t logical_player, bool active,
                                           uint16_t vid, uint16_t pid,
                                           uint32_t fingerprint,
                                           uint32_t connection_token = 1);
#endif
