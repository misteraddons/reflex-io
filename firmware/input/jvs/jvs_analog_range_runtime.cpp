#include "../../product_config.h"
#include "jvs_analog_range_runtime.h"
#include <cstring>

#if defined(ENABLE_INPUT_JVS)

namespace {
struct State {
  JvsAnalogRangeLearner learner{};
  JvsAnalogConfig saved{};
  uint16_t boardCrc=0;
  uint8_t bits=0, bus[4]{};
  uint32_t sync=0;
  bool valid=false, seenSync=false;
};
State states[kJvsMaxPlayers];
JvsPanelDetector panelDetector;
uint32_t panelSync = 0;
}
const JvsAnalogConfig& jvsEffectiveAnalogConfig(uint8_t player) {
  if (player >= kJvsMaxPlayers || !states[player].valid ||
      std::memcmp(&states[player].saved, &jvsAnalogGetConfig(), sizeof(JvsAnalogConfig)) != 0)
    return jvsAnalogGetConfig();
  return states[player].learner.effective;
}
bool jvsCopyLearnedAnalogRanges(uint8_t player, const JvsBoardInfo& board,
                                const uint8_t* bus, JvsAnalogConfig& config) {
  if (player >= kJvsMaxPlayers || !states[player].valid || !bus ||
      !board.id_received || !board.function_check_received || !board.io_id[0]) return false;
  const State& state = states[player];
  if (state.boardCrc != jvsAnalogBoardIdCrc(board.io_id) ||
      state.bits != board.analog_bits || state.saved.expected_bits != board.analog_bits ||
      std::memcmp(state.bus, bus, sizeof(state.bus)) != 0 ||
      !jvsAnalogConfigMatchesBoard(state.saved, board.io_id,
                                   state.saved.expected_channels, board.analog_bits) ||
      std::memcmp(&state.saved, &jvsAnalogGetConfig(), sizeof(JvsAnalogConfig)) != 0 ||
      std::memcmp(&state.saved, &state.learner.effective, sizeof(JvsAnalogConfig)) == 0)
    return false;
  config = state.learner.effective;
  return true;
}
void jvsResetAnalogRange(uint8_t player) {
  if (player < kJvsMaxPlayers) states[player].valid=false;
}
void jvsObserveAnalogRange(uint8_t player, const JvsAnalogConfig& saved,
                           const JvsBoardInfo& board, const uint8_t* bus,
                           const uint16_t* values, uint32_t sync) {
  if (player >= kJvsMaxPlayers) return;
  State& s=states[player];
  const uint16_t crc=jvsAnalogBoardIdCrc(board.io_id);
  if (!s.valid || s.boardCrc != crc || s.bits != board.analog_bits ||
      std::memcmp(&s.saved, &saved, sizeof(saved)) || std::memcmp(s.bus,bus,4)) {
    s.saved=saved; s.learner.reset(saved); s.boardCrc=crc; s.bits=board.analog_bits;
    std::memcpy(s.bus,bus,4); s.valid=true; s.seenSync=false;
  }
  if (s.seenSync && s.sync==sync) return;
  s.seenSync=true; s.sync=sync;
  for (uint8_t i=0; i<4; ++i)
    if (bus[i] != 0xff) s.learner.observe(i, values[i], jvsAnalogMinimumTravel(board.analog_bits));
}
void jvsObservePanelDetector(const JvsHostState& state, const JvsBoardInfo& board,
                             uint32_t sync) {
  if (sync == panelSync || !board.id_received || !board.function_check_received) return;
  panelSync = sync;
  panelDetector.observe(board.io_id, state.analog_channels, board.analog_bits,
                        state.analog_values);
}
const JvsPanelDetector& jvsPanelDetector() { return panelDetector; }
bool jvsDetectedPanelConfig(JvsAnalogConfig& config) {
  return panelDetector.displayConfig(config);
}

#endif
