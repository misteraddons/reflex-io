#pragma once

#include <stdint.h>

// Parking the USB-host core for a flash write, counted.
//
// Flash writes park core 1 in RAM first (usb_host_service_quiesce_for_flash),
// because some PIO-USB paths mask interrupts long enough to stall
// idleOtherCore(). Holds nest: the RP2040 updater holds the park for a whole
// transfer while settings-journal, learned-map and rollback saves take and
// drop their own, from the main loop or the USB interrupt. Core 1 stays
// parked until the last holder releases. With an on/off flag, the first
// release unparked core 1 under someone else's write.
//
// The counter is changed by read-modify-writes that pico_atomic makes atomic
// across both cores and interrupts. Release never goes below zero: the
// updater releases on every reset and failure path, whether it holds or not.
// This header has no SDK calls, so host tests run the code the firmware runs.
namespace usb_host_flash_quiesce {

inline void hold(uint32_t* holders) {
  __atomic_add_fetch(holders, 1u, __ATOMIC_SEQ_CST);
}

inline void release(uint32_t* holders) {
  uint32_t current = __atomic_load_n(holders, __ATOMIC_SEQ_CST);
  while (current != 0 &&
         !__atomic_compare_exchange_n(holders, &current, current - 1u, false,
                                      __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
  }
}

// Inlined into core 1's RAM-resident loop: no call may reach flash.
__attribute__((always_inline)) inline bool held(const uint32_t* holders) {
  return __atomic_load_n(holders, __ATOMIC_SEQ_CST) != 0;
}

// Caller side: hold, then wait until core 1 reports itself parked. A timeout
// drops only this caller's hold.
template <typename NowMs, typename Idle>
inline bool quiesce(uint32_t* holders, const bool* parked,
                    uint32_t timeout_ms, NowMs now_ms, Idle idle) {
  hold(holders);
  const uint32_t started_ms = now_ms();
  while (!__atomic_load_n(parked, __ATOMIC_SEQ_CST)) {
    if (static_cast<uint32_t>(now_ms() - started_ms) >= timeout_ms) {
      release(holders);
      return false;
    }
    idle();
  }
  return true;
}

// Core 1 side: park while anyone holds; true if it parked. `parked` is
// published before waiting and cleared after; a hold taken while it is being
// cleared is seen by the re-check, so core 1 never leaves under a holder that
// already saw it parked.
__attribute__((always_inline)) inline bool parkWhileHeld(
    const uint32_t* holders, bool* parked) {
  if (!held(holders)) return false;
  do {
    __atomic_store_n(parked, true, __ATOMIC_SEQ_CST);
    while (held(holders)) {
    }
    __atomic_store_n(parked, false, __ATOMIC_SEQ_CST);
  } while (held(holders));
  return true;
}

}  // namespace usb_host_flash_quiesce
