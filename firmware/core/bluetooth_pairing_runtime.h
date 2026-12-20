#pragma once

#include <Arduino.h>
#include <stdint.h>

enum BluetoothPairingSource : uint8_t {
  BLUETOOTH_PAIRING_SOURCE_NONE = 0,
  BLUETOOTH_PAIRING_SOURCE_RESET_BUTTON,
  BLUETOOTH_PAIRING_SOURCE_MENU,
  BLUETOOTH_PAIRING_SOURCE_SERIAL,
  BLUETOOTH_PAIRING_SOURCE_TRANSPORT,
};

// Why the most recent pairing window ended (BluetoothPairingStatus::last_end_reason).
enum BluetoothPairingEndReason : uint8_t {
  BLUETOOTH_PAIRING_END_NONE = 0,
  BLUETOOTH_PAIRING_END_SUCCESS,
  BLUETOOTH_PAIRING_END_FAILED,
  BLUETOOTH_PAIRING_END_TIMEOUT,
  BLUETOOTH_PAIRING_END_CANCELLED,
};

struct BluetoothPairingStatus {
  bool supported;
  bool pending;
  bool active;
  bool last_success;
  uint8_t source;
  uint32_t request_count;
  uint32_t accepted_count;
  uint32_t completed_count;
  uint32_t failed_count;
  uint32_t timeout_count;
  uint32_t timeout_ms;
  uint32_t last_request_ms;
  uint32_t active_since_ms;
  uint32_t last_complete_ms;
  uint8_t last_end_reason;
};

bool bluetooth_pairing_supported();
void bluetooth_pairing_task();
void bluetooth_pairing_request(BluetoothPairingSource source);
bool bluetooth_pairing_consume_request(BluetoothPairingSource* source);
void bluetooth_pairing_set_active(BluetoothPairingSource source);
void bluetooth_pairing_cancel();
void bluetooth_pairing_complete(bool success);
BluetoothPairingStatus bluetooth_pairing_status();
void bluetooth_pairing_write_status(Print& out);
