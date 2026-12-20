#pragma once

// ESP32-side RP2040 recovery over SWD (Modern2USB: IO32 = SWCLK, IO33 =
// SWDIO through R371/R372). Every action runs in a background task; poll
// adaptRp2040SwdStatus() for the result.

#include <stddef.h>
#include <stdint.h>

enum AdaptRp2040SwdAction : uint8_t {
  ADAPT_RP_SWD_ACTION_NONE = 0,
  ADAPT_RP_SWD_ACTION_INFO = 1,     // identify the RP2040, change nothing
  ADAPT_RP_SWD_ACTION_RESET = 2,    // reboot it into its firmware
  ADAPT_RP_SWD_ACTION_BOOTSEL = 3,  // reboot it into the RPI-RP2 bootloader
  ADAPT_RP_SWD_ACTION_FLASH = 4,    // write the staged signed package
};

enum AdaptRp2040SwdState : uint8_t {
  ADAPT_RP_SWD_IDLE = 0,
  ADAPT_RP_SWD_RUNNING = 1,
  ADAPT_RP_SWD_DONE = 2,
  ADAPT_RP_SWD_FAILED = 3,
};

struct AdaptRp2040SwdStatus {
  AdaptRp2040SwdState state;
  AdaptRp2040SwdAction action;
  uint32_t done_bytes;
  uint32_t total_bytes;
  uint32_t elapsed_ms;
  uint32_t dpidr;
  uint32_t target_id;
  uint32_t cpuid;
  uint32_t chip_id;
  uint32_t dhcsr;
  uint32_t ctrl_stat;  // DP CTRL/STAT last read while powering up
  uint32_t image_size;
  uint32_t image_crc32;
  char result[12];
  char stage[20];
  char detail[64];
};

bool adaptRp2040SwdSupported();
// Starts `action` unless another one is running. On refusal, `error` (if
// given) explains why.
bool adaptRp2040SwdStart(AdaptRp2040SwdAction action, char* error,
                         size_t errorSize);
AdaptRp2040SwdStatus adaptRp2040SwdStatus();
bool adaptRp2040SwdBusy();
const char* adaptRp2040SwdActionName(AdaptRp2040SwdAction action);
const char* adaptRp2040SwdStateName(AdaptRp2040SwdState state);
// Parses "info", "reset", "bootsel" or "flash".
AdaptRp2040SwdAction adaptRp2040SwdParseAction(const char* text);
