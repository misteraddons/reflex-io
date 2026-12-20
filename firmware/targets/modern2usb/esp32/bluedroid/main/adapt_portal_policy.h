#pragma once

#include <stddef.h>
#include <stdint.h>

// Pure portal-coordinator policy shared by the ESP32 runtime and host tests.
// Keeping the time and coexistence decisions free of ESP-IDF state makes the
// exact boundary and wraparound behavior independently verifiable.
constexpr uint32_t kAdaptPortalSessionTimeoutMs = 15u * 60u * 1000u;

inline bool adaptPortalSessionTimedOut(bool active,
                                       uint32_t lastActivityMs,
                                       uint32_t nowMs) {
  return active &&
         static_cast<uint32_t>(nowMs - lastActivityMs) >=
             kAdaptPortalSessionTimeoutMs;
}

inline bool adaptPortalProvisioningConflict(bool active,
                                             bool provisioning,
                                             bool canSuspendBluetoothInput,
                                             bool radioBusy,
                                             bool transitionBusy) {
  return active && provisioning &&
         (canSuspendBluetoothInput ? transitionBusy : radioBusy);
}

inline bool adaptPortalStationConflict(bool active,
                                       bool provisioning,
                                       bool transitionBusy) {
  return active && !provisioning && transitionBusy;
}

inline bool adaptPortalShouldClose(bool updateMaintenance,
                                   bool provisioningConflict,
                                   bool stationConflict,
                                   bool sessionTimedOut) {
  return !updateMaintenance &&
         (provisioningConflict || stationConflict || sessionTimedOut);
}

inline bool adaptPortalStartIsBlocked(bool provisioningRequested,
                                      bool radioBusy,
                                      bool transitionBusy) {
  return provisioningRequested ? radioBusy : transitionBusy;
}

inline bool adaptPortalLanIdleSuspendEligible(
    bool active,
    bool provisioning,
    bool stationConnected,
    bool startPending,
    bool anyController,
    bool bluetoothConnected,
    bool pairingEnabled,
    bool ds3PairingArmed,
    bool outputTransitioning,
    bool reconnectPending,
    bool outputEnabled) {
  return active && !provisioning && stationConnected && !startPending &&
         !anyController && !bluetoothConnected && !pairingEnabled &&
         !ds3PairingArmed && !outputTransitioning && !reconnectPending &&
         !outputEnabled;
}

// RP2040 recovery without the session code. The code that guards Web Config
// is drawn on the RP2040's display, so a dead RP2040 leaves no way to log in.
// The ESP32 then opens home-LAN Web Config by itself, and requests without a
// session may stage an RP2040 updater package and run the SWD actions
// (adapt_rp2040_swd), nothing else, and only while all of these hold:
//  - the ESP32 last started from a power-on reset: someone plugged the unit
//    in, which stands in for reading the display (software resets do not
//    count);
//  - it is within kAdaptRecoveryWindowMs of that power-on;
//  - a home network is saved (the portal never opens a setup hotspot);
//  - the RP2040 has clocked no SPI transaction for kAdaptRecoveryQuietMs,
//    longer than the RP2040 install lease in adapt_link_health.h, so a USB or
//    BOOTSEL install in progress is not taken for a dead chip.
// Every package is checked for the Modern2USB product, layout and stage-3
// updater before SWD writes it. Unauthenticated LAN recovery is only permitted
// when update signatures are required (ADAPT_MODERN2USB_UPDATE_SIGNATURES != 0,
// core/modern2usb_update_policy.h). In open-source physical-access mode
// (signatures off, #50), firmware updates require physical access (USB, S1
// BOOTSEL, or physically opening Web Config and entering the OLED code), so
// unauthenticated LAN recovery stays disabled.
constexpr uint32_t kAdaptRecoveryQuietMs = 150000u;
constexpr uint64_t kAdaptRecoveryWindowMs = 30ull * 60ull * 1000ull;
// The RP2040 counts as answering when it clocked a transaction this recently.
constexpr uint32_t kAdaptRecoveryAliveMs = 1000u;
// Once it answers again, a recovery portal closes after this long unused; the
// page and the tool poll while an action runs.
constexpr uint32_t kAdaptRecoveryIdleCloseMs = 60000u;

// `lastTransactionMs` is 0 until the first transaction since boot. The SPI
// task stamps it at a higher priority than the main loop, so it can be a tick
// newer than the caller's `nowMs`; treat a negative signed delta as 0 ms of
// silence rather than a wrapped 49-day silence.
inline uint32_t adaptRecoveryQuietMs(uint32_t lastTransactionMs,
                                     uint32_t nowMs) {
  if (lastTransactionMs == 0) return nowMs;
  const uint32_t elapsed = static_cast<uint32_t>(nowMs - lastTransactionMs);
  return static_cast<int32_t>(elapsed) < 0 ? 0u : elapsed;
}

inline bool adaptRecoveryAllowed(bool powerOnBoot, bool wifiConfigured,
                                 uint32_t quietMs, uint64_t uptimeMs,
                                 bool signaturesRequired = true) {
  return signaturesRequired && powerOnBoot && wifiConfigured &&
         uptimeMs < kAdaptRecoveryWindowMs &&
         quietMs >= kAdaptRecoveryQuietMs;
}

inline bool adaptRecoveryShouldClose(uint32_t quietMs, uint32_t idleMs,
                                     bool actionRunning) {
  return !actionRunning && quietMs < kAdaptRecoveryAliveMs &&
         idleMs >= kAdaptRecoveryIdleCloseMs;
}

inline char adaptRecoveryLower(char value) {
  return value >= 'A' && value <= 'Z'
      ? static_cast<char>(value - 'A' + 'a') : value;
}

inline bool adaptRecoveryNameEqual(const char* left, size_t leftLength,
                                   const char* right) {
  size_t index = 0;
  for (; index < leftLength; ++index) {
    if (right[index] == '\0' ||
        adaptRecoveryLower(left[index]) != adaptRecoveryLower(right[index])) {
      return false;
    }
  }
  return right[index] == '\0';
}

inline bool adaptRecoveryIpv4(const char* host, size_t length) {
  unsigned groups = 0;
  size_t position = 0;
  while (groups < 4) {
    unsigned value = 0;
    size_t digits = 0;
    while (position < length && host[position] >= '0' &&
           host[position] <= '9' && digits < 3) {
      value = value * 10u + static_cast<unsigned>(host[position] - '0');
      ++position;
      ++digits;
    }
    if (digits == 0 || value > 255u) return false;
    ++groups;
    if (groups == 4) break;
    if (position >= length || host[position] != '.') return false;
    ++position;
  }
  return position == length;
}

// The Host header of a request made without a session. Only an IPv4 literal
// or this unit's own DHCP name, bare or under a local-only suffix, passes, so
// a public domain rebound to the unit's address cannot drive it from a page.
inline bool adaptRecoveryHostAllowed(const char* host, const char* hostname) {
  if (host == nullptr || hostname == nullptr || hostname[0] == '\0') {
    return false;
  }
  size_t length = 0;
  while (host[length] != '\0' && host[length] != ':') ++length;
  if (host[length] == ':') {
    size_t port = length + 1;
    if (host[port] == '\0') return false;
    for (; host[port] != '\0'; ++port) {
      if (host[port] < '0' || host[port] > '9') return false;
    }
  }
  if (length > 0 && host[length - 1] == '.') --length;
  if (length == 0) return false;
  if (adaptRecoveryIpv4(host, length)) return true;
  size_t nameLength = 0;
  while (hostname[nameLength] != '\0') ++nameLength;
  if (length < nameLength) return false;
  for (size_t index = 0; index < nameLength; ++index) {
    if (adaptRecoveryLower(host[index]) != adaptRecoveryLower(hostname[index])) {
      return false;
    }
  }
  if (length == nameLength) return true;
  if (host[nameLength] != '.') return false;
  static constexpr const char* kLocalSuffixes[] = {
      "local", "lan", "home", "localdomain", "home.arpa", "internal"};
  for (const char* suffix : kLocalSuffixes) {
    if (adaptRecoveryNameEqual(host + nameLength + 1,
                               length - nameLength - 1, suffix)) {
      return true;
    }
  }
  return false;
}

// Wi-Fi setup Connect. A WPA3 (SAE) login takes about 6.5 KB of DRAM at its
// peak, measured on the bench (2026-11-10); with under 2 KB it fails on the
// ESP32 before the router sees it. Setup with no phone attached leaves about
// 32 KB, but a phone's page requests briefly took that to about 1 KB, and the
// owner's Connect started in that dip. So the attempt waits until the dip has
// passed, and only so long: after kAdaptCandidateMemoryWaitMs it starts anyway
// and the log shows the shortfall.
constexpr size_t kAdaptCandidateDramFree = 16u * 1024u;
constexpr size_t kAdaptCandidateDramLargest = 10u * 1024u;
constexpr uint32_t kAdaptCandidateMemoryWaitMs = 8000u;

inline bool adaptCandidateMemoryReady(size_t dramFree, size_t dramLargest) {
  return dramFree >= kAdaptCandidateDramFree &&
         dramLargest >= kAdaptCandidateDramLargest;
}

inline bool adaptCandidateMayStart(size_t dramFree, size_t dramLargest,
                                   uint32_t waitedMs) {
  return adaptCandidateMemoryReady(dramFree, dramLargest) ||
         waitedMs >= kAdaptCandidateMemoryWaitMs;
}

// `startedAtMs` is 0 until esp_wifi_connect() has run, and can be a tick later
// than the `nowMs` the service loop read before starting it; neither counts
// toward the timeout.
inline bool adaptCandidateTimedOut(uint32_t startedAtMs, uint32_t nowMs,
                                   uint32_t timeoutMs) {
  return startedAtMs != 0 &&
         static_cast<int32_t>(nowMs - startedAtMs) >=
             static_cast<int32_t>(timeoutMs);
}
