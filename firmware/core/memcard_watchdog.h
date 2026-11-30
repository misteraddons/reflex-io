#pragma once

#include <hardware/watchdog.h>
#include "product_flash_services.h"

// One CARD command can read a whole card or cartridge (a PSX card takes about
// 8 s), longer than the 4 s runtime watchdog. Each block is bounded, so feeding
// per block still lets a hang inside one restart the adapter.
inline void feedWatchdogForMemcardBlock() {
  if (productFlashMayFeedWatchdog()) watchdog_update();
}
