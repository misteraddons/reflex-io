#include "../product_config.h"
#include "menu_jvs_output_status.h"
#if defined(ADAPT_CAP_JVS_INPUT_STATUS) && defined(ADAPT_FEATURE_OLED_DISPLAY)
#include <Arduino.h>
#include <string.h>
#include "menu_auth_status.h"
#include "menu_helpers.h"
#include "menu_mode_labels.h"
#include "../platform/display_runtime_state.h"
#include "../output/output_runtime_state.h"

namespace {
bool active = false;
uint32_t lastRender = 0;
char outputRows[8][32] = {};
bool outputRowsValid = false;
void row(uint8_t n, const char* label, const char* value) {
  char text[sizeof(outputRows[0])];
  snprintf(text, sizeof(text), "%s|%s", label, value);
  bool changed = !outputRowsValid;
  if (strcmp(outputRows[n], text) != 0) changed = true;
  if (!changed) return;
  strcpy(outputRows[n], text);
  if (n == 0) { printCenteredMenuTitle(display, value); return; }
  if (n == 7) { display.setCursor(0, n); printMenuButton(display, value, true); display.clearToEOL(); return; }
  printMenuValueRow(display, n, false, label, value);
}
}
bool jvsOutputStatusActive() { return active; }
void openJvsOutputStatus() { active = true; lastRender = 0; outputRowsValid = false; }
void closeJvsOutputStatus() { active = false; }
bool handleJvsOutputStatus(const MenuControllerInput& input, bool nav, bool change,
                           uint8_t selected, uint8_t scroll, bool bottom) {
  if (!active) return false;
  if (nav || change || input.aJust || input.bJust || input.leftJust) {
    closeJvsOutputStatus(); display.clear(); renderMenu(selected, scroll, bottom); return true;
  }
  const uint32_t now = millis();
  if (lastRender && now - lastRender < 250) return true;
  lastRender = now ? now : 1;
  const outputMode_t mode = canonicalizeOutputMode(get_effective_output_mode());
  AuthStatusRow rows[kAuthStatusRowCount];
  authStatusRows(mode, rows);
  display.setFont(System5x7); display.set1X();
  row(0, "", "Auth Status");
  row(1, "Output", getOutputShortName(mode));
  for (uint8_t i = 0; i < kAuthStatusRowCount; ++i) row(i + 2, rows[i].label, rows[i].value);
  row(7, "", "Back");
  outputRowsValid = true;
  return true;
}
#else
void openJvsOutputStatus() {}
bool jvsOutputStatusActive() { return false; }
void closeJvsOutputStatus() {}
bool handleJvsOutputStatus(const MenuControllerInput&, bool, bool, uint8_t, uint8_t, bool) { return false; }
#endif
