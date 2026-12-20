#pragma once

#include <stdint.h>

// Sega Master System Paddle Control support (experimental, issue #2).
//
// Two hardware variants exist on the DB9 SMS port:
// 1. HPD-200 (Japanese SMS Paddle):
//    - Internal ~8 kHz oscillator toggles DB9 pin 9 (TR).
//    - TR low  -> DB9 pins 1..4 (Up..Right = D0..D3, line high = 1) hold low nibble (bits 0..3).
//    - TR high -> DB9 pins 1..4 hold high nibble (bits 4..7).
//    - Read order: low nibble, then high nibble -> 8-bit position (0..255).
//    - DB9 pin 6 (TL) is the paddle button (active low).
//    - Host does not drive TH (pin 7).
//
// 2. Export SMS Paddle (raphnet protocol):
//    - Host selects nibble via DB9 pin 7 (TH).
//    - Conversion occurs on the TH falling edge (HIGH -> LOW):
//      TH low  -> low nibble on pins 1..4, TR (pin 9) mirrors TH low.
//      TH high -> high nibble on pins 1..4, TR (pin 9) mirrors TH high.
//    - DB9 pin 6 (TL) is the paddle button (active low).
//
// Both protocols are host-tested against synthetic wire models; hardware
// timing margins and direction polarity remain experimental until bench-verified.

namespace sms_paddle {

enum class Kind : uint8_t {
  None = 0,
  Hpd200 = 1,
  Export = 2,
};

// Polling step used inside bounded pin-edge waits (us).
constexpr uint8_t kPollStepUs = 2;
// Brief settle wait after an observed TR edge before sampling pins 1..4 (us).
constexpr uint8_t kNibbleSettleUs = 10;

// HPD-200 (~8 kHz, ~62.5 us nominal half-period).
// Accept 2.5 kHz .. 33 kHz (15..200 us half-period) across 4 consecutive edges.
constexpr uint32_t kHpdFirstEdgeTimeoutUs = 160;
constexpr uint32_t kHpdEdgeTimeoutUs = 220;
constexpr uint32_t kHpdMinHalfUs = 15;
constexpr uint32_t kHpdMaxHalfUs = 200;
constexpr uint8_t kHpdDetectEdges = 4;

// Export paddle handshake timeout waiting for TR to mirror TH (us).
constexpr uint32_t kExportHandshakeTimeoutUs = 120;
// Wait used on the recovery TH cycle when a non-Export device (such as a
// Sports Pad) was touched during probing so its phase returns cleanly to 0.
constexpr uint8_t kExportRecoveryWaitUs = 40;

// Shared TH quiet guard so Sports Pad and Export Paddle probes never combine
// into > 2 TH-low pulses within a Genesis 6-button pad's 2.1 ms window.
constexpr uint32_t kThGuardUs = 4000;

// Active read interval (250 Hz, > 2.1 ms Genesis reset window).
constexpr uint32_t kPacketIntervalUs = 4000;
// Idle probe interval; initially staggered halfway between Sports Pad probes.
constexpr uint32_t kProbeIntervalUs = 250000;
constexpr uint32_t kInitialProbeDelayUs = 125000;

// Consecutive valid protocol reads needed to activate a paddle (~12 ms).
constexpr uint8_t kConfirmPackets = 3;
// Consecutive failed reads before returning an active port to plain SMS (~0.25 s).
constexpr uint8_t kLeavePackets = 64;
// Consecutive matching TL samples required to commit a button state change (~8 ms).
constexpr uint8_t kButtonDebounceSamples = 2;

inline uint8_t combineNibbles(uint8_t lowNibble, uint8_t highNibble) {
  return static_cast<uint8_t>(((highNibble & 0x0F) << 4) | (lowNibble & 0x0F));
}

inline int16_t positionToAxis16(uint8_t pos) {
  return static_cast<int16_t>((static_cast<int32_t>(pos) * 256) - 32768);
}

inline bool isHpdHalfPeriodValid(uint32_t halfUs) {
  return halfUs >= kHpdMinHalfUs && halfUs <= kHpdMaxHalfUs;
}

// A Genesis 3- or 6-button pad with Start held (and C released) pulls TR low
// when TH is low and leaves TR high when TH is high, while holding Left+Right
// low (bits 2..3 == 0) and echoing Up/Down on TH low. Reject those 3 idle/dir
// pairs during initial Export Paddle identification; once active, all 256
// positions are accepted.
inline bool isGenesisStartLikePair(uint8_t lowNibble, uint8_t highNibble) {
  const uint8_t lo = lowNibble & 0x0F;
  const uint8_t hi = highNibble & 0x0F;
  return (lo & 0x0C) == 0 && lo == (hi & 0x03) && lo != 0;
}

}  // namespace sms_paddle

struct SmsPaddlePort {
  uint32_t dueUs = 0;
  sms_paddle::Kind kind = sms_paddle::Kind::None;
  sms_paddle::Kind candidate = sms_paddle::Kind::None;
  uint8_t confirm = 0;
  uint8_t leave = 0;
  uint8_t position = 128;
  bool buttonRaw = false;
  bool buttonPressed = false;
  uint8_t buttonStable = 0;

  bool active() const { return kind != sms_paddle::Kind::None; }
};

namespace sms_paddle {

inline bool updateDebouncedButton(SmsPaddlePort& port, bool rawPressed) {
  if (rawPressed == port.buttonRaw) {
    if (port.buttonStable < kButtonDebounceSamples) {
      ++port.buttonStable;
    }
    if (port.buttonStable >= kButtonDebounceSamples) {
      port.buttonPressed = rawPressed;
    }
  } else {
    port.buttonRaw = rawPressed;
    port.buttonStable = 1;
    if (kButtonDebounceSamples <= 1) {
      port.buttonPressed = rawPressed;
    }
  }
  return port.buttonPressed;
}

}  // namespace sms_paddle
