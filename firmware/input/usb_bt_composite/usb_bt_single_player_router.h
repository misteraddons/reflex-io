#pragma once

#include "usb_bt_slot_allocator.h"

// The controller slots belong to the inputs. Only their owner of USB player
// one changes, so the UI and per-controller settings keep stable slot numbers.
class UsbBtSinglePlayerRouter {
public:
  bool update(bool enabled, bool allowTakeover, uint8_t connected,
              uint8_t changedOwners, uint8_t homeHeld) {
    const uint8_t joined = connected & (~connected_ | changedOwners);
    uint8_t oldest = USB_BT_COMPOSITE_NO_SLOT;
    const uint8_t newPresses = homeHeld & ~(homeHeld_ | joined);
    uint8_t requested = USB_BT_COMPOSITE_NO_SLOT;
    for (uint8_t slot = 0; slot < USB_BT_COMPOSITE_PLAYER_COUNT; ++slot) {
      const uint8_t bit = 1u << slot;
      if (!(connected & bit)) continue;
      if (joined & bit) joinOrder_[slot] = ++joinSequence_;
      if (oldest == USB_BT_COMPOSITE_NO_SLOT || joinOrder_[slot] < joinOrder_[oldest]) {
        oldest = slot;
      }
      if ((newPresses & bit) && slot != active_ && requested == USB_BT_COMPOSITE_NO_SLOT) {
        requested = slot;
      }
    }
    connected_ = connected;
    homeHeld_ = homeHeld;
    consumedHome_ &= homeHeld & ~joined;

    if (!enabled) {
      const bool changed = active_ != USB_BT_COMPOSITE_NO_SLOT;
      active_ = USB_BT_COMPOSITE_NO_SLOT;
      neutralPending_ = false;
      consumedHome_ = 0;
      return changed;
    }

    uint8_t next = active_;
    if (next == USB_BT_COMPOSITE_NO_SLOT ||
        !(connected & (1u << next)) || (changedOwners & (1u << next))) {
      next = oldest;
    }
    if (allowTakeover && requested != USB_BT_COMPOSITE_NO_SLOT) {
      next = requested;
      consumedHome_ |= 1u << next;
    }
    const bool hadOwner = active_ != USB_BT_COMPOSITE_NO_SLOT;
    const bool changed = next != active_ || (hadOwner && (changedOwners & (1u << active_)));
    if (changed && hadOwner) neutralPending_ = true;
    active_ = next;
    return changed;
  }

  uint8_t active() const { return active_; }
  uint8_t consumedHome() const { return consumedHome_; }
  bool neutralPending() const { return neutralPending_; }
  void neutralSubmitted() { neutralPending_ = false; }

private:
  uint32_t joinOrder_[USB_BT_COMPOSITE_PLAYER_COUNT] = {};
  uint32_t joinSequence_ = 0;
  uint8_t connected_ = 0;
  uint8_t homeHeld_ = 0;
  uint8_t consumedHome_ = 0;
  uint8_t active_ = USB_BT_COMPOSITE_NO_SLOT;
  bool neutralPending_ = false;
};
