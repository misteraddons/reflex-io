#pragma once

#include <stdint.h>
#include <string.h>

#include "../product_config.h"
#include "../output/output_mode.h"
#ifdef ADAPT_CAP_JVS_SLAVE_EGRESS
#include "../output/jvs/jvs_button_labels.h"
#endif

// One remap table per input/output pair: entry i is the source slot i, its
// value the slot it becomes. Slots 0-18 are buttons. Classic controllers also
// remap their D-pad: slots 19-22 are Up, Down, Left and Right, which may stay
// themselves or become a button, never another direction.
#if defined(ADAPT_CAP_DPAD_REMAP)
#define REMAP_MAX_BUTTONS 23
#else
#define REMAP_MAX_BUTTONS 19
#endif

// The per-mode EEPROM record keeps only the 19 button entries (its remaps are
// the pre-2026-09-26 legacy copy); D-pad entries exist only in remap pairs.
constexpr uint8_t REMAP_RECORD_BUTTONS = 19;
constexpr uint8_t REMAP_DPAD_FIRST_SLOT = 19;
constexpr uint8_t REMAP_DPAD_SLOTS = REMAP_MAX_BUTTONS - REMAP_RECORD_BUTTONS;

inline constexpr uint8_t defaultRemapTargetForOutput(outputMode_t output,
                                                     uint8_t source) {
#ifdef ADAPT_CAP_JVS_SLAVE_EGRESS
  if (output == OUTPUT_JVS) {
    // Normalized pad order: South, East, West, North, LB, RB, LT, RT, LS, RS,
    // Start, Back, Guide, Capture. Both HK sources are independently editable.
    constexpr uint8_t targets[] = {3, 4, 0, 1, 5, 2, kJvsRemapOff, 5,
                                   kJvsRemapOff, kJvsRemapOff, 10, 11,
                                   kJvsRemapOff, kJvsRemapOff};
    if (source < sizeof(targets)) return targets[source];
  }
#else
  (void)output;
#endif
  return source;
}

inline constexpr uint8_t defaultRemapTarget(uint8_t source) {
#ifdef ADAPT_BRIDGE_USB_TO_JVS
  return defaultRemapTargetForOutput(OUTPUT_JVS, source);
#else
  return source;
#endif
}

template<size_t N>
inline void fillDefaultRemapsForOutput(outputMode_t output,
                                       uint8_t (&remaps)[N]) {
  for (uint8_t i = 0; i < N; ++i) {
    remaps[i] = defaultRemapTargetForOutput(output, i);
  }
}

template<size_t N>
inline void fillDefaultRemaps(uint8_t (&remaps)[N]) {
  for (uint8_t i = 0; i < N; ++i) remaps[i] = defaultRemapTarget(i);
}

inline constexpr bool remapSlotIsDpad(uint8_t slot) {
  return slot >= REMAP_DPAD_FIRST_SLOT && slot < REMAP_MAX_BUTTONS;
}

// Copies between a full table and the record's 19 button entries. A table
// filled from the record leaves every direction as itself.
inline void remapTableFromRecord(uint8_t (&table)[REMAP_MAX_BUTTONS],
                                 const uint8_t (&record)[REMAP_RECORD_BUTTONS]) {
  memcpy(table, record, REMAP_RECORD_BUTTONS);
  for (uint8_t i = REMAP_RECORD_BUTTONS; i < REMAP_MAX_BUTTONS; ++i) table[i] = i;
}

inline void remapTableToRecord(uint8_t (&record)[REMAP_RECORD_BUTTONS],
                               const uint8_t (&table)[REMAP_MAX_BUTTONS]) {
  memcpy(record, table, REMAP_RECORD_BUTTONS);
}

inline bool remapRecordIsIdentity(const uint8_t (&record)[REMAP_RECORD_BUTTONS]) {
  for (uint8_t i = 0; i < REMAP_RECORD_BUTTONS; ++i) {
    if (record[i] != i) return false;
  }
  return true;
}
