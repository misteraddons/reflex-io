#pragma once

// Input-owned boot/setup boundary used by the firmware entrypoint.

void restoreInputModeFromScratchRegisters();
#if ADAPT_POLICY_MIXED_RETRO_INPUT
bool resolveSavedMixedInputAtBoot(bool autoOutputResolvedBoot);
#endif
void resolveAutomaticSwitchProfileInputAtBoot(bool autoOutputResolvedBoot);
void initializeInputModuleForBoot();
void initializeInputModuleForRuntimeModeChange();
void maybeSetupInputUsbBridge(bool outputUsbReady);
