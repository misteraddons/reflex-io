#pragma once

#include "../feature_module.h"
#include "../../platform/button_handler.h"

extern const FeatureModule kBluetoothFeatureModule;

void bluetoothFeatureShowCleared();
bool bluetoothFeatureHandleHomeButtonEvent(ButtonEvent modeEvent, bool modeButtonPressed);
bool bluetoothFeatureHandleHomeNavigationButtonEvent(ButtonEvent navigationEvent);
