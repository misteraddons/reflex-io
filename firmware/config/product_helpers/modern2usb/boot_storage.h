#pragma once

#include "../../../core/bluetooth_bond_storage.h"
#include "../../../core/esp32_rp2040_update.h"
#include "../../../output/bluetooth/modern2usb_bt_output.h"

inline void productAdjustBootConfiguration(
    DeviceEnum& mode, DeviceEnum& savedMode, outputMode_t& configuredMode) {
#if defined(FORCE_MODERN2USB_BRINGUP)
  mode = RZORD_USB;
  savedMode = mode;
  configuredMode = OUTPUT_MISTER;
#else
  (void)mode;
  (void)savedMode;
  (void)configuredMode;
#endif
}

inline void productInitializeOutputTransport(
    uint8_t transport, uint8_t wirelessPersona) {
#if ADAPT_POLICY_USB_BT_OUTPUT_SETTINGS
  modern2usbBtOutputInitialize(transport, wirelessPersona);
#else
  (void)transport;
  (void)wirelessPersona;
#endif
}

inline uint16_t productStorageRequiredEnd(uint16_t currentEnd) {
#ifdef ENABLE_BLUETOOTH_PAIRING
  return max(currentEnd, bluetoothBondEepromOccupiedEnd());
#else
  return currentEnd;
#endif
}

inline void productPreparePersistentStorage() {
#if defined(ENABLE_ESP32_RP2040_UPDATE)
  esp32Rp2040UpdatePrepareStorage();
#endif
}

inline bool productClearPersistentStorage() { return true; }
