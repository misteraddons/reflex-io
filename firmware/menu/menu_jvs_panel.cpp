#include "../product_config.h"
#include "menu_jvs_panel.h"

#if defined(ADAPT_CAP_JVS_MASTER_INGRESS) && defined(ENABLE_INPUT_JVS) && \
    defined(ADAPT_FEATURE_OLED_DISPLAY)

#include <Arduino.h>
#include <stdio.h>
#include <string.h>

#include "../input/jvs/jvs_analog_config.h"
#include "../input/jvs/jvs_cabinet_data.h"
#include "../input/jvs/jvs_host_runtime.h"
#include "../input/jvs/jvs_panel_map.h"
#include "../platform/buzzer.h"
#include "../platform/display_runtime_state.h"
#include "menu_helpers.h"
#include "menu_ui_state.h"

namespace {

constexpr uint8_t kRootItemCount = 3;  // Learn, Auto, Back
constexpr uint32_t kRefreshMs = 100;
constexpr uint8_t kJvsSw0Start = 0x80;
constexpr uint8_t kJvsSw0Service = 0x40;

enum JvsPanelPage : uint8_t {
  JVS_PANEL_PAGE_ROOT = 0,
  JVS_PANEL_PAGE_LEARN,
  JVS_PANEL_PAGE_REVIEW,
};

enum JvsPanelNotice : uint8_t {
  JVS_PANEL_NOTICE_NONE = 0,
  JVS_PANEL_NOTICE_DUPLICATE,
  JVS_PANEL_NOTICE_MULTIPLE,
  JVS_PANEL_NOTICE_NO_BOARD,
};

JvsPanelPage page = JVS_PANEL_PAGE_ROOT;
JvsPanelLearn learn{};
JvsPanelNotice notice = JVS_PANEL_NOTICE_NONE;
uint8_t rootCursor = 0;
uint32_t lastRenderedAtMs = 0;
bool forceRedraw = true;
bool startWasHeld = false;
bool backWasHeld = false;
bool directLearning = false;
const char* holdSaveNotice = nullptr;
// Each OLED text row is at most 21 characters. Cache content so the
// periodic refresh does not clear and repaint unchanged text.
char renderedRows[8][22]{};
bool renderedRowValid[8]{};

bool cabinetFresh() {
  return jvsCabinetDataFresh(getJvsBoardInfo(), isJvsHostSyncedRecently(250));
}

struct PanelSwitches {
  uint16_t pushes;
  bool start;
  bool back;
};

// Raw switches of every player on the main board: Learn must not read the
// mapped frame, whose A/B are themselves panel buttons.
PanelSwitches readPanelSwitches() {
  PanelSwitches result{};
  const JvsHostState& state = getJvsHostState();
  const JvsBoardInfo& board = getJvsBoardInfo();
  if (!cabinetFresh()) return result;
  const uint8_t players =
      state.players < kJvsMaxPlayers ? state.players : kJvsMaxPlayers;
  for (uint8_t player = 0; player < players; ++player) {
    if (strncmp(getJvsBoardInfoForPlayer(player).io_id, board.io_id,
                sizeof(board.io_id)) != 0) {
      continue;
    }
    result.pushes |= jvsPanelPushMask(state.sw_state0[player],
                                      state.sw_state1[player]);
    result.start = result.start ||
                   (state.sw_state0[player] & kJvsSw0Start) != 0;
    result.back = result.back ||
                  (state.sw_state0[player] & kJvsSw0Service) != 0 ||
                  (state.coin_state & (1u << player)) != 0;
  }
  return result;
}

uint16_t boardCrc() {
  const JvsBoardInfo& board = getJvsBoardInfo();
  return board.id_received ? jvsAnalogBoardIdCrc(board.io_id) : 0;
}

void clearScreen() {
  display.clear();
  memset(renderedRowValid, 0, sizeof(renderedRowValid));
  forceRedraw = true;
  lastRenderedAtMs = 0;
}

bool shouldRenderNow() {
  const uint32_t now = millis();
  if (!forceRedraw && now - lastRenderedAtMs < kRefreshMs) {
    return false;
  }
  forceRedraw = false;
  lastRenderedAtMs = now;
  return true;
}

void printRow(uint8_t row, const char* text) {
  char clipped[22];
  snprintf(clipped, sizeof(clipped), "%.21s", text);
  if (renderedRowValid[row] && strcmp(renderedRows[row], clipped) == 0) return;
  if (row == 0) {
    printLeftMenuTitle(display, clipped);
  } else {
    clearRow(row);
    if (clipped[0] == kMenuCursorMark) {
      printMenuCursorLine(display, row, true, clipped + 1);
    } else {
      display.setRow(row);
      display.setCol(0);
      display.print(clipped);
    }
  }
  memcpy(renderedRows[row], clipped, strlen(clipped) + 1);
  renderedRowValid[row] = true;
}

void exitMenu() {
  holdSaveNotice = nullptr;
  jvsPanelActive = false;
  jvsPanelInitialized = false;
  directLearning = false;
  page = JVS_PANEL_PAGE_ROOT;
  clearScreen();
}

void returnToRoot() {
  if (directLearning) {
    exitMenu();
    return;
  }
  page = JVS_PANEL_PAGE_ROOT;
  notice = JVS_PANEL_NOTICE_NONE;
  clearScreen();
}

void beginLearn() {
  holdSaveNotice = nullptr;
  const uint16_t crc = boardCrc();
  if (!cabinetFresh() || crc == 0) {
    notice = JVS_PANEL_NOTICE_NO_BOARD;
    forceRedraw = true;
    buzzer.playError();
    return;
  }
  jvsPanelLearnBegin(learn, crc);
  notice = JVS_PANEL_NOTICE_NONE;
  startWasHeld = true;
  backWasHeld = true;
  page = JVS_PANEL_PAGE_LEARN;
  clearScreen();
  buzzer.playMenuEnter();
}

// One 2x4 panel row: labels, then each role's Push switch.
void printPanelRow(uint8_t row, uint8_t firstRole, bool reviewing) {
  char line[24] = {};
  size_t used = 0;
  for (uint8_t role = firstRole; role < firstRole + 4u; ++role) {
    used += (size_t)snprintf(line + used, sizeof(line) - used, " %s  ",
                             jvsPanelRoleName(role));
  }
  printRow(row, line);

  used = 0;
  for (uint8_t role = firstRole; role < firstRole + 4u; ++role) {
    const uint8_t push = learn.draft.push[role];
    char cell[6] = {};
    if (!reviewing && role == learn.role) {
      snprintf(cell, sizeof(cell), "[??]");
    } else if (push != 0) {
      snprintf(cell, sizeof(cell), "[%2u]", push);
    } else if (reviewing || role < learn.role) {
      snprintf(cell, sizeof(cell), "[--]");
    } else {
      snprintf(cell, sizeof(cell), "[  ]");
    }
    used += (size_t)snprintf(line + used, sizeof(line) - used, "%s ", cell);
  }
  printRow(row + 1, line);
}

void renderPanelPage(bool reviewing) {
  if (!shouldRenderNow()) return;
  char line[24] = {};
  display.setFont(System5x7);
  display.set1X();
  printRow(0, reviewing ? "-- Panel Review --" : "-- Learn Panel --");
  printPanelRow(1, 0, reviewing);
  printPanelRow(3, kJvsPanelRoleK1, reviewing);

  if (reviewing) {
    snprintf(line, sizeof(line), "%u buttons learned",
             learn.draft.button_count);
    printRow(5, line);
    printRow(6, "Start = save");
    printRow(7, "Coin/Mode = discard");
    return;
  }
  switch (notice) {
    case JVS_PANEL_NOTICE_DUPLICATE:
      snprintf(line, sizeof(line), "Push%u already used",
               learn.last_push);
      break;
    case JVS_PANEL_NOTICE_MULTIPLE:
      snprintf(line, sizeof(line), "One button at a time");
      break;
    default:
      snprintf(line, sizeof(line), "Press %s",
               jvsPanelRoleName(learn.role));
      break;
  }
  printRow(5, line);
  printRow(6, learn.role < kJvsPanelRoleK1 ? "Start = no more P"
                                           : "Start = finish");
  printRow(7, "Coin/Mode = cancel");
}

void updateLearn(const PanelSwitches& switches) {
  switch (jvsPanelLearnUpdate(learn, switches.pushes, switches.start)) {
    case JVS_PANEL_LEARN_RECORDED:
    case JVS_PANEL_LEARN_ROW_DONE:
      notice = JVS_PANEL_NOTICE_NONE;
      forceRedraw = true;
      buzzer.playMenuNav();
      break;
    case JVS_PANEL_LEARN_DUPLICATE:
      notice = JVS_PANEL_NOTICE_DUPLICATE;
      forceRedraw = true;
      buzzer.playError();
      break;
    case JVS_PANEL_LEARN_MULTIPLE:
      notice = JVS_PANEL_NOTICE_MULTIPLE;
      forceRedraw = true;
      buzzer.playError();
      break;
    case JVS_PANEL_LEARN_FINISHED:
      notice = JVS_PANEL_NOTICE_NONE;
      if (learn.draft.button_count == 0) {
        buzzer.playError();
        returnToRoot();
        return;
      }
      buzzer.playMenuNav();
      page = JVS_PANEL_PAGE_REVIEW;
      clearScreen();
      break;
    case JVS_PANEL_LEARN_NONE:
    default:
      break;
  }
}

void renderRoot() {
  if (!shouldRenderNow()) return;
  char line[24] = {};
  display.setFont(System5x7);
  display.set1X();
  printRow(0, "-- JVS Panel --");

  const JvsPanelMap& map = jvsPanelGetMap();
  if (jvsPanelLearnedActive()) {
    snprintf(line, sizeof(line), "Now: Learned %u btn", map.button_count);
  } else if (jvsPanelLayoutButtons() != 0) {
    snprintf(line, sizeof(line), "Now: Auto %u btn", jvsPanelLayoutButtons());
  } else {
    snprintf(line, sizeof(line), "Now: Auto");
  }
  printRow(1, line);
  if (notice == JVS_PANEL_NOTICE_NO_BOARD) {
    printRow(2, "Board not ready");
  } else if (map.button_count != 0 && !jvsPanelLearnedActive()) {
    printRow(2, "Saved: other board");
  } else {
    printRow(2, "");
  }

  static const char* const kItems[kRootItemCount] = {
    "Learn", "Auto (guess)", "Back"
  };
  for (uint8_t item = 0; item < kRootItemCount; ++item) {
    snprintf(line, sizeof(line), "%c%s", item == rootCursor ? kMenuCursorMark : ' ',
             kItems[item]);
    printRow(3 + item, line);
  }
  printRow(6, "");
  printRow(7, "A = OK  B = Back");
}

void activateRootItem() {
  switch (rootCursor) {
    case 0:
      beginLearn();
      break;
    case 1:
      notice = JVS_PANEL_NOTICE_NONE;
      if (jvsPanelGetMap().button_count != 0) {
        jvsPanelClearMap();
        buzzer.playSave();
      } else {
        buzzer.playMenuNav();
      }
      forceRedraw = true;
      break;
    default:
      buzzer.playMenuNav();
      exitMenu();
      break;
  }
}

}  // namespace

void openJvsPanelLearning() {
  jvsPanelActive = true;
  jvsPanelInitialized = true;
  directLearning = true;
  page = JVS_PANEL_PAGE_ROOT;
  notice = JVS_PANEL_NOTICE_NONE;
  beginLearn();
  if (page != JVS_PANEL_PAGE_LEARN) exitMenu();
}

const char* jvsPanelMenuValue() {
  return jvsPanelLearnedActive() ? "Learned" : "Auto";
}

bool finishJvsPanelMenuForHold(bool save) {
  if (!jvsPanelActive) return true;
  if (!save || !jvsPanelInitialized || page == JVS_PANEL_PAGE_ROOT) {
    exitMenu();
    return true;
  }
  if (page != JVS_PANEL_PAGE_REVIEW || learn.draft.button_count == 0)
    holdSaveNotice = "Finish learning first";
  else if (!cabinetFresh() ||
      boardCrc() == 0 || boardCrc() != learn.draft.board_id_crc)
    holdSaveNotice = "Need fresh JVS data";
  else {
    jvsPanelSaveMap(learn.draft);
    exitMenu();
    return true;
  }
  clearScreen();
  printRow(0, "-- Save paused --");
  printRow(2, holdSaveNotice);
  printRow(5, "Select = continue");
  printRow(7, "Nav = cancel");
  buzzer.playError();
  return false;
}

void renderJvsPanelMenu(bool selectJustPressed, bool navigateJustPressed,
                        const MenuControllerInput& controllerInput) {
  if (!jvsPanelInitialized) {
    holdSaveNotice = nullptr;
    jvsPanelInitialized = true;
    directLearning = false;
    page = JVS_PANEL_PAGE_ROOT;
    notice = JVS_PANEL_NOTICE_NONE;
    rootCursor = 0;
    clearScreen();
  }
  if (holdSaveNotice) {
    if (selectJustPressed || controllerInput.aJust) { holdSaveNotice = nullptr; clearScreen(); }
    else if (navigateJustPressed || controllerInput.bJust) exitMenu();
    return;
  }

  if (page == JVS_PANEL_PAGE_ROOT) {
    if (controllerInput.bJust) {
      buzzer.playMenuNav();
      exitMenu();
      return;
    }
    if (navigateJustPressed || controllerInput.downJust) {
      rootCursor = (uint8_t)((rootCursor + 1u) % kRootItemCount);
      forceRedraw = true;
      buzzer.playMenuNav();
    }
    if (controllerInput.upJust) {
      rootCursor = (uint8_t)((rootCursor + kRootItemCount - 1u) %
                             kRootItemCount);
      forceRedraw = true;
      buzzer.playMenuNav();
    }
    if (selectJustPressed || controllerInput.aJust) {
      activateRootItem();
      if (!jvsPanelActive || page != JVS_PANEL_PAGE_ROOT) return;
    }
    renderRoot();
    return;
  }

  // A learned map belongs to the board captured at entry. Stale or replaced
  // cabinet data cannot advance or save a partial mapping.
  if (!cabinetFresh() ||
      boardCrc() == 0 || boardCrc() != learn.draft.board_id_crc) {
    buzzer.playError();
    returnToRoot();
    return;
  }

  // Learn and Review ignore the mapped controller: the adapter button, or a
  // fresh Coin/Service press, cancels.
  const PanelSwitches switches = readPanelSwitches();
  const bool backPressed = switches.back && !backWasHeld;
  const bool startPressed = switches.start && !startWasHeld;
  backWasHeld = switches.back;
  startWasHeld = switches.start;
  if (selectJustPressed || navigateJustPressed || backPressed) {
    buzzer.playError();
    returnToRoot();
    return;
  }

  if (page == JVS_PANEL_PAGE_LEARN) {
    updateLearn(switches);
    if (page == JVS_PANEL_PAGE_LEARN) renderPanelPage(false);
    return;
  }

  if (startPressed) {
    jvsPanelSaveMap(learn.draft);
    buzzer.playSave();
    returnToRoot();
    return;
  }
  renderPanelPage(true);
}

#elif defined(ADAPT_CAP_JVS_MASTER_INGRESS)

// Other products leave this file empty; nothing outside JVS ingress calls it.
#include "menu_ui_state.h"

void openJvsPanelLearning() {
  jvsPanelActive = false;
  jvsPanelInitialized = false;
}

const char* jvsPanelMenuValue() { return ""; }
bool finishJvsPanelMenuForHold(bool) {
  jvsPanelActive = jvsPanelInitialized = false;
  return true;
}

void renderJvsPanelMenu(bool, bool, const MenuControllerInput&) {
  jvsPanelActive = false;
  jvsPanelInitialized = false;
}

#endif
