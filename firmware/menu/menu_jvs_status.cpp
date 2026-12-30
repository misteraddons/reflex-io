#include "../product_config.h"
#include "menu_jvs_status.h"

#if defined(ADAPT_CAP_JVS_MASTER_INGRESS) && defined(ENABLE_INPUT_JVS) && \
    defined(ADAPT_FEATURE_OLED_DISPLAY)

#include <Arduino.h>
#include <stdio.h>

#include "../input/jvs/jvs_host_runtime.h"
#include "../platform/buzzer.h"
#include "../platform/display_runtime_state.h"
#include "menu_helpers.h"
#include "menu_jvs_analog.h"
#include "menu_ui_state.h"

namespace {

constexpr uint32_t kStatusRefreshMs = 250;
uint32_t lastStatusRenderMs = 0;
char statusRows[8][22] = {};
bool statusRowsValid = false;

void printStatusRow(uint8_t row, const char* text) {
  char visible[22] = {};
  for (uint8_t i = 0; i < 21 && text[i]; ++i) visible[i] = text[i];
  bool changed = !statusRowsValid;
  for (uint8_t i = 0; i < sizeof(visible); ++i) {
    if (statusRows[row][i] != visible[i]) changed = true;
    statusRows[row][i] = visible[i];
  }
  if (!changed) return;
  if (row == 0) {
    printCenteredMenuTitle(display, visible);
    return;
  }
  display.setRow(row);
  display.setCol(0);
  clearRow(row);
  display.print(visible);
}

// A count in at most three characters, so three of them fit on a row: 999,
// then 1k to 99k, where it stays.
struct ShortCount {
  char text[6];
  explicit ShortCount(uint32_t count) {
    if (count < 1000u) {
      snprintf(text, sizeof(text), "%u", static_cast<unsigned>(count));
    } else {
      const uint32_t thousands = count / 1000u;
      snprintf(text, sizeof(text), "%uk", static_cast<unsigned>(thousands > 99u ? 99u : thousands));
    }
  }
};

}  // namespace

void renderJvsStatus(bool selectJustPressed, bool navigateJustPressed,
                     const MenuControllerInput& controllerInput) {
  if (selectJustPressed || controllerInput.aJust) {
    jvsStatusActive = false;
    jvsStatusInitialized = false;
    openJvsAnalogDiagnostics();
    return;
  }
  if (navigateJustPressed || controllerInput.bJust) {
    jvsStatusActive = false;
    jvsStatusInitialized = false;
    display.clear();
    buzzer.playMenuNav();
    return;
  }

  const uint32_t now = millis();
  if (jvsStatusInitialized &&
      now - lastStatusRenderMs < kStatusRefreshMs) {
    return;
  }
  if (!jvsStatusInitialized) statusRowsValid = false;
  jvsStatusInitialized = true;
  lastStatusRenderMs = now;

  const JvsHostState& state = getJvsHostState();
  const JvsBoardInfo& board = getJvsBoardInfo();
  const JvsDebugSnapshot debug = getJvsDebugSnapshot();
  const uint32_t syncAge =
      state.last_sync_at_ms == 0 ? 0xffffffffu : now - state.last_sync_at_ms;
  char line[32] = {};

  display.setFont(System5x7);
  display.set1X();
  printStatusRow(0, debug.wires_swapped ? "D+/D- Swapped" : "JVS Status");

  const bool noAnswer = !board.id_received && debug.no_answer;
  if (board.id_received && board.io_id[0] != '\0') {
    // Match printOledMarqueeText's 250 ms phase and end holds, caching only
    // the visible window so an unchanged hold does not write to the OLED.
    size_t len = 0;
    while (board.io_id[len]) ++len;
    size_t offset = 0;
    if (len > 21) {
      const uint8_t overflow = static_cast<uint8_t>(len - 21);
      const uint8_t phase = static_cast<uint8_t>((now / 250) % (overflow + 13));
      offset = phase < 6 ? 0 : phase < 6 + overflow ? phase - 6 : overflow;
    }
    printStatusRow(1, board.io_id + offset);
  } else if (noAnswer) {
    printStatusRow(1, "No answer from board");
  } else if (!board.id_received && debug.fault_step != 0) {
    snprintf(line, sizeof(line), "No ID, stopped at %u", debug.fault_step);
    printStatusRow(1, line);
  } else {
    printStatusRow(1, board.id_received ? "Board has no name" : "Looking for a board");
  }

  snprintf(line, sizeof(line), "Conn%u Rdy%u S%u %umV",
           state.connected ? 1u : 0u,
           state.ready ? 1u : 0u,
           debug.machine_state,
           debug.sense_mv);
  printStatusRow(2, line);

  if (noAnswer || (!board.id_received && !state.connected)) {
    printStatusRow(3, "Check cable and power");
  } else {
    snprintf(line, sizeof(line), "P%u B%u C%u A%ux%u",
             board.players, getJvsPhysicalButtonsPerPlayer(board),
             board.coins, board.analog_channels, board.analog_bits);
    printStatusRow(3, line);
  }

  const ShortCount syncs(debug.synced_count);
  if (syncAge == 0xffffffffu) {
    snprintf(line, sizeof(line), "Sync %s age ---", syncs.text);
  } else {
    const bool seconds = syncAge >= 10000u;
    snprintf(line, sizeof(line), "Sync %s age %lu%s", syncs.text,
             static_cast<unsigned long>(seconds ? syncAge / 1000u : syncAge),
             seconds ? "s" : "ms");
  }
  printStatusRow(4, line);

  snprintf(line, sizeof(line), "Reset%s TO%s Bad%s",
           ShortCount(debug.bus_reset_count).text,
           ShortCount(debug.reply_timeout_count).text,
           ShortCount(debug.bad_reply_count).text);
  printStatusRow(5, line);

  snprintf(line, sizeof(line), "RX%s TX%s Err%s",
           ShortCount(debug.uart_rx_byte_count).text,
           ShortCount(debug.uart_tx_byte_count).text,
           ShortCount(debug.uart_rx_error_count).text);
  printStatusRow(6, line);
  printStatusRow(7, "Left=Back  Right=Axes");
  statusRowsValid = true;
}

#else

void renderJvsStatus(bool, bool, const MenuControllerInput&) {}

#endif
