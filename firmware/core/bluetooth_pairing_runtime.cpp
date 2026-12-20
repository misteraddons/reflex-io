#include "../product_config.h"

#include "bluetooth_pairing_runtime.h"

#include <Arduino.h>

namespace {

BluetoothPairingStatus status = {};

#ifndef BLUETOOTH_PAIRING_TIMEOUT_MS
constexpr uint32_t kBluetoothPairingTimeoutMs = 30000;
#else
constexpr uint32_t kBluetoothPairingTimeoutMs = BLUETOOTH_PAIRING_TIMEOUT_MS;
#endif

bool buildSupportsBluetoothPairing() {
#ifdef ENABLE_BLUETOOTH_PAIRING
  return true;
#else
  return false;
#endif
}

void refreshPairingTimeout() {
  status.supported = buildSupportsBluetoothPairing();
  status.timeout_ms = kBluetoothPairingTimeoutMs;
  if (!status.supported || kBluetoothPairingTimeoutMs == 0) {
    return;
  }

  const uint32_t now = millis();
  const bool pendingTimedOut =
    status.pending &&
    status.last_request_ms != 0 &&
    now - status.last_request_ms >= kBluetoothPairingTimeoutMs;
  const bool activeTimedOut =
    status.active &&
    status.active_since_ms != 0 &&
    now - status.active_since_ms >= kBluetoothPairingTimeoutMs;
  if (!pendingTimedOut && !activeTimedOut) {
    return;
  }

  status.pending = false;
  status.active = false;
  status.last_success = false;
  status.last_complete_ms = now;
  status.last_end_reason = BLUETOOTH_PAIRING_END_TIMEOUT;
  status.failed_count++;
  status.timeout_count++;
}

}  // namespace

bool bluetooth_pairing_supported() {
  return buildSupportsBluetoothPairing();
}

void bluetooth_pairing_task() {
  refreshPairingTimeout();
}

void bluetooth_pairing_request(BluetoothPairingSource source) {
  refreshPairingTimeout();
  status.supported = buildSupportsBluetoothPairing();
  if (!status.supported) {
    status.failed_count++;
    status.last_success = false;
    status.last_complete_ms = millis();
    return;
  }

  status.pending = true;
  status.active = false;
  status.last_success = false;
  status.source = source;
  status.request_count++;
  status.last_request_ms = millis();
}

bool bluetooth_pairing_consume_request(BluetoothPairingSource* source) {
  refreshPairingTimeout();
  status.supported = buildSupportsBluetoothPairing();
  if (!status.supported || !status.pending) {
    return false;
  }

  if (source != nullptr) {
    *source = static_cast<BluetoothPairingSource>(status.source);
  }
  status.pending = false;
  status.accepted_count++;
  return true;
}

void bluetooth_pairing_set_active(BluetoothPairingSource source) {
  refreshPairingTimeout();
  status.supported = buildSupportsBluetoothPairing();
  if (!status.supported) {
    return;
  }

  status.pending = false;
  status.active = true;
  status.source = source;
  status.active_since_ms = millis();
}

void bluetooth_pairing_cancel() {
  refreshPairingTimeout();
  status.supported = buildSupportsBluetoothPairing();
  status.pending = false;
  status.active = false;
  status.last_success = false;
  status.last_complete_ms = millis();
  status.last_end_reason = BLUETOOTH_PAIRING_END_CANCELLED;
}

void bluetooth_pairing_complete(bool success) {
  refreshPairingTimeout();
  status.supported = buildSupportsBluetoothPairing();
  if (!status.supported) {
    return;
  }

  status.pending = false;
  status.active = false;
  status.last_success = success;
  status.last_complete_ms = millis();
  status.last_end_reason = success ? BLUETOOTH_PAIRING_END_SUCCESS
                                   : BLUETOOTH_PAIRING_END_FAILED;
  if (success) {
    status.completed_count++;
  } else {
    status.failed_count++;
  }
}

BluetoothPairingStatus bluetooth_pairing_status() {
  refreshPairingTimeout();
  return status;
}

void bluetooth_pairing_write_status(Print& out) {
  const BluetoothPairingStatus current = bluetooth_pairing_status();
  out.print(F("BTPAIR SUP="));
  out.print(current.supported ? 1 : 0);
  out.print(F(" PEND="));
  out.print(current.pending ? 1 : 0);
  out.print(F(" ACT="));
  out.print(current.active ? 1 : 0);
  out.print(F(" SRC="));
  out.print((int)current.source);
  out.print(F(" REQ="));
  out.print(current.request_count);
  out.print(F(" ACC="));
  out.print(current.accepted_count);
  out.print(F(" OK="));
  out.print(current.completed_count);
  out.print(F(" FAIL="));
  out.print(current.failed_count);
  out.print(F(" TO="));
  out.print(current.timeout_count);
  out.print(F(" LAST="));
  out.print(current.last_success ? 1 : 0);
  out.print(F(" TOM="));
  out.print(current.timeout_ms);
  out.print(F(" REQMS="));
  out.print(current.last_request_ms);
  out.print(F(" ACTMS="));
  out.print(current.active_since_ms);
  out.print(F(" DONEMS="));
  out.println(current.last_complete_ms);
}
