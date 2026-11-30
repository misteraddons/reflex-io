#include "../../product_config.h"

#if ADAPT_POLICY_MIXED_RETRO_INPUT
#include "mixed_ports_feature.h"

#include <cstdlib>

#include "../../core/mixed_port_settings.h"
#include "../../core/persisted_input_mode.h"
#include "../../core/serial_command_parser.h"
#include "../../input/mixed/input_mixed_runtime_state.h"
#include "../../menu/menu_input_mode.h"

namespace {

void printSavedPorts(Print& out) {
  const MixedPortSettings settings = readMixedPortSettings();
  out.print(F("MIXEDPORTS P1="));
  out.print(persistedInputModeId(settings.port[0]));
  out.print(F(" P2="));
  out.print(persistedInputModeId(settings.port[1]));
  out.println(F(" APPLY=REBOOT"));
}

bool parseMode(char*& args, DeviceEnum& mode) {
  char* end = nullptr;
  const long id = strtol(args, &end, 10);
  if (end == args || (*end && *end != ' ' && *end != '\t') ||
      id < 0 || id >= PERSISTED_INPUT_MODE_ID_INVALID) {
    return false;
  }
  args = serialSkipSpaces(end);
  mode = deviceModeFromPersistedInputModeId(static_cast<uint8_t>(id));
  return inputMixedPortChoiceSupported(mode);
}

bool serialCommand(const char* command, Print& out) {
  char* args = nullptr;
  if (!serialCommandStartsWith(command, "MIXEDPORTS", &args)) {
    return false;
  }
  if (*args == '\0') {
    printSavedPorts(out);
    return true;
  }
  if (serialTextEqualsExact(args, "LIST")) {
    for (uint8_t ordinal = 0; ordinal < RZORD_LAST; ++ordinal) {
      const DeviceEnum mode = static_cast<DeviceEnum>(ordinal);
      if (!inputMixedPortChoiceSupported(mode)) continue;
      out.print(F("MIXEDPORT MODE="));
      out.print(persistedInputModeId(mode));
      out.print(F(" NAME=\""));
      out.print(getInputModeName(mode));
      out.println('"');
    }
    out.println(F("OK:MIXEDPORTS_LIST"));
    return true;
  }
  MixedPortSettings settings;
  if (!parseMode(args, settings.port[0]) || !parseMode(args, settings.port[1]) || *args) {
    out.println(F("ERR:MIXEDPORTS Use MIXEDPORTS LIST for available protocol IDs"));
  } else if (!inputMixedPortChoicesCompatible(settings.port[0], settings.port[1])) {
    out.println(F("ERR:MIXEDPORTS Incompatible protocols"));
  } else if (!saveMixedPortSettings(settings)) {
    out.println(F("ERR:MIXEDPORTS Save failed"));
  } else {
    printSavedPorts(out);
    out.println(F("OK:MIXEDPORTS Reboot with Input Auto and DInput/MiSTer to apply"));
  }
  return true;
}

void serialHelp(Print& out) {
  out.println(F("MIXEDPORTS | MIXEDPORTS LIST | MIXEDPORTS <P1 ID> <P2 ID>"));
}

}  // namespace

const FeatureModule kMixedPortsFeatureModule = {
    "mixed_ports", nullptr, nullptr, serialCommand, serialHelp, nullptr, nullptr,
};
#endif
