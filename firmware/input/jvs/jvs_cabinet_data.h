#pragma once

// Fresh identified replies prove the link. The sense ADC flags are single
// readings and can drop while matching replies continue.
template <typename Board>
inline bool jvsCabinetDataFresh(const Board& board, bool syncedRecently) {
  return board.id_received && board.function_check_received && board.io_id[0] &&
         syncedRecently;
}

// A saved mapping is refused for an identified board that differs, or for one
// replying without an ID. Identity survives a gap in replies, so this answer
// does not change until the bus really re-enumerates.
template <typename Board>
inline bool jvsCabinetRejectsMapping(const Board& board, bool syncedRecently,
                                     bool mappingMatches) {
  return board.id_received ? !mappingMatches : syncedRecently;
}
