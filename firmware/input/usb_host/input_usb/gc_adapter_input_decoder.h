#pragma once

#include <stdint.h>

#include "input_usb.h"

// Nintendo WUP-028 GameCube Controller Adapter (057E:0337) and compatibles.
// The adapter stays silent until the host writes 0x13 to its interrupt OUT
// endpoint. It then sends 37-byte reports: 0x21, followed by nine bytes for
// each of its four ports: status, buttons, buttons, LX, LY, CX, CY, L, R.
constexpr uint16_t kGcAdapterVid = 0x057E;
constexpr uint16_t kGcAdapterPid = 0x0337;
constexpr uint8_t kGcAdapterPorts = 4;
constexpr uint8_t kGcAdapterInitCommand = 0x13;
constexpr uint8_t kGcAdapterRumbleCommand = 0x11;
constexpr uint8_t kGcAdapterRumbleReportLength = 1 + kGcAdapterPorts;

enum GcAdapterPortType : uint8_t {
  GC_ADAPTER_PORT_EMPTY = 0,
  GC_ADAPTER_PORT_WIRED = 1,
  GC_ADAPTER_PORT_WAVEBIRD = 2,
};

bool inputusb_is_gc_adapter(uint16_t vid, uint16_t pid);
bool inputusb_is_gc_adapter_report(const uint8_t* report, uint16_t len);

// The controller type in a port: status bits 4-5. An unknown value reads as
// empty, so a corrupt status never claims a player.
GcAdapterPortType inputusb_gc_adapter_port_type(const uint8_t* report,
                                                uint16_t len, uint8_t port);

// Whether the adapter has the USB-powered rumble supply (status bit 2). The
// adapter only drives the motors when its second, grey USB plug is connected.
bool inputusb_gc_adapter_rumble_powered(const uint8_t* report, uint16_t len,
                                        uint8_t port);

// Decodes one port into the neutral USB report. Returns false for an empty
// port or a malformed report, and leaves *out unchanged then.
//
// Buttons follow the GameCube Adapter output map in reverse, so a pad read
// here and sent out as a WUP-028 keeps every label: A, B, X and Y by label,
// Z on R1, the L and R clicks on L2 and R2 with their analog travel, and
// Start. The main stick is LX/LY and the C-stick RX/RY, 8-bit, Y down.
bool inputusb_decode_gc_adapter_port(const uint8_t* report, uint16_t len,
                                     uint8_t port, usb_input_report_t* out);

// Builds the rumble OUT report: 0x11, then one byte per port (1 = on).
// Returns its length, or 0 when the buffer is too small.
uint8_t inputusb_gc_adapter_rumble_report(const bool on[kGcAdapterPorts],
                                          uint8_t* buffer, uint8_t capacity);

// Host-side state for one mounted WUP-028 adapter, kept free of TinyUSB so
// host tests exercise the exact production slot, init, and rumble rules.
constexpr uint8_t kGcAdapterNoSlot = 0xFF;
constexpr uint8_t kGcAdapterVirtualInstanceBase = 0x80;
constexpr uint32_t kGcAdapterInitRetryMs = 250;
constexpr uint32_t kGcAdapterInitBusyRetryMs = 20;
constexpr uint8_t kGcAdapterInitAttempts = 40;

struct GcAdapterHostState {
  bool mounted = false;
  uint8_t dev_addr = 0;
  uint8_t instance = 0;
  uint16_t bcd_device = 0;
  bool seen_report = false;
  uint32_t last_polled_at_ms = 0;
  uint32_t init_next_ms = 0;
  uint8_t init_attempts = 0;
  uint8_t port_slot[kGcAdapterPorts] = {
      kGcAdapterNoSlot, kGcAdapterNoSlot, kGcAdapterNoSlot, kGcAdapterNoSlot};
  GcAdapterPortType port_type[kGcAdapterPorts] = {};
  bool rumble_powered[kGcAdapterPorts] = {};
  // Atomic mask written from core 0 (input_usb_set_rumble) and read on core 1.
  uint8_t rumble_requested_mask = 0;
  uint8_t rumble_last_sent_mask = 0;
  bool rumble_initialized = false;

  void reset() {
    mounted = false;
    dev_addr = 0;
    instance = 0;
    bcd_device = 0;
    seen_report = false;
    last_polled_at_ms = 0;
    init_next_ms = 0;
    init_attempts = 0;
    for (uint8_t p = 0; p < kGcAdapterPorts; ++p) {
      port_slot[p] = kGcAdapterNoSlot;
      port_type[p] = GC_ADAPTER_PORT_EMPTY;
      rumble_powered[p] = false;
    }
    __atomic_store_n(&rumble_requested_mask, 0u, __ATOMIC_RELEASE);
    rumble_last_sent_mask = 0;
    rumble_initialized = false;
  }

  void mount(uint8_t addr, uint8_t idx, uint16_t bcd, uint32_t now_ms) {
    reset();
    mounted = true;
    dev_addr = addr;
    instance = idx;
    bcd_device = bcd;
    last_polled_at_ms = now_ms;
    init_next_ms = now_ms;
  }

  bool matches(uint8_t addr, uint8_t idx) const {
    return mounted && dev_addr == addr && instance == idx;
  }

  int8_t portForSlot(uint8_t slot) const {
    if (!mounted) return -1;
    for (uint8_t p = 0; p < kGcAdapterPorts; ++p) {
      if (port_slot[p] == slot) return static_cast<int8_t>(p);
    }
    return -1;
  }

  bool requestRumbleForSlot(uint8_t slot, bool on) {
    const int8_t port = portForSlot(slot);
    if (port < 0) return false;
    const uint8_t bit = static_cast<uint8_t>(1u << port);
    if (on) {
      __atomic_or_fetch(&rumble_requested_mask, bit, __ATOMIC_ACQ_REL);
    } else {
      __atomic_and_fetch(&rumble_requested_mask, static_cast<uint8_t>(~bit),
                         __ATOMIC_ACQ_REL);
    }
    return true;
  }

  void clearPort(uint8_t port) {
    if (port >= kGcAdapterPorts) return;
    port_slot[port] = kGcAdapterNoSlot;
    port_type[port] = GC_ADAPTER_PORT_EMPTY;
    rumble_powered[port] = false;
    __atomic_and_fetch(&rumble_requested_mask,
                       static_cast<uint8_t>(~(1u << port)), __ATOMIC_ACQ_REL);
  }

  bool initDue(uint32_t now_ms) const {
    if (!mounted || seen_report) return false;
    if (init_attempts >= kGcAdapterInitAttempts) return false;
    return static_cast<int32_t>(now_ms - init_next_ms) >= 0;
  }

  void noteInitAttempt(bool submitted, uint32_t now_ms) {
    if (submitted) {
      if (init_attempts != 0xFF) init_attempts++;
      init_next_ms = now_ms + kGcAdapterInitRetryMs;
    } else {
      init_next_ms = now_ms + kGcAdapterInitBusyRetryMs;
    }
  }

  // Only wired GameCube pads with the grey rumble USB plug powered drive motors.
  uint8_t effectiveRumbleMask() const {
    if (!mounted || !seen_report) return 0;
    const uint8_t requested =
        __atomic_load_n(&rumble_requested_mask, __ATOMIC_ACQUIRE);
    uint8_t mask = 0;
    for (uint8_t p = 0; p < kGcAdapterPorts; ++p) {
      if ((requested & (1u << p)) != 0 &&
          port_slot[p] != kGcAdapterNoSlot &&
          port_type[p] == GC_ADAPTER_PORT_WIRED &&
          rumble_powered[p]) {
        mask |= static_cast<uint8_t>(1u << p);
      }
    }
    return mask;
  }

  bool rumbleDirty() const {
    if (!mounted || !seen_report) return false;
    const uint8_t eff = effectiveRumbleMask();
    return eff != rumble_last_sent_mask || (!rumble_initialized && eff != 0);
  }

  uint8_t buildPendingRumbleReport(uint8_t* buffer, uint8_t capacity,
                                   uint8_t* mask_out) const {
    const uint8_t eff = effectiveRumbleMask();
    bool on[kGcAdapterPorts] = {};
    for (uint8_t p = 0; p < kGcAdapterPorts; ++p) {
      on[p] = (eff & (1u << p)) != 0;
    }
    if (mask_out != nullptr) *mask_out = eff;
    return inputusb_gc_adapter_rumble_report(on, buffer, capacity);
  }

  void noteRumbleSent(uint8_t sent_mask) {
    rumble_last_sent_mask = sent_mask;
    rumble_initialized = true;
  }
};
