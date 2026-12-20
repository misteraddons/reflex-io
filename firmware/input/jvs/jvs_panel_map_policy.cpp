#include "jvs_panel_map.h"

namespace {

constexpr uint16_t pushBit(uint8_t push) {
  return (uint16_t)(1u << (push - 1u));
}

bool pushUsed(const JvsPanelMap& map, uint8_t push) {
  for (uint8_t role = 0; role < kJvsPanelRoleCount; ++role) {
    if (map.push[role] == push) return true;
  }
  return false;
}

// Moves to the next role that can still be prompted.
JvsPanelLearnResult advance(JvsPanelLearn& learn, uint8_t nextRole) {
  if (nextRole == kJvsPanelRoleK4 &&
      learn.draft.push[kJvsPanelRoleP4] == 0) {
    nextRole = kJvsPanelRoleCount;
  }
  learn.role = nextRole;
  return jvsPanelLearnFinished(learn) ? JVS_PANEL_LEARN_FINISHED
                                      : JVS_PANEL_LEARN_NONE;
}

}  // namespace

JvsPanelMap jvsPanelMapEmpty() {
  JvsPanelMap map{};
  map.format_version = JVS_PANEL_MAP_FORMAT_VERSION;
  return map;
}

void jvsPanelMapSanitize(JvsPanelMap& map) {
  if (map.format_version != JVS_PANEL_MAP_FORMAT_VERSION) {
    map = jvsPanelMapEmpty();
    return;
  }
  uint16_t used = 0;
  uint8_t count = 0;
  for (uint8_t role = 0; role < kJvsPanelRoleCount; ++role) {
    const uint8_t push = map.push[role];
    if (push == 0 || push > kJvsPanelMaxPush || (used & pushBit(push)) ||
        (role == kJvsPanelRoleK4 && map.push[kJvsPanelRoleP4] == 0)) {
      map.push[role] = 0;
      continue;
    }
    used |= pushBit(push);
    ++count;
  }
  map.button_count = count;
  if (count == 0) {
    map = jvsPanelMapEmpty();
  }
}

bool jvsPanelMapMatchesBoard(const JvsPanelMap& map, uint16_t boardIdCrc) {
  return map.format_version == JVS_PANEL_MAP_FORMAT_VERSION &&
         map.button_count != 0 && boardIdCrc != 0 &&
         map.board_id_crc == boardIdCrc;
}

uint32_t jvsPanelMapButtons(const JvsPanelMap& map, uint16_t pushMask) {
  uint32_t buttons = 0;
  for (uint8_t role = 0; role < kJvsPanelRoleCount; ++role) {
    const uint8_t push = map.push[role];
    if (push != 0 && push <= kJvsPanelMaxPush && (pushMask & pushBit(push))) {
      buttons |= 1u << jvsPanelRoleBit(role);
    }
  }
  return buttons;
}

uint8_t jvsPanelMapLayoutButtons(const JvsPanelMap& map) {
  if (map.push[kJvsPanelRoleP4] == 0) return 6;
  return map.push[kJvsPanelRoleK4] != 0 ? 8 : 7;
}

const char* jvsPanelRoleName(uint8_t role) {
  static const char* const kNames[kJvsPanelRoleCount] = {
    "P1", "P2", "P3", "P4", "K1", "K2", "K3", "K4"
  };
  return role < kJvsPanelRoleCount ? kNames[role] : "--";
}

void jvsPanelLearnBegin(JvsPanelLearn& learn, uint16_t boardIdCrc) {
  learn.draft = jvsPanelMapEmpty();
  learn.draft.board_id_crc = boardIdCrc;
  learn.role = 0;
  learn.last_push = 0;
  // The press that opened Learn is still held.
  learn.wait_release = true;
}

JvsPanelLearnResult jvsPanelLearnUpdate(JvsPanelLearn& learn,
                                        uint16_t pushMask, bool start) {
  if (jvsPanelLearnFinished(learn)) return JVS_PANEL_LEARN_NONE;
  pushMask &= (uint16_t)((1u << kJvsPanelMaxPush) - 1u);
  if (learn.wait_release) {
    if (pushMask == 0 && !start) learn.wait_release = false;
    return JVS_PANEL_LEARN_NONE;
  }
  if (start) {
    learn.wait_release = true;
    if (pushMask != 0) return JVS_PANEL_LEARN_MULTIPLE;
    // Start in the punch row moves to K1; a panel with no P1 has nothing.
    if (learn.role != 0 && learn.role < kJvsPanelRoleK1) {
      advance(learn, kJvsPanelRoleK1);
      return jvsPanelLearnFinished(learn) ? JVS_PANEL_LEARN_FINISHED
                                          : JVS_PANEL_LEARN_ROW_DONE;
    }
    learn.role = kJvsPanelRoleCount;
    return JVS_PANEL_LEARN_FINISHED;
  }
  if (pushMask == 0) return JVS_PANEL_LEARN_NONE;
  learn.wait_release = true;
  if ((pushMask & (pushMask - 1u)) != 0) return JVS_PANEL_LEARN_MULTIPLE;

  uint8_t push = 1;
  while ((pushMask & pushBit(push)) == 0) ++push;
  learn.last_push = push;
  if (pushUsed(learn.draft, push)) return JVS_PANEL_LEARN_DUPLICATE;

  learn.draft.push[learn.role] = push;
  ++learn.draft.button_count;
  return advance(learn, (uint8_t)(learn.role + 1u)) ==
                 JVS_PANEL_LEARN_FINISHED
             ? JVS_PANEL_LEARN_FINISHED
             : JVS_PANEL_LEARN_RECORDED;
}
