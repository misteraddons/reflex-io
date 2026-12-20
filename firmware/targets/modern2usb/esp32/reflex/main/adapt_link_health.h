#pragma once

#include <stdint.h>

#include "../../../../../input/esp32_spi/esp32_spi_protocol.h"

// ESP32 view of the RP2040 link, fed once per completed SPI transaction.
//
// Health proof: a new RP2040 sends a heartbeat in every idle transaction. It
// echoes the sequence of the last bridge packet it accepted and the low byte
// of its accepted-packet counter. The link is proven only while heartbeats
// echo a sequence this ESP32 actually sent, report a fresh bridge and show
// the counter advancing, so SPI clocking alone (or a bridge the RP2040
// rejects) no longer confirms an OTA image.
//
// Negotiation: an RP2040 that never sends a heartbeat is an older image. The
// legacy clock-only rule then still applies, so a good ESP32 image confirms
// with it, unless control packets carrying the control magic keep failing
// version or CRC checks, which means this image cannot parse its peer.
namespace adapt_link {

constexpr uint32_t kProofMaxAgeMs = 1000;
constexpr uint32_t kRp2040StatusMaxAgeMs = 1000;
// Upper bound on an RP2040 install after COMPLETE: reboot, stage-3 copy of up
// to 640 KiB, the candidate's trial (watchdog-bounded) and a possible
// restore. The lease ends earlier once a heartbeat shows the RP2040 settled.
constexpr uint32_t kRp2040InstallLeaseMs = 120000;
constexpr uint32_t kControlRejectLimit = 4;
constexpr uint8_t kSequenceHistory = 4;

struct State {
  uint8_t tx_sequence[kSequenceHistory];
  uint8_t tx_count;
  bool heartbeat_seen;
  bool last_rx_heartbeat;
  bool proof_seen;
  bool busy_seen;
  uint8_t last_count;
  uint8_t last_flags;
  uint32_t last_heartbeat_ms;
  uint32_t last_proof_ms;
  // Last heartbeat that reported an RP2040 update or trial. The RP2040 sends
  // UPDATING only while it serves an install through this bridge or reaches
  // a trial; a USB CDC or BOOTSEL install stops its bridge polling instead,
  // which rp2040Quiet() covers.
  uint32_t last_busy_ms;
  uint32_t control_rejects;
};

// Record the sequence of a bridge packet this ESP32 just transmitted.
inline void noteTransmitted(State& state, uint8_t sequence) {
  for (uint8_t index = kSequenceHistory - 1u; index > 0; --index) {
    state.tx_sequence[index] = state.tx_sequence[index - 1u];
  }
  state.tx_sequence[0] = sequence;
  if (state.tx_count < kSequenceHistory) ++state.tx_count;
}

inline bool sequenceRecentlySent(const State& state, uint8_t sequence) {
  for (uint8_t index = 0; index < state.tx_count; ++index) {
    if (state.tx_sequence[index] == sequence) return true;
  }
  return false;
}

// Observe the control slot (byte 0) of a received RP2040 transaction.
// `control_valid` is the caller's magic, version and CRC check.
inline void observe(State& state, const Esp32SpiControlPacket& control,
                    bool control_valid, uint32_t now_ms) {
  const bool heartbeat =
      control_valid && esp32SpiControlIsHeartbeat(control);
  state.last_rx_heartbeat = heartbeat;
  if (!control_valid) {
    if (control.magic == ESP32_SPI_CONTROL_MAGIC) ++state.control_rejects;
    return;
  }
  if (!heartbeat) return;
  const bool advanced =
      state.heartbeat_seen && control.slot != state.last_count;
  const bool echoed = sequenceRecentlySent(state, control.value);
  if ((control.flags & ESP32_SPI_HEARTBEAT_BRIDGE_FRESH) != 0 &&
      echoed && advanced) {
    state.proof_seen = true;
    state.last_proof_ms = now_ms;
  }
  state.heartbeat_seen = true;
  state.last_count = control.slot;
  state.last_flags = control.flags;
  state.last_heartbeat_ms = now_ms;
  if ((control.flags & (ESP32_SPI_HEARTBEAT_RP2040_UPDATING |
                        ESP32_SPI_HEARTBEAT_RP2040_TRIAL)) != 0) {
    state.busy_seen = true;
    state.last_busy_ms = now_ms;
  }
}

inline bool linkProven(const State& state, uint32_t now_ms) {
  return state.proof_seen &&
      static_cast<uint32_t>(now_ms - state.last_proof_ms) <= kProofMaxAgeMs;
}

// The OTA health input. `legacy_clock_fresh` is the old rule: a completed
// SPI transaction within the last second.
inline bool peerHealthy(const State& state, uint32_t now_ms,
                        bool legacy_clock_fresh) {
#if defined(ADAPT_LINK_HEALTH_TEST_LEGACY_CLOCK_ONLY)
  // Host mutation control: the rule before heartbeats existed.
  (void)state;
  (void)now_ms;
  return legacy_clock_fresh;
#else
  if (state.heartbeat_seen) return linkProven(state, now_ms);
  return legacy_clock_fresh &&
      state.control_rejects < kControlRejectLimit;
#endif
}

inline bool rp2040StatusFresh(const State& state, uint32_t now_ms) {
  return state.heartbeat_seen &&
      static_cast<uint32_t>(now_ms - state.last_heartbeat_ms) <=
          kRp2040StatusMaxAgeMs;
}

// The RP2040 says it is transferring, completing or trialing an update.
inline bool rp2040Busy(const State& state, uint32_t now_ms) {
  return rp2040StatusFresh(state, now_ms) &&
      (state.last_flags & (ESP32_SPI_HEARTBEAT_RP2040_UPDATING |
                           ESP32_SPI_HEARTBEAT_RP2040_TRIAL)) != 0;
}

inline bool rp2040TrialActive(const State& state, uint32_t now_ms) {
  return rp2040StatusFresh(state, now_ms) &&
      (state.last_flags & ESP32_SPI_HEARTBEAT_RP2040_TRIAL) != 0;
}

// A heartbeat received after `since_ms` shows a settled RP2040 with a
// working bridge: the candidate was accepted or the old image restored.
inline bool rp2040SettledSince(const State& state, uint32_t since_ms,
                               uint32_t now_ms) {
  return rp2040StatusFresh(state, now_ms) &&
      static_cast<int32_t>(state.last_heartbeat_ms - since_ms) > 0 &&
      (state.last_flags & ESP32_SPI_HEARTBEAT_BRIDGE_FRESH) != 0 &&
      (state.last_flags & (ESP32_SPI_HEARTBEAT_RP2040_UPDATING |
                           ESP32_SPI_HEARTBEAT_RP2040_TRIAL)) == 0;
}

// D2-08 interlock: an ESP32 upload or apply must wait while the RP2040 is
// installing. `complete_known` marks that this ESP32 served an RP2040 image
// to COMPLETE at `completed_at_ms`.
inline bool rp2040LeaseFrom(const State& state, uint32_t since_ms,
                            uint32_t now_ms) {
  return static_cast<uint32_t>(now_ms - since_ms) < kRp2040InstallLeaseMs &&
      !rp2040SettledSince(state, since_ms, now_ms);
}

// A heartbeat RP2040 that has stopped polling the bridge may be installing
// over USB CDC or BOOTSEL (exclusive maintenance skips the SPI poll, so its
// UPDATING bit never reaches the wire). Hold the lease until it speaks again
// or the lease time runs out.
inline bool rp2040Quiet(const State& state, uint32_t now_ms) {
  const uint32_t quiet = now_ms - state.last_heartbeat_ms;
  return state.heartbeat_seen && quiet > kRp2040StatusMaxAgeMs &&
      quiet < kRp2040InstallLeaseMs;
}

inline bool rp2040InstallLeaseActive(const State& state, bool complete_known,
                                     uint32_t completed_at_ms,
                                     uint32_t now_ms) {
  if (rp2040Busy(state, now_ms) || rp2040Quiet(state, now_ms)) return true;
  if (complete_known && rp2040LeaseFrom(state, completed_at_ms, now_ms)) {
    return true;
  }
  return state.busy_seen && rp2040LeaseFrom(state, state.last_busy_ms, now_ms);
}

// Trailer byte 0 for the next transmission. The extended form goes only to
// a peer whose last packet was a heartbeat, so older RP2040s keep seeing the
// 0xA5 capability magic.
inline uint8_t trailerMagic(const State& state, uint32_t now_ms,
                            uint8_t update_status) {
  if (!state.last_rx_heartbeat) return ESP32_SPI_WIRE_TRAILER_MAGIC;
  uint8_t status = static_cast<uint8_t>(
      update_status & (ESP32_SPI_WIRE_EXT_ROLLBACK_NOTICE |
                       ESP32_SPI_WIRE_EXT_UPDATE_TRIAL));
  if (linkProven(state, now_ms)) status |= ESP32_SPI_WIRE_EXT_LINK_PROVEN;
  return esp32SpiWireTrailerExtMagic(status);
}

inline bool signerHoldRequested(const Esp32SpiControlPacket& control,
                                bool control_valid) {
  return control_valid && esp32SpiControlIsHeartbeat(control) &&
      (control.flags & ESP32_SPI_HEARTBEAT_SIGNER_HOLD) != 0;
}

}  // namespace adapt_link

// Implemented by the SPI bridge (bluedroid/main/sketch.cpp) for the portal.
bool adaptLinkRp2040TrialActive();
bool adaptLinkRp2040SettledSince(uint32_t since_ms);
bool adaptLinkRp2040InstallLeaseActive(bool complete_known,
                                       uint32_t completed_at_ms);
