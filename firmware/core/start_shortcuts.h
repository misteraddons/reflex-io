#pragma once

#include "../product_config.h"

#if ADAPT_POLICY_FIXED_HOTKEY_ASSIGNMENTS
#include "directional_hotkey_policy.h"
#include "../output/output_runtime_state.h"

namespace start_shortcuts {

enum class Gesture : uint8_t { Left, Right, Up, Down, Hold };
uint16_t holdMs();

struct Activity {
  Gesture gesture{};
  direction_hotkey::Action action{};
  outputMode_t output{};
  uint8_t port = 0;
  uint32_t at = 0;
};

// Query the same eligibility and labels used by the runtime.
const char* assignedLabel(uint8_t port, Gesture gesture);
const char* actionLabel(Gesture gesture, direction_hotkey::Action action, outputMode_t output);
const char* homeLabel(outputMode_t output);
bool routedPort(uint8_t port, outputMode_t output);
void activate(uint8_t port, Gesture gesture, direction_hotkey::Action action);
void clearActivity();
bool recentActivity(Activity& activity);

}  // namespace start_shortcuts
#endif
