#include "../product_config.h"
#include "menu_jvs_output_status.h"
#if defined(ADAPT_CAP_JVS_INPUT_STATUS) && defined(ADAPT_FEATURE_OLED_DISPLAY)
#include <Arduino.h>
#include "menu_helpers.h"
#include "menu_mode_labels.h"
#include "../platform/display_runtime_state.h"
#include "../output/auth/auth_status.h"
#include "../output/auth/ps_auth_dongle_runtime.h"
#include "../output/output_runtime_state.h"

namespace {
bool active = false;
uint32_t lastRender = 0;
char outputRows[8][22] = {};
bool outputRowsValid = false;
void row(uint8_t n, const char* label, const char* value) {
  char visible[22] = {};
  uint8_t i = 0;
  while (*label && i < 21) visible[i++] = *label++;
  while (*value && i < 21) visible[i++] = *value++;
  bool changed = !outputRowsValid;
  for (uint8_t j = 0; j < sizeof(visible); ++j) {
    if (outputRows[n][j] != visible[j]) changed = true;
    outputRows[n][j] = visible[j];
  }
  if (!changed) return;
  display.setCursor(0, n); display.print(visible); display.clearToEOL();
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
  const PsAuthDongleStatus donor = ps_auth_dongle_status();
  const bool needed = authOutputModeRequiresAuth(mode);
  const bool provider = needed && authOutputModeHasProvider(mode);
  display.setFont(System5x7); display.set1X();
  row(0, "", "-- Output/Auth --");
  row(1, "Set: ", getOutputShortName(configuredOutputMode));
  row(2, "Using: ", getOutputShortName(mode));
  row(3, "Donor: ", donor.connected ? "Connected" : "Missing");
  row(4, "Provider: ", !needed ? "Not needed" : provider ? "Available" : "Missing");
  row(5, "Donor req: ", !needed ? "Not needed" : !donor.connected ? "No donor" : donor.busy ? "Busy" : donor.signature_ready ? "Ready" : "Idle");
  row(6, "", "Read-only status");
  row(7, "", "Select/Back = exit");
  outputRowsValid = true;
  return true;
}
#else
void openJvsOutputStatus() {}
bool jvsOutputStatusActive() { return false; }
void closeJvsOutputStatus() {}
bool handleJvsOutputStatus(const MenuControllerInput&, bool, bool, uint8_t, uint8_t, bool) { return false; }
#endif
