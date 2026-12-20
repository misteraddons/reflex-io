#pragma once

#include <stdint.h>

// Retry and bookkeeping rules for the USB-host input path. They are kept free
// of TinyUSB so the host tests run the code the firmware runs.
namespace usb_host_input_retry {

// HID interfaces the mount callback turned away on purpose (the 8BitDo 2C
// receiver's vendor interface, an authentication provider). TinyUSB marks an
// interface mounted before its mount callback runs, so without this record
// the mounted-device scan registers it again, with no descriptor to reject it
// by. Interfaces 0-7 are remembered per device address; TinyUSB allows at
// most CFG_TUH_INTERFACE_MAX (8) per device.
template <uint8_t kMaxAddress>
class RejectedHidInterfaces {
 public:
  void reject(uint8_t addr, uint8_t idx) {
    if (addr <= kMaxAddress && idx < 8) {
      masks_[addr] = static_cast<uint8_t>(masks_[addr] | (1u << idx));
    }
  }
  void accept(uint8_t addr, uint8_t idx) {
    if (addr <= kMaxAddress && idx < 8) {
      masks_[addr] = static_cast<uint8_t>(masks_[addr] & ~(1u << idx));
    }
  }
  bool rejected(uint8_t addr, uint8_t idx) const {
    return addr <= kMaxAddress && idx < 8 && (masks_[addr] & (1u << idx)) != 0;
  }
  // The device at this address is gone; a new one may reuse the address.
  void forgetDevice(uint8_t addr) {
    if (addr <= kMaxAddress) masks_[addr] = 0;
  }
  void clear() {
    for (uint8_t& mask : masks_) mask = 0;
  }

 private:
  uint8_t masks_[kMaxAddress + 1] = {};
};

// A request repeated at a fixed pace until it is no longer needed.
struct PacedRetry {
  uint32_t next_ms;
  uint8_t attempts;
};

inline void pacedRetryReset(PacedRetry& retry) {
  retry.next_ms = 0;
  retry.attempts = 0;
}

// An attempt was made (or refused) at `now_ms`; try again `interval_ms`
// later.
inline void pacedRetryNote(PacedRetry& retry, uint32_t now_ms,
                           uint32_t interval_ms) {
  if (retry.attempts != 0xFF) retry.attempts++;
  retry.next_ms = now_ms + interval_ms;
}

// The request could not even be submitted (EP0 busy); try again
// `interval_ms` later without counting an attempt.
inline void pacedRetryDefer(PacedRetry& retry, uint32_t now_ms,
                            uint32_t interval_ms) {
  retry.next_ms = now_ms + interval_ms;
}

// True when another attempt is due. A `limit` of 0 means no limit.
inline bool pacedRetryDue(const PacedRetry& retry, uint32_t now_ms,
                          uint8_t limit) {
  if (limit != 0 && retry.attempts >= limit) return false;
  return static_cast<int32_t>(now_ms - retry.next_ms) >= 0;
}

// The Sony USB identity (Bluetooth address) read goes through the shared
// output-report queue, which can drop it: an auth transport reset empties
// the whole queue. Without the identity a DS4 or DualSense on USB and
// Bluetooth becomes two players. Ask again each second, ten times at most.
constexpr uint32_t kSonyIdentityRetryMs = 1000;
constexpr uint8_t kSonyIdentityAttempts = 10;

// A DS3 sends nothing until it accepts feature report F4. Repeat it until the
// first input report arrives, 40 times (20 s) at most so a broken pad does
// not keep claiming EP0. EP0 refusing it is retried sooner and not counted.
constexpr uint32_t kDs3EnableRetryMs = 500;
constexpr uint32_t kDs3EnableBusyRetryMs = 20;
constexpr uint8_t kDs3EnableAttempts = 40;

// The Xbox 360 wireless receiver shows the player quadrant only when told.
// Send it again whenever the slot's player number differs from the last one
// sent, not only once at slot creation, when the composite has not assigned
// the real player yet.
constexpr uint8_t kXusbLedNotSent = 0xFF;
constexpr uint8_t kXusbLedOff = 4;
inline bool xusbWirelessLedDue(uint8_t init_phase, uint8_t sent_player,
                               uint8_t logical_player) {
  return init_phase != 0 ||
         sent_player != logical_player;
}

// Switch 2 Pro wake commands. A command failing three times in a row restarts
// the sequence one second later instead of leaving the pad mounted and
// silent until it is replugged.
constexpr uint8_t kSwitch2WakeAttemptsPerCommand = 3;
constexpr uint32_t kSwitch2WakeRetryUs = 20000;
constexpr uint32_t kSwitch2WakeBackoffUs = 1000000;

struct Switch2WakeRetry {
  uint32_t delay_us;
  bool restart_sequence;
};

inline Switch2WakeRetry switch2WakeRetryAfterFailure(uint8_t attempts) {
  if (attempts < kSwitch2WakeAttemptsPerCommand) {
    return {kSwitch2WakeRetryUs, false};
  }
  return {kSwitch2WakeBackoffUs, true};
}

}  // namespace usb_host_input_retry
