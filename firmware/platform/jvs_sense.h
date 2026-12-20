#pragma once

#include <stdbool.h>
#include <stdint.h>

// Shared by the C host transport and the C++ responder and role pickers.
// Include after product_config.h. The numeric values are the switch truth table.
typedef enum {
  JVS_SENSE_OFF = 0,
  JVS_SENSE_HOST = 1,
  JVS_SENSE_CLIENT = 2,
  JVS_SENSE_ASSIGNED = 3
} JvsSenseMode;

// All thresholds are cable mV. Leave guard bands around the valid states.
static inline bool jvsSenseLow(uint16_t mv) { return mv < 1000; }
static inline bool jvsSenseClientPresent(uint16_t mv) { return mv >= 1900 && mv <= 3100; }
// A connected client crosses the low/mid guard band while accepting an address.
static inline bool jvsSenseConnected(uint16_t mv) { return mv < 3500; }
static inline bool jvsSenseHigh(uint16_t mv) { return mv >= 3500 && mv <= 5500; }

#ifdef __cplusplus
extern "C" {
#endif

#if defined(ADAPT_FEATURE_JVS_SWITCHED_SENSE) && \
    ((defined(ARDUINO_ARCH_RP2040) && !defined(ARDUINO_ARCH_MBED) && \
      !defined(REFLEX_HOST_TEST_SHARED_PROFILE_FLASH)) || defined(REFLEX_HOST_TEST_JVS_SENSE))
void jvsSenseInit(void);
bool jvsSenseV11(void);
JvsSenseMode jvsSenseMode(void);
void jvsSenseSet(JvsSenseMode mode);
uint16_t jvsSenseMv(void);
bool jvsSenseAllowHost(void);
bool jvsSenseStartProbe(void);
#else
static inline void jvsSenseInit(void) {}
static inline bool jvsSenseV11(void) { return false; }
static inline JvsSenseMode jvsSenseMode(void) { return JVS_SENSE_OFF; }
static inline void jvsSenseSet(JvsSenseMode mode) { (void)mode; }
static inline uint16_t jvsSenseMv(void) { return 0; }
static inline bool jvsSenseAllowHost(void) { return true; }
static inline bool jvsSenseStartProbe(void) { return true; }
#endif

#ifdef __cplusplus
}
#endif
