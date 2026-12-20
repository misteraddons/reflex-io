#pragma once

#include <stdint.h>

#include "modern2usb_analog_policy.h"

constexpr uint8_t MODERN2USB_ANALOG_PROFILE_COUNT = 32;
constexpr uint8_t MODERN2USB_ANALOG_AXIS_COUNT = 4;
constexpr uint8_t MODERN2USB_ANALOG_STICK_COUNT = 2;

enum Modern2UsbAnalogTransport : uint8_t {
  MODERN2USB_ANALOG_TRANSPORT_NONE = 0,
  MODERN2USB_ANALOG_TRANSPORT_USB = 1,
  MODERN2USB_ANALOG_TRANSPORT_BLUETOOTH = 2,
};

enum Modern2UsbAnalogProfileFlags : uint8_t {
  MODERN2USB_ANALOG_PROFILE_VALID = 1u << 0,
  MODERN2USB_ANALOG_PROFILE_CENTER_VALID = 1u << 1,
  MODERN2USB_ANALOG_PROFILE_RANGE_VALID = 1u << 2,
};

struct __attribute__((packed, aligned(1))) Modern2UsbAnalogProfileKey {
  uint32_t fingerprint;
  uint8_t family;
  uint8_t transport;
};

struct __attribute__((packed, aligned(1))) Modern2UsbAnalogProfile {
  Modern2UsbAnalogProfileKey key;
  int16_t center[MODERN2USB_ANALOG_AXIS_COUNT];
  int16_t minimum[MODERN2USB_ANALOG_AXIS_COUNT];
  int16_t maximum[MODERN2USB_ANALOG_AXIS_COUNT];
  // Largest raw centered-stick excursion measured for left/right stick.
  // This is benchmark telemetry only and never changes controller output.
  uint16_t noise_peak[MODERN2USB_ANALOG_STICK_COUNT];
  uint8_t flags;
  uint8_t order;
};

struct __attribute__((packed, aligned(1))) Modern2UsbAnalogProfileList {
  Modern2UsbAnalogProfile profiles[MODERN2USB_ANALOG_PROFILE_COUNT];
};

static_assert(sizeof(Modern2UsbAnalogProfileKey) == 6,
              "MODERN2USB analog profile key must remain compact");
static_assert(sizeof(Modern2UsbAnalogProfile) == 36,
              "MODERN2USB analog profile must remain 36 bytes");
static_assert(sizeof(Modern2UsbAnalogProfileList) == 1152,
              "MODERN2USB analog profile list size changed");

bool modern2usbAnalogProfilesRead(Modern2UsbAnalogProfileList& list);
bool modern2usbAnalogProfileFind(
    const Modern2UsbAnalogProfileKey& key, Modern2UsbAnalogProfile& profile);
bool modern2usbAnalogProfileUpsert(const Modern2UsbAnalogProfile& profile);
bool modern2usbAnalogProfileRemove(const Modern2UsbAnalogProfileKey& key);
bool modern2usbAnalogProfilesClear();
bool modern2usbAnalogProfilesUpdaterStorageReady();
void modern2usbAnalogProfilesPersistenceService();
bool modern2usbAnalogProfilesPersistenceFlushNow();
void modern2usbAnalogProfilesPersistenceDiscardDeferred();
bool modern2usbAnalogProfilesPersistenceHasPending();

constexpr uint16_t MODERN2USB_AUX_SECTOR_CAPACITY = 1536;
constexpr uint16_t MODERN2USB_AUX_JVS_ANALOG_BASE = 0;
constexpr uint16_t MODERN2USB_AUX_JVS_PANEL_BASE = 128;
constexpr uint16_t MODERN2USB_AUX_JVS_ROLE_BASE = 256;
constexpr uint16_t MODERN2USB_AUX_DEVICE_REMAP_BASE = 320;

bool modern2usbAuxRecordRead(
    uint16_t baseOffset, uint16_t magic, void* payload, uint16_t payloadSize);
bool modern2usbAuxRecordWrite(
    uint16_t baseOffset, uint16_t magic, const void* payload, uint16_t payloadSize);
#if defined(REFLEX_HOST_TEST_SHARED_PROFILE_FLASH)
void modern2usbAuxSectorHostReset(uint8_t fill = 0xFF);
#endif
