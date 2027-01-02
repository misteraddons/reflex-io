#pragma once

#include <stdint.h>

namespace usb_host_hub_power_control {

constexpr uint8_t kInvalidPin = 0xFF;

// FE1.1S XRSTJ is active-low (>= 1 ms minimum); 10 ms pulse + 60 ms settle
// lets the 12 MHz crystal and internal PLL stabilize before PIO-USB reset.
constexpr uint32_t kHubResetPulseMs = 10;
constexpr uint32_t kHubResetSettleMs = 60;
constexpr uint32_t kPostHardwareHubResetKickCooldownMs = 1200;

// Hold downstream SY6280AAC port VBUS off long enough to discharge the 10 uF
// port bulk capacitor and downstream controller decoupling caps.
constexpr uint32_t kPortPowerOffMs = 150;

// Maps a physical FE1.1S downstream port number to its active-high SY6280 EN
// GPIO, or kInvalidPin for ports without a dedicated switch.
inline uint8_t portPowerPinForHubPort(uint8_t port,
                                      uint8_t leftRootPort,
                                      uint8_t rightRootPort,
                                      uint8_t leftPowerPin,
                                      uint8_t rightPowerPin) {
  if (port == 0) {
    return kInvalidPin;
  }
  if (port == leftRootPort) {
    return leftPowerPin;
  }
  if (port == rightRootPort) {
    return rightPowerPin;
  }
  return kInvalidPin;
}

// Escalate a root reconnect kick to a hardware FE1.1S XRSTJ pulse when:
//  - explicitly requested (forced),
//  - the onboard hub stopped answering IN tokens (hubSilent), or
//  - two soft SE0 root kicks already failed (exact escalation on kick #2 so
//    repeated follow-up kicks do not clobber a hub mid-enumeration).
inline bool shouldHardwareResetHub(bool forced,
                                   bool hubSilent,
                                   uint8_t priorRootKickCount) {
  return forced || hubSilent || priorRootKickCount == 2;
}

// Decide whether hub-port recovery should run the power-off/on cycle instead of
// retrying HCD_EVENT_DEVICE_ATTACH directly.
//  - Callers that require a bus-only USB PORT_RESET (e.g. MagicBoots S5's
//    882 ms post-unlock re-enumeration, where dropping 5 V VBUS wipes the DES
//    unlock) pass allowPowerCycle == false.
//  - At most one power cycle runs per recovery attempt (powerCycleDone == true
//    always advances to attach so a port whose C_PORT_CONNECTION was already
//    consumed by the hub interrupt endpoint cannot loop forever).
//  - Manual resets (!automatic) cycle power once so a hung device or auth
//    dongle gets a true 5 V VBUS drop on boards with port switches.
//  - Automatic recovery skips the power cycle when PORT_ENABLE is still set
//    (transient EP0 busy) and cycles power once when PORT_ENABLE was cleared
//    (aborted/disabled/unresponsive port).
inline bool shouldPowerCyclePortOnQuery(bool automatic,
                                        bool powerCycleDone,
                                        uint16_t portStatusBits,
                                        uint16_t portEnableBit,
                                        bool allowPowerCycle = true) {
  if (!allowPowerCycle) {
    return false;
  }
  if (powerCycleDone) {
    return false;
  }
  if (!automatic) {
    return true;
  }
  return (portStatusBits & portEnableBit) == 0;
}

// Decide whether early boot should pulse downstream SY6280AAC port VBUS LOW
// for kPortPowerOffMs before enabling 5 V:
//  - Cold power-on (!warmReset) already rose from 0 V; skip the 150 ms hold.
//  - Internal reboot hand-offs (Auto output/input probe or resolution, passive
//    mode, or firmware-update boot hold / rollback trial) must keep downstream
//    VBUS uninterrupted so controllers and auth dongles stay mounted across
//    multi-stage enumeration.
//  - User/button/serial/watchdog/RUN-pin warm resets cycle VBUS once so
//    stateful downstream USB accessories (MagicBoots S5, BooterX) receive a
//    true 5 V cold boot on boards with per-port power switches.
inline bool shouldCyclePortPowerOnBoot(bool warmReset,
                                       bool internalRebootHandoff) {
  return warmReset && !internalRebootHandoff;
}

}  // namespace usb_host_hub_power_control
