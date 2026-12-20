#pragma once

#include <stdint.h>

#include "esp32_spi_protocol.h"

// The RP2040 candidate's trial counts a sample healthy only when the last
// CRC-valid ESP32 packet is no older than this.
constexpr uint32_t kEsp32SpiRp2040TrialFreshPacketMaxAgeMs = 100;

// D2-03: whether an RP2040 update may be staged now. The candidate's health
// trial requires CRC-valid ESP32 bridge packets no older than
// `fresh_packet_max_age_ms`; staging while the bridge is down would install
// and then roll back every time. An ESP32 health trial is also allowed to
// finish first: the RP2040 restart would stop SPI under it.
//
// Returns ESP32_SPI_RP_UPDATE_ERROR_NONE, _BRIDGE_DOWN or _PEER_TRIAL.
// Recovery order when the ESP32 is down: update or repair the ESP32 first
// (USB serial route through the RP2040), then the RP2040; BOOTSEL UF2 needs
// no ESP32 at all.
inline uint8_t esp32SpiRp2040UpdateBlocker(
    bool bridge_seen, uint32_t packet_age_ms,
    uint32_t fresh_packet_max_age_ms, bool esp32_update_trial) {
  if (!bridge_seen || packet_age_ms > fresh_packet_max_age_ms) {
    return ESP32_SPI_RP_UPDATE_ERROR_BRIDGE_DOWN;
  }
  if (esp32_update_trial) return ESP32_SPI_RP_UPDATE_ERROR_PEER_TRIAL;
  return ESP32_SPI_RP_UPDATE_ERROR_NONE;
}
