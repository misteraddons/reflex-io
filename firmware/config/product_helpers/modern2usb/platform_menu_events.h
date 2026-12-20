#pragma once
#include "../../../features/bluetooth/bluetooth_feature.h"
inline bool productHandleHomeButtonEvent(ButtonEvent event, bool pressed) {
  return bluetoothFeatureHandleHomeButtonEvent(event, pressed);
}
inline bool productHandleHomeNavigationButtonEvent(ButtonEvent event) {
  return bluetoothFeatureHandleHomeNavigationButtonEvent(event);
}
inline bool productHandleHomeButtonChord(bool, bool) { return false; }
