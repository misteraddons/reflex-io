#pragma once

#include <stdint.h>

// RP2040 recovery of a hung ESP32 (D2-09): after the bridge worked during
// this boot and then produced no valid packet for kEsp32HangTimeoutMs, pulse
// the ESP32's EN pin. A pulse into a hung OTA candidate also lets the
// rollback bootloader restore the previous image.
//
// Never while the RP2040 updates itself, the raw ROM-loader/flash bridge
// runs, a deliberate ESP32 reset or bootloader hold is in progress, the
// ESP32 UART may carry a flasher (esp32UartTrafficHoldsRecovery), or an
// ESP32 OTA was recently active. Retries are spaced and bounded; a valid
// packet re-arms them.
constexpr uint32_t kEsp32HangTimeoutMs = 5000;
constexpr uint32_t kEsp32RecoveryRetryMs = 30000;
constexpr uint8_t kEsp32RecoveryMaxAttempts = 3;

// ESP32 UART traffic. Binary bytes (SLIP frames from the ROM loader or
// esptool, 0xC0, or a flasher at another baud rate) hold the reset off for
// kEsp32UartBinaryHoldMs. Text holds it only during the first
// kEsp32UartTextHoldMaxMs of bridge silence, so an application that hangs
// but keeps logging is still reset.
constexpr uint32_t kEsp32UartQuietMs = 2000;
constexpr uint32_t kEsp32UartBinaryHoldMs = 10000;
constexpr uint32_t kEsp32UartTextHoldMaxMs = 60000;

inline bool esp32UartByteLooksBinary(uint8_t value) {
  return value >= 0x80u ||
      (value < 0x20u && value != '\t' && value != '\n' && value != '\r' &&
       value != 0x1Bu);
}

inline bool esp32UartTrafficHoldsRecovery(
    bool any_seen, uint32_t last_any_ms, bool binary_seen,
    uint32_t last_binary_ms, uint32_t bridge_silent_ms, uint32_t now_ms) {
  if (binary_seen &&
      static_cast<uint32_t>(now_ms - last_binary_ms) <
          kEsp32UartBinaryHoldMs) {
    return true;
  }
  return any_seen &&
      static_cast<uint32_t>(now_ms - last_any_ms) < kEsp32UartQuietMs &&
      bridge_silent_ms < kEsp32UartTextHoldMaxMs;
}

struct Esp32LinkRecoveryState {
  bool seen_since_boot;
  uint8_t attempts;
  uint32_t last_valid_ms;
  uint32_t last_reset_ms;
  uint32_t total_resets;
};

struct Esp32LinkRecoveryBlockers {
  bool rp2040_update_active;
  bool flash_bridge_active;
  bool deliberate_reset_hold;
  bool esp32_uart_active;
  bool esp32_update_recent;
};

inline void esp32LinkRecoveryNoteValidPacket(
    Esp32LinkRecoveryState& state, uint32_t now_ms) {
  state.seen_since_boot = true;
  state.last_valid_ms = now_ms;
  state.attempts = 0;
}

inline bool esp32LinkRecoveryBlocked(const Esp32LinkRecoveryBlockers& b) {
  return b.rp2040_update_active || b.flash_bridge_active ||
      b.deliberate_reset_hold || b.esp32_uart_active ||
      b.esp32_update_recent;
}

inline bool esp32LinkRecoveryShouldReset(
    const Esp32LinkRecoveryState& state,
    const Esp32LinkRecoveryBlockers& blockers, uint32_t now_ms) {
  if (!state.seen_since_boot || esp32LinkRecoveryBlocked(blockers) ||
      state.attempts >= kEsp32RecoveryMaxAttempts) {
    return false;
  }
  if (static_cast<uint32_t>(now_ms - state.last_valid_ms) <
      kEsp32HangTimeoutMs) {
    return false;
  }
  return state.attempts == 0 ||
      static_cast<uint32_t>(now_ms - state.last_reset_ms) >=
          kEsp32RecoveryRetryMs;
}

inline void esp32LinkRecoveryNoteReset(
    Esp32LinkRecoveryState& state, uint32_t now_ms) {
  state.last_reset_ms = now_ms;
  ++state.attempts;
  ++state.total_resets;
}
