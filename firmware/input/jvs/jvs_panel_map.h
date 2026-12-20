#pragma once

#include <stdint.h>

#include "jvs_panel_layout.h"

constexpr uint8_t JVS_PANEL_MAP_FORMAT_VERSION = 1;

/*
 * Learn Panel: which Push switch (1-10, 0 = none) each panel role uses, for
 * one board model (board ID CRC).  Roles are P1-P4 then K1-K4 and keep the
 * shared MiSTer P/K bits (jvsPanelRoleBit), so a learned panel only changes
 * which switch drives a role.  K4 is never learned without P4, so the 6/7/8
 * layout derived from P4/K4 is exact for the OLED and the Start shortcuts.
 * Its own EEPROM record (jvs_panel_map_storage.cpp); PerModeSettingsRecord
 * is untouched.
 */
struct JvsPanelMap {
  uint16_t board_id_crc;
  uint8_t format_version;
  uint8_t button_count;
  uint8_t push[kJvsPanelRoleCount];
};

static_assert(sizeof(JvsPanelMap) == 12,
              "JvsPanelMap storage layout changed unexpectedly");

JvsPanelMap jvsPanelMapEmpty();
void jvsPanelMapSanitize(JvsPanelMap& map);
// boardIdCrc is jvsAnalogBoardIdCrc() of the board's ID string.
bool jvsPanelMapMatchesBoard(const JvsPanelMap& map, uint16_t boardIdCrc);
// digital_buttons bits for the pressed Push switches (jvsPanelPushMask).
uint32_t jvsPanelMapButtons(const JvsPanelMap& map, uint16_t pushMask);
// 8 with P4 and K4, 7 with P4 only, otherwise 6.
uint8_t jvsPanelMapLayoutButtons(const JvsPanelMap& map);
const char* jvsPanelRoleName(uint8_t role);

enum JvsPanelLearnResult : uint8_t {
  JVS_PANEL_LEARN_NONE = 0,
  JVS_PANEL_LEARN_RECORDED,   // role took the pressed switch
  JVS_PANEL_LEARN_DUPLICATE,  // switch already used by an earlier role
  JVS_PANEL_LEARN_MULTIPLE,   // more than one switch pressed
  JVS_PANEL_LEARN_ROW_DONE,   // Start ended the punch row
  JVS_PANEL_LEARN_FINISHED,   // no more roles to prompt
};

// Prompts P1-P4 then K1-K4.  Every press must be released (Start too)
// before the next counts.  Start ends the punch row, or learning in the
// kick row; K4 is skipped when P4 was not learned.
struct JvsPanelLearn {
  JvsPanelMap draft;
  uint8_t role;  // next role, kJvsPanelRoleCount when finished
  uint8_t last_push;  // switch of the last recorded or rejected press
  bool wait_release;
};

void jvsPanelLearnBegin(JvsPanelLearn& learn, uint16_t boardIdCrc);
JvsPanelLearnResult jvsPanelLearnUpdate(JvsPanelLearn& learn,
                                        uint16_t pushMask, bool start);
inline bool jvsPanelLearnFinished(const JvsPanelLearn& learn) {
  return learn.role >= kJvsPanelRoleCount;
}

const JvsPanelMap& jvsPanelGetMap();
void jvsPanelLoadMap();
void jvsPanelSaveMap(const JvsPanelMap& map);
void jvsPanelClearMap();
uint16_t jvsPanelStorageRequiredEnd();
// A save held during a PS4/PS5 session (core/configuration_persistence.cpp).
void jvsPanelPersistenceService();
bool jvsPanelPersistenceFlushNow();
void jvsPanelPersistenceDiscardDeferred();
bool jvsPanelPersistenceHasPending();

// input_jvs_poll.cpp: whether the stored map drives the attached board, and
// the panel size the OLED draws (learned layout, else the switch-count
// guess, 0 when unknown).
bool jvsPanelLearnedActive();
uint8_t jvsPanelLayoutButtons();
