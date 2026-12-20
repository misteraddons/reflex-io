#pragma once

#include <stdint.h>

constexpr uint8_t USB_BT_COMPOSITE_PLAYER_COUNT = 4;
constexpr uint8_t USB_BT_COMPOSITE_NO_SLOT = 0xFF;

enum UsbBtInputSource : uint8_t {
  USB_BT_INPUT_NONE = 0,
  USB_BT_INPUT_USB,
  USB_BT_INPUT_BLUETOOTH,
};

struct UsbBtSlotOwner {
  UsbBtInputSource source = USB_BT_INPUT_NONE;
  uint8_t source_slot = USB_BT_COMPOSITE_NO_SLOT;
};

class UsbBtSlotAllocator {
public:
  void reset() {
    for (uint8_t logical = 0; logical < USB_BT_COMPOSITE_PLAYER_COUNT; ++logical) {
      owners_[logical] = {};
    }
  }

  void update(uint8_t usb_connected_mask, uint8_t bluetooth_connected_mask) {
    releaseDisconnected(USB_BT_INPUT_USB, usb_connected_mask);
    releaseDisconnected(USB_BT_INPUT_BLUETOOTH, bluetooth_connected_mask);
    assignConnected(USB_BT_INPUT_USB, usb_connected_mask);
    assignConnected(USB_BT_INPUT_BLUETOOTH, bluetooth_connected_mask);
  }

  // Call this immediately after polling a source. This preserves observed
  // connection order for sources without a physical-slot preference.
  void updateSource(UsbBtInputSource source, uint8_t connected_mask) {
    releaseDisconnected(source, connected_mask);
    assignConnected(source, connected_mask);
  }

  // MODERN2USB uses the physical receptacle as an initial preference only. A
  // preferred slot is claimed when it is free; an existing USB or Bluetooth
  // owner is never displaced or renumbered.
  void updateSourceWithPreferences(
      UsbBtInputSource source, uint8_t connected_mask,
      const uint8_t (&preferred_logical)[USB_BT_COMPOSITE_PLAYER_COUNT]) {
    releaseDisconnected(source, connected_mask);
    assignConnectedWithPreferences(source, connected_mask,
                                   preferred_logical);
  }

  UsbBtSlotOwner owner(uint8_t logical_slot) const {
    return logical_slot < USB_BT_COMPOSITE_PLAYER_COUNT
        ? owners_[logical_slot]
        : UsbBtSlotOwner{};
  }

  uint8_t logicalSlot(UsbBtInputSource source, uint8_t source_slot) const {
    for (uint8_t logical = 0; logical < USB_BT_COMPOSITE_PLAYER_COUNT; ++logical) {
      const UsbBtSlotOwner& candidate = owners_[logical];
      if (candidate.source == source && candidate.source_slot == source_slot) {
        return logical;
      }
    }
    return USB_BT_COMPOSITE_NO_SLOT;
  }

  // Replace one transport owner with another without changing the logical
  // player. Used when a Bluetooth Sony pad is plugged into USB and both
  // transports expose the same hardware address.
  bool handoff(UsbBtInputSource from_source, uint8_t from_source_slot,
               UsbBtInputSource to_source, uint8_t to_source_slot) {
    const uint8_t from_logical =
        logicalSlot(from_source, from_source_slot);
    if (from_logical == USB_BT_COMPOSITE_NO_SLOT) {
      return false;
    }
    const uint8_t provisional_to_logical =
        logicalSlot(to_source, to_source_slot);
    if (provisional_to_logical != USB_BT_COMPOSITE_NO_SLOT &&
        provisional_to_logical != from_logical) {
      owners_[provisional_to_logical] = {};
    }
    owners_[from_logical].source = to_source;
    owners_[from_logical].source_slot = to_source_slot;
    return true;
  }

private:
  UsbBtSlotOwner owners_[USB_BT_COMPOSITE_PLAYER_COUNT] = {};

  static bool sourceSlotConnected(uint8_t connected_mask, uint8_t source_slot) {
    return source_slot < USB_BT_COMPOSITE_PLAYER_COUNT &&
           (connected_mask & static_cast<uint8_t>(1u << source_slot)) != 0;
  }

  void releaseDisconnected(UsbBtInputSource source, uint8_t connected_mask) {
    for (uint8_t logical = 0; logical < USB_BT_COMPOSITE_PLAYER_COUNT; ++logical) {
      UsbBtSlotOwner& current = owners_[logical];
      if (current.source == source &&
          !sourceSlotConnected(connected_mask, current.source_slot)) {
        current = {};
      }
    }
  }

  uint8_t firstFreeLogicalSlot() const {
    for (uint8_t logical = 0; logical < USB_BT_COMPOSITE_PLAYER_COUNT; ++logical) {
      if (owners_[logical].source == USB_BT_INPUT_NONE) {
        return logical;
      }
    }
    return USB_BT_COMPOSITE_NO_SLOT;
  }

  void assignConnectedWithPreferences(
      UsbBtInputSource source, uint8_t connected_mask,
      const uint8_t (&preferred_logical)[USB_BT_COMPOSITE_PLAYER_COUNT]) {
    for (uint8_t source_slot = 0;
         source_slot < USB_BT_COMPOSITE_PLAYER_COUNT; ++source_slot) {
      if (!sourceSlotConnected(connected_mask, source_slot) ||
          logicalSlot(source, source_slot) != USB_BT_COMPOSITE_NO_SLOT) {
        continue;
      }

      uint8_t logical = preferred_logical[source_slot];
      if (logical >= USB_BT_COMPOSITE_PLAYER_COUNT ||
          owners_[logical].source != USB_BT_INPUT_NONE) {
        logical = firstFreeLogicalSlot();
      }
      if (logical == USB_BT_COMPOSITE_NO_SLOT) {
        return;
      }
      owners_[logical].source = source;
      owners_[logical].source_slot = source_slot;
    }
  }

  void assignConnected(UsbBtInputSource source, uint8_t connected_mask) {
    for (uint8_t source_slot = 0;
         source_slot < USB_BT_COMPOSITE_PLAYER_COUNT;
         ++source_slot) {
      if (!sourceSlotConnected(connected_mask, source_slot) ||
          logicalSlot(source, source_slot) != USB_BT_COMPOSITE_NO_SLOT) {
        continue;
      }

      const uint8_t logical = firstFreeLogicalSlot();
      if (logical == USB_BT_COMPOSITE_NO_SLOT) {
        return;
      }
      owners_[logical].source = source;
      owners_[logical].source_slot = source_slot;
    }
  }
};
