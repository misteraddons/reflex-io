#include "input_mixed_runtime_state.h"

#include "../../product_config.h"
#if ADAPT_POLICY_MIXED_RETRO_INPUT
#include "../../output/output_capabilities.h"
#include "../../output/output_runtime_state.h"
#include "../autodetect/input_autodetect_runtime.h"
#endif

namespace {

enum MixedInputFamily : uint8_t {
  MIXED_FAMILY_NONE = 0,
  MIXED_FAMILY_JOYBUS,
  MIXED_FAMILY_SNES,
  MIXED_FAMILY_SATURN,
  MIXED_FAMILY_SMS,
  MIXED_FAMILY_PCE,
  MIXED_FAMILY_PSX,
  MIXED_FAMILY_WII,
  MIXED_FAMILY_NEOGEO,
  MIXED_FAMILY_3DO,
  MIXED_FAMILY_JAGUAR,
  MIXED_FAMILY_DREAMCAST,
  MIXED_FAMILY_DRIVING,
  MIXED_FAMILY_INTV,
  MIXED_FAMILY_COLECO,
  MIXED_FAMILY_CDI,
};

DeviceEnum mixed_port_mode[INPUT_MIXED_PORT_COUNT] = { RZORD_NONE, RZORD_NONE };
bool mixed_mode_active = false;

// Cross-library mixed mode is intentionally off for production. Same-family
// combinations are handled by their native family drivers; true cross-library
// support needs a per-port neutral-frame pipeline that does not depend on the
// global deviceMode during output conversion.
constexpr bool kEnableCrossLibraryMixedSupervisor = false;

MixedInputFamily familyForMode(DeviceEnum mode) {
  if (mode >= RZORD_LAST) return MIXED_FAMILY_NONE;
  switch (mode) {
    #if defined(ENABLE_INPUT_N64) || defined(ENABLE_INPUT_GAMECUBE) || defined(ENABLE_INPUT_GBA)
    #ifdef ENABLE_INPUT_N64
    case RZORD_N64:
    #endif
    #ifdef ENABLE_INPUT_GAMECUBE
    case RZORD_GAMECUBE:
    #endif
    #ifdef ENABLE_INPUT_GBA
    case RZORD_GBA:
    #endif
      return MIXED_FAMILY_JOYBUS;
    #endif

    #if defined(ENABLE_INPUT_NES) || defined(ENABLE_INPUT_SNES) || defined(ENABLE_INPUT_VBOY)
    case RZORD_NES:
    case RZORD_SNES:
    case RZORD_VBOY:
      return MIXED_FAMILY_SNES;
    #endif

    #if defined(ENABLE_INPUT_SATURN) || defined(ENABLE_INPUT_MEGADRIVE)
    case RZORD_SATURN:
    case RZORD_MEGADRIVE:
      return MIXED_FAMILY_SATURN;
    #endif

    #if defined(ENABLE_INPUT_SMS) || defined(ENABLE_INPUT_JPC)
    case RZORD_SMS:
    case RZORD_JPC:
      return MIXED_FAMILY_SMS;
    #endif

    #ifdef ENABLE_INPUT_PCE
    case RZORD_PCE:
      return MIXED_FAMILY_PCE;
    #endif

    #ifdef ENABLE_INPUT_PSX
    case RZORD_PSX:
    #ifdef ENABLE_INPUT_PSX_JOG
    case RZORD_PSX_JOG:
    #endif
    #ifdef ENABLE_INPUT_PSX_DANCE
    case RZORD_PSX_DANCE:
    #endif
      return MIXED_FAMILY_PSX;
    #endif

    #ifdef ENABLE_INPUT_WII
    case RZORD_WII:
      return MIXED_FAMILY_WII;
    #endif

    #ifdef ENABLE_INPUT_NEOGEO
    case RZORD_NEOGEO:
      return MIXED_FAMILY_NEOGEO;
    #endif

    #ifdef ENABLE_INPUT_3DO
    case RZORD_3DO:
      return MIXED_FAMILY_3DO;
    #endif

    #ifdef ENABLE_INPUT_JAGUAR
    case RZORD_JAGUAR:
      return MIXED_FAMILY_JAGUAR;
    #endif

    #ifdef ENABLE_INPUT_DREAMCAST
    case RZORD_DREAMCAST:
      return MIXED_FAMILY_DREAMCAST;
    #endif

    #ifdef ENABLE_INPUT_DRIVING
    case RZORD_DRIVING:
      return MIXED_FAMILY_DRIVING;
    #endif

    #ifdef ENABLE_INPUT_INTV
    case RZORD_INTV:
      return MIXED_FAMILY_INTV;
    #endif

    #ifdef ENABLE_INPUT_COLECOVISION
    case RZORD_COLECOVISION:
      return MIXED_FAMILY_COLECO;
    #endif

    #ifdef ENABLE_INPUT_CDI
    case RZORD_CDI:
      return MIXED_FAMILY_CDI;
    #endif

    default:
      return MIXED_FAMILY_NONE;
  }
}

bool mixedModeFamilyMaskSafe(MixedInputFamily family) {
  switch (family) {
    case MIXED_FAMILY_JOYBUS:
    case MIXED_FAMILY_SATURN:
    case MIXED_FAMILY_WII:
      return true;
    default:
      return false;
  }
}

}  // namespace

void clearInputMixedModeState() {
  mixed_port_mode[0] = RZORD_NONE;
  mixed_port_mode[1] = RZORD_NONE;
  mixed_mode_active = false;
}

bool inputMixedPortModeSupported(uint8_t port, DeviceEnum mode) {
  if (port >= INPUT_MIXED_PORT_COUNT) {
    return false;
  }

  return familyForMode(mode) != MIXED_FAMILY_NONE;
}

bool inputMixedModesNeedSupervisor(DeviceEnum port0Mode, DeviceEnum port1Mode) {
#if ADAPT_POLICY_MIXED_RETRO_INPUT
  const auto first = familyForMode(port0Mode);
  const auto second = familyForMode(port1Mode);
  if (port0Mode == port1Mode || first == MIXED_FAMILY_NONE ||
      second == MIXED_FAMILY_NONE) return false;

#if !ADAPT_POLICY_MAPLE_COMPACT_TX
  // Legacy Maple needs both PIO instruction stores. With compact TX, it
  // shares PIO1 with its RX and leaves PIO0 available for the other port.
  if (first == MIXED_FAMILY_DREAMCAST || second == MIXED_FAMILY_DREAMCAST) {
    const auto peer = first == MIXED_FAMILY_DREAMCAST ? second : first;
    if (peer == MIXED_FAMILY_JOYBUS || peer == MIXED_FAMILY_CDI) return false;
  }
#endif
  return true;
#else
  if (!kEnableCrossLibraryMixedSupervisor) {
    return false;
  }

  if (port0Mode == RZORD_NONE || port1Mode == RZORD_NONE) {
    return false;
  }
  if (!inputMixedPortModeSupported(0, port0Mode) ||
      !inputMixedPortModeSupported(1, port1Mode)) {
    return false;
  }

  MixedInputFamily family0 = familyForMode(port0Mode);
  MixedInputFamily family1 = familyForMode(port1Mode);
  return family0 != MIXED_FAMILY_NONE &&
         family1 != MIXED_FAMILY_NONE &&
         mixedModeFamilyMaskSafe(family0) &&
         mixedModeFamilyMaskSafe(family1) &&
         family0 != family1;
#endif
}

#if ADAPT_POLICY_MIXED_RETRO_INPUT
bool inputMixedPortChoiceSupported(DeviceEnum mode) {
  return mode == RZORD_AUTODETECT || familyForMode(mode) != MIXED_FAMILY_NONE;
}

bool inputMixedPortChoicesCompatible(DeviceEnum port0Mode, DeviceEnum port1Mode) {
  return inputMixedPortChoiceSupported(port0Mode) &&
         inputMixedPortChoiceSupported(port1Mode) &&
         (port0Mode == RZORD_AUTODETECT || port1Mode == RZORD_AUTODETECT ||
          port0Mode == port1Mode || inputMixedModesNeedSupervisor(port0Mode, port1Mode));
}

bool configureSavedInputMixedModes(DeviceEnum port0Mode, DeviceEnum port1Mode) {
  if (!mixedBootDiscoveryAllowed() ||
      !output_supports_mixed_retro_input(get_effective_output_mode()) ||
      port0Mode == port1Mode ||
      !inputMixedPortChoicesCompatible(
          port0Mode == RZORD_NONE ? RZORD_AUTODETECT : port0Mode,
          port1Mode == RZORD_NONE ? RZORD_AUTODETECT : port1Mode) ||
      port0Mode == RZORD_AUTODETECT || port1Mode == RZORD_AUTODETECT) {
    return false;
  }
  mixed_port_mode[0] = port0Mode;
  mixed_port_mode[1] = port1Mode;
  mixed_mode_active = true;
  finishMixedBootDiscovery();
  return true;
}
#endif

void configureInputMixedAutoDetectModes(DeviceEnum port0Mode, DeviceEnum port1Mode) {
  mixed_port_mode[0] = port0Mode;
  mixed_port_mode[1] = port1Mode;
  mixed_mode_active = inputMixedModesNeedSupervisor(port0Mode, port1Mode);
#if ADAPT_POLICY_MIXED_RETRO_INPUT
  mixed_mode_active = mixed_mode_active && mixedBootDiscoveryAllowed() &&
      output_supports_mixed_retro_input(get_effective_output_mode());
#endif
  if (!mixed_mode_active) {
    if (port0Mode == RZORD_NONE) {
      mixed_port_mode[0] = RZORD_NONE;
    }
    if (port1Mode == RZORD_NONE) {
      mixed_port_mode[1] = RZORD_NONE;
    }
  }
}

bool inputMixedModeActive() {
  return mixed_mode_active;
}

DeviceEnum inputMixedPortMode(uint8_t port) {
  if (port >= INPUT_MIXED_PORT_COUNT) {
    return RZORD_NONE;
  }
  return mixed_port_mode[port];
}
