#pragma once

#include <stdint.h>

// USB-host enumeration watchdog (D1-02, D1-03).
//
// TinyUSB enumerates one device at a time and has no timeout. While one
// enumeration is stranded (its EP0 request was never accepted, or it waits on
// a device that never answers) every later attach on every port is deferred
// behind it. Two failure shapes reach this watchdog:
//
//  - stall: an enumeration makes no progress for kStallMs. The service
//    removes that device to release the enumeration, then retries the port.
//  - abort: the patched TinyUSB ended an enumeration whose step failed
//    (tools/tinyusb_enum_abort_patch.py). Every failed bus is queued there and
//    handed over here, so two pads that fail inside one TinyUSB task call
//    (power-on, hub replug) are both retried. If that queue ever overflowed,
//    every onboard-hub port is checked instead.
//
// A port recovery that times out or finds EP0 busy (a manual reset, the reset
// after a learned map is saved, or the boot recovery) is also retried here
// instead of ending with the controller removed.
//
// Each bus position (hub address, port) gets kRetryBudget retries; any
// successful mount restores every budget. This header is the policy only: no
// TinyUSB calls, so host tests run the code the firmware runs.
namespace usb_host_enum_watchdog {

constexpr uint8_t kIdle = 0xFF;  // TinyUSB enumerating_daddr when idle
constexpr uint32_t kStallMs = 2000;
constexpr uint32_t kRetryDelayMs = 250;
constexpr uint8_t kRetryBudget = 3;
// Onboard hub ports plus nested hubs and the root.
constexpr uint8_t kTrackedPorts = 8;
// Failed buses handed over per pass (the TinyUSB queue holds as many).
constexpr uint8_t kMaxAbortsPerPass = 8;

struct Bus {
  uint8_t hub_addr;
  uint8_t hub_port;
};

struct Observation {
  uint32_t now_ms;
  uint8_t enumerating_daddr;  // kIdle when no enumeration is running
  uint32_t progress_count;    // enumeration callbacks so far
  uint8_t dev0_hub_addr;      // bus of the enumeration in progress
  uint8_t dev0_hub_port;
  uint8_t abort_count;        // failed buses taken from TinyUSB this pass
  Bus aborts[kMaxAbortsPerPass];
  bool aborts_lost;           // TinyUSB's queue overflowed: check every port
  uint8_t onboard_hub_addr;   // for that check (0: no onboard hub mounted)
  uint8_t onboard_hub_ports;
  uint32_t mount_count;       // devices mounted so far
  bool recovery_idle;         // the service's port recovery is idle
};

enum class Action : uint8_t {
  kNone = 0,
  // Remove the device at (hub_addr, hub_port): releases a stalled
  // enumeration. A retry is scheduled for the same position.
  kReleaseStalled,
  // Enumerate (hub_addr, hub_port) again. `forced` asks for a reset even if
  // something is mounted there (a manual reset that could not start).
  kRetryPort,
};

struct Decision {
  Action action;
  uint8_t hub_addr;
  uint8_t hub_port;
  bool forced;
};

class Watchdog {
 public:
  void reset() { *this = Watchdog(); }

  // A port recovery on (hub_addr, hub_port) ended without the device
  // mounted; retry it if its budget allows. Failures before the retry runs
  // count once.
  void scheduleRetry(uint8_t hub_addr, uint8_t hub_port, bool forced,
                     uint32_t now_ms) {
    Entry* entry = find(hub_addr, hub_port, true);
    if (entry == nullptr) return;
    if (entry->pending) {
      entry->forced = entry->forced || forced;
      return;
    }
    if (entry->failures >= kRetryBudget) return;
    entry->failures++;
    entry->pending = true;
    entry->forced = entry->forced || forced;
    entry->due_ms = now_ms + kRetryDelayMs;
  }

  // The port is settled (mounted, or nothing is plugged in there).
  void forget(uint8_t hub_addr, uint8_t hub_port) {
    Entry* entry = find(hub_addr, hub_port, false);
    if (entry != nullptr) *entry = Entry();
  }

  // Call once per USB-host service pass, after TinyUSB has run.
  Decision service(const Observation& o) {
    if (!started_) {
      started_ = true;
      last_mount_count_ = o.mount_count;
      last_progress_ = o.progress_count;
      last_daddr_ = o.enumerating_daddr;
      progress_at_ms_ = o.now_ms;
    }

    if (o.mount_count != last_mount_count_) {
      // Something enumerated: the topology changed, so failures so far say
      // nothing about the next attempt.
      last_mount_count_ = o.mount_count;
      for (Entry& entry : entries_) entry.failures = 0;
    }

    for (uint8_t i = 0; i < o.abort_count && i < kMaxAbortsPerPass; ++i) {
      scheduleRetry(o.aborts[i].hub_addr, o.aborts[i].hub_port, false,
                    o.now_ms);
    }
    if (o.aborts_lost && o.onboard_hub_addr != 0) {
      // Automatic recoveries leave a mounted or empty port alone.
      for (uint8_t port = 1; port <= o.onboard_hub_ports; ++port) {
        scheduleRetry(o.onboard_hub_addr, port, false, o.now_ms);
      }
    }

    if (o.enumerating_daddr != last_daddr_ ||
        o.progress_count != last_progress_) {
      last_daddr_ = o.enumerating_daddr;
      last_progress_ = o.progress_count;
      progress_at_ms_ = o.now_ms;
    }

    if (o.enumerating_daddr != kIdle) {
      if (o.recovery_idle &&
          static_cast<uint32_t>(o.now_ms - progress_at_ms_) >= kStallMs) {
        // Count the release as a failure of that position.
        progress_at_ms_ = o.now_ms;
        scheduleRetry(o.dev0_hub_addr, o.dev0_hub_port, false, o.now_ms);
        return {Action::kReleaseStalled, o.dev0_hub_addr, o.dev0_hub_port,
                false};
      }
      // Never start another enumeration over a running one.
      return {Action::kNone, 0, 0, false};
    }

    if (!o.recovery_idle) return {Action::kNone, 0, 0, false};
    for (Entry& entry : entries_) {
      if (entry.pending &&
          static_cast<int32_t>(o.now_ms - entry.due_ms) >= 0) {
        entry.pending = false;
        const bool forced = entry.forced;
        entry.forced = false;
        return {Action::kRetryPort, entry.hub_addr, entry.hub_port, forced};
      }
    }
    return {Action::kNone, 0, 0, false};
  }

  // Remaining retries for a position (test and status use).
  uint8_t retriesLeft(uint8_t hub_addr, uint8_t hub_port) const {
    for (const Entry& entry : entries_) {
      if (entry.used && entry.hub_addr == hub_addr &&
          entry.hub_port == hub_port) {
        return static_cast<uint8_t>(kRetryBudget - entry.failures);
      }
    }
    return kRetryBudget;
  }

 private:
  struct Entry {
    bool used = false;
    bool pending = false;
    bool forced = false;
    uint8_t hub_addr = 0;
    uint8_t hub_port = 0;
    uint8_t failures = 0;
    uint32_t due_ms = 0;
  };

  Entry* find(uint8_t hub_addr, uint8_t hub_port, bool create) {
    Entry* spare = nullptr;
    Entry* exhausted = nullptr;
    for (Entry& entry : entries_) {
      if (entry.used && entry.hub_addr == hub_addr &&
          entry.hub_port == hub_port) {
        return &entry;
      }
      if (spare == nullptr && (!entry.used ||
                               (!entry.pending && entry.failures == 0))) {
        spare = &entry;
      }
      if (exhausted == nullptr && !entry.pending) exhausted = &entry;
    }
    // A full table gives up a settled entry rather than the new failure.
    if (spare == nullptr) spare = exhausted;
    if (!create || spare == nullptr) return nullptr;
    *spare = Entry();
    spare->used = true;
    spare->hub_addr = hub_addr;
    spare->hub_port = hub_port;
    return spare;
  }

  Entry entries_[kTrackedPorts];
  bool started_ = false;
  uint8_t last_daddr_ = kIdle;
  uint32_t last_progress_ = 0;
  uint32_t last_mount_count_ = 0;
  uint32_t progress_at_ms_ = 0;
};

}  // namespace usb_host_enum_watchdog
