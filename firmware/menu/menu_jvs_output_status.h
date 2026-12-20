#pragma once
#include "menu_input.h"
bool jvsOutputStatusActive();
void openJvsOutputStatus();
void closeJvsOutputStatus();
bool handleJvsOutputStatus(const MenuControllerInput&, bool, bool, uint8_t, uint8_t, bool);
