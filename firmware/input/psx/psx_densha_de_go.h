#pragma once

#include <stdint.h>

namespace psx_densha {

// Taito PlayStation Densha de Go! controllers (SLPH-00051 two-handle and
// TCPP-20001 one-handle) answer as a standard digital pad (0x41) with D-pad
// Up and Down permanently asserted together.
constexpr uint16_t kSignatureUpBit = 0x0010u;    // PSB_PAD_UP
constexpr uint16_t kSignatureDownBit = 0x0040u;  // PSB_PAD_DOWN
constexpr uint16_t kSignatureMask = kSignatureUpBit | kSignatureDownBit;

// Power handle 3-bit code: Triangle (P1), D-pad Left (P2), D-pad Right (P3).
constexpr uint16_t kPower1Bit = 0x1000u;  // PSB_TRIANGLE
constexpr uint16_t kPower2Bit = 0x0080u;  // PSB_PAD_LEFT
constexpr uint16_t kPower3Bit = 0x0020u;  // PSB_PAD_RIGHT

// Brake handle 4-bit code: L1 (B1), L2 (B2), R1 (B3), R2 (B4).
constexpr uint16_t kBrake1Bit = 0x0400u;  // PSB_L1
constexpr uint16_t kBrake2Bit = 0x0100u;  // PSB_L2
constexpr uint16_t kBrake3Bit = 0x0800u;  // PSB_R1
constexpr uint16_t kBrake4Bit = 0x0200u;  // PSB_R2

constexpr uint8_t kConfirmPolls = 4;
constexpr uint8_t kMaxPowerNotch = 5;    // N=0, P1..P5 = 1..5
constexpr uint8_t kMaxBrakeNotch = 14;   // Released=0, B1..B8=1..8, U1..U5=9..13, Emergency=14
constexpr uint32_t kMinPollIntervalUs = 16000u;  // TCPP-20001 requires ~60 Hz pacing

struct State {
  uint8_t confirmPolls = 0;
  uint8_t powerNotch = 0;
  uint8_t brakeNotch = 0;
  bool latched = false;

  void reset() { *this = State{}; }
};

inline bool signatureHeld(uint16_t buttonWord) {
  return (buttonWord & kSignatureMask) == kSignatureMask;
}

// Updates per-port detection from a fresh Digital (0x41) read. Requires Up+Down
// to have been held in every reply since connection (`dpadHeldSinceConnect`),
// distinguishing train controllers from DDR pads and Konami Pop'n/GuitarFreaks.
// Clears immediately if Up or Down ever releases.
inline bool updateDetection(State& state,
                            bool isDigitalProtocol,
                            bool explicitDancePad,
                            uint8_t dpadHeldSinceConnect,
                            uint16_t buttonWord) {
  if (!isDigitalProtocol || explicitDancePad || !signatureHeld(buttonWord) ||
      (dpadHeldSinceConnect & kSignatureMask) != kSignatureMask) {
    state.latched = false;
    state.confirmPolls = 0;
    return false;
  }
  if (!state.latched) {
    if (state.confirmPolls < kConfirmPolls) {
      ++state.confirmPolls;
    }
    if (state.confirmPolls >= kConfirmPolls) {
      state.latched = true;
    }
  }
  return state.latched;
}

// Decodes the 3-bit power handle (P1=bit2, P2=bit1, P3=bit0). Inter-detent
// wiper transitions (0b000 or 0b111) retain `previousNotch`.
inline uint8_t decodePowerNotch(uint16_t buttonWord, uint8_t previousNotch) {
  const uint8_t code =
      ((buttonWord & kPower1Bit) ? 0x04u : 0u) |
      ((buttonWord & kPower2Bit) ? 0x02u : 0u) |
      ((buttonWord & kPower3Bit) ? 0x01u : 0u);
  switch (code) {
    case 0b011: return 0;  // N
    case 0b101: return 1;  // P1
    case 0b001: return 2;  // P2
    case 0b110: return 3;  // P3
    case 0b010: return 4;  // P4
    case 0b100: return 5;  // P5
    default:    return previousNotch <= kMaxPowerNotch ? previousNotch : 0;
  }
}

// Decodes the 4-bit brake handle (B1=bit3, B2=bit2, B3=bit1, B4=bit0).
// Wiper transition (0b1111) retains `previousNotch`.
inline uint8_t decodeBrakeNotch(uint16_t buttonWord, uint8_t previousNotch) {
  const uint8_t code =
      ((buttonWord & kBrake1Bit) ? 0x08u : 0u) |
      ((buttonWord & kBrake2Bit) ? 0x04u : 0u) |
      ((buttonWord & kBrake3Bit) ? 0x02u : 0u) |
      ((buttonWord & kBrake4Bit) ? 0x01u : 0u);
  switch (code) {
    case 0b0111: return 0;   // Released
    case 0b1011: return 1;   // B1
    case 0b0011: return 2;   // B2
    case 0b1101: return 3;   // B3
    case 0b0101: return 4;   // B4
    case 0b1001: return 5;   // B5
    case 0b0001: return 6;   // B6
    case 0b1110: return 7;   // B7
    case 0b0110: return 8;   // B8
    case 0b1010: return 9;   // Unmarked 1
    case 0b0010: return 10;  // Unmarked 2
    case 0b1100: return 11;  // Unmarked 3
    case 0b0100: return 12;  // Unmarked 4
    case 0b1000: return 13;  // Unmarked 5
    case 0b0000: return 14;  // Emergency
    default:     return previousNotch <= kMaxBrakeNotch ? previousNotch : 0;
  }
}

// PSX frames use signed 8-bit stick precision even though the fields are
// stored in int16_t. A 16-bit scale clips every engaged notch to full travel.
inline int16_t notchToPositiveAxis8(uint8_t notch, uint8_t maxNotch) {
  if (maxNotch == 0 || notch == 0) return 0;
  if (notch >= maxNotch) return 127;
  return static_cast<int16_t>((notch * 127u + maxNotch / 2u) / maxNotch);
}

inline void updateAxes(State& state, uint16_t buttonWord, int16_t& outRx, int16_t& outRy) {
  state.powerNotch = decodePowerNotch(buttonWord, state.powerNotch);
  state.brakeNotch = decodeBrakeNotch(buttonWord, state.brakeNotch);
  outRx = notchToPositiveAxis8(state.powerNotch, kMaxPowerNotch);
  outRy = notchToPositiveAxis8(state.brakeNotch, kMaxBrakeNotch);
}

}  // namespace psx_densha
