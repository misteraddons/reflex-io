#include "Input_Sms.h"

#include <cstring>

#include "../shared/input_button_bits.h"
#include "../../core/classic_mouse_motion.h"
#include "../../core/classic_mouse_source.h"
#include "../../core/controller_settings_state.h"
#include "../../core/rotary_runtime_policy.h"
#include "../../output/output_runtime_state.h"

#if defined(ARDUINO_ARCH_RP2040) && !defined(ARDUINO_ARCH_MBED)
#include "hardware/gpio.h"
#endif

namespace {

__force_inline uint8_t __not_in_flash_func(readSmsPin)(uint8_t pin) {
#if defined(ARDUINO_ARCH_RP2040) && !defined(ARDUINO_ARCH_MBED)
  return gpio_get(pin) ? HIGH : LOW;
#else
  return digitalRead(pin);
#endif
}

// Up..Right as a Sports Pad nibble, D0..D3, line high = 1.
inline uint8_t readSmsLines(const input_sms_config_t& pins) {
  return static_cast<uint8_t>(readSmsPin(pins.up) | (readSmsPin(pins.down) << 1) |
                              (readSmsPin(pins.left) << 2) | (readSmsPin(pins.right) << 3));
}

// TH idles as an input with its pull-up. Set the latch before enabling the
// driver: pinMode(OUTPUT) clears it, which would pulse TH low.
void driveSmsTh(uint8_t pin, bool high) {
#if defined(ARDUINO_ARCH_RP2040) && !defined(ARDUINO_ARCH_MBED)
  gpio_put(pin, high);
  gpio_set_dir(pin, GPIO_OUT);
#else
  pinMode(pin, OUTPUT);
  digitalWrite(pin, high ? HIGH : LOW);
#endif
}

void releaseSmsTh(uint8_t pin) {
#if defined(ARDUINO_ARCH_RP2040) && !defined(ARDUINO_ARCH_MBED)
  gpio_set_dir(pin, GPIO_IN);
#else
  pinMode(pin, INPUT_PULLUP);
#endif
}

// One packet: TH low, X high; TH high, X low; TH low, Y high; TH high, Y low.
// TH is left driven high.
uint16_t readSmsSportsPadPacket(const input_sms_config_t& pins) {
  uint16_t packet = 0;
  for (uint8_t phase = 0; phase < 4; ++phase) {
    driveSmsTh(pins.th, (phase & 1) != 0);
    delayMicroseconds(phase == 0 ? sms_sports_pad::kFirstNibbleWaitUs
                                 : sms_sports_pad::kNibbleWaitUs);
    packet = static_cast<uint16_t>((packet << 4) | readSmsLines(pins));
  }
  return packet;
}

// One MSX mouse packet, see msx_mouse_reader.h. The strobe idles low, which is
// also a pad's ground on this pin.
uint16_t readMsxMousePacket(const input_sms_config_t& pins) {
  uint16_t packet = 0;
  for (uint8_t phase = 0; phase < 4; ++phase) {
    driveSmsTh(pins.tr, (phase & 1) == 0);
    delayMicroseconds(phase == 0 ? msx_mouse::kFirstNibbleWaitUs : msx_mouse::kNibbleWaitUs);
    packet = static_cast<uint16_t>((packet << 4) | readSmsLines(pins));
  }
  return packet;
}

bool waitForSmsPinLevel(uint8_t pin, uint8_t targetLevel, uint32_t timeoutUs) {
  const uint32_t startUs = micros();
  while (readSmsPin(pin) != targetLevel) {
    if (static_cast<uint32_t>(micros() - startUs) >= timeoutUs) return false;
    delayMicroseconds(sms_paddle::kPollStepUs);
  }
  return true;
}

// Detect and sample an HPD-200 Japanese SMS Paddle via its ~8 kHz TR clock.
// Does not drive TH. Requires kHpdDetectEdges consecutive valid half-periods
// and returns a strictly consecutive (TR low -> TR high) nibble pair.
bool probeSmsHpd200Paddle(const input_sms_config_t& pins, uint8_t& outPos) {
  uint8_t level = readSmsPin(pins.tr);
  const uint32_t firstStart = micros();
  while (readSmsPin(pins.tr) == level) {
    if (static_cast<uint32_t>(micros() - firstStart) >= sms_paddle::kHpdFirstEdgeTimeoutUs) {
      return false;
    }
    delayMicroseconds(sms_paddle::kPollStepUs);
  }
  level = (level == LOW) ? HIGH : LOW;
  uint32_t lastEdgeUs = micros();
  uint8_t lowNibble = 0;
  bool haveLow = false;
  bool havePair = false;
  uint8_t pairPos = 0;

  for (uint8_t edge = 0; edge < sms_paddle::kHpdDetectEdges; ++edge) {
    delayMicroseconds(sms_paddle::kNibbleSettleUs);
    const uint8_t sampled = readSmsLines(pins);
    if (level == LOW) {
      lowNibble = sampled;
      haveLow = true;
    } else if (haveLow) {
      pairPos = sms_paddle::combineNibbles(lowNibble, sampled);
      havePair = true;
    }
    while (readSmsPin(pins.tr) == level) {
      if (static_cast<uint32_t>(micros() - lastEdgeUs) >= sms_paddle::kHpdEdgeTimeoutUs) {
        return false;
      }
      delayMicroseconds(sms_paddle::kPollStepUs);
    }
    const uint32_t nowUs = micros();
    const uint32_t halfUs = nowUs - lastEdgeUs;
    if (!sms_paddle::isHpdHalfPeriodValid(halfUs)) return false;
    lastEdgeUs = nowUs;
    level = (level == LOW) ? HIGH : LOW;
  }
  if (!havePair && level == HIGH && haveLow) {
    delayMicroseconds(sms_paddle::kNibbleSettleUs);
    pairPos = sms_paddle::combineNibbles(lowNibble, readSmsLines(pins));
    havePair = true;
  }
  if (!havePair) return false;
  outPos = pairPos;
  return true;
}

// Sample an already-identified HPD-200 paddle on a falling->rising TR cycle.
bool readSmsHpd200Paddle(const input_sms_config_t& pins, uint8_t& outPos) {
  if (!waitForSmsPinLevel(pins.tr, HIGH, sms_paddle::kHpdEdgeTimeoutUs)) return false;
  if (!waitForSmsPinLevel(pins.tr, LOW, sms_paddle::kHpdEdgeTimeoutUs)) return false;
  const uint32_t lowEdgeUs = micros();
  delayMicroseconds(sms_paddle::kNibbleSettleUs);
  const uint8_t lowNibble = readSmsLines(pins);
  if (!waitForSmsPinLevel(pins.tr, HIGH, sms_paddle::kHpdEdgeTimeoutUs)) return false;
  const uint32_t halfUs = micros() - lowEdgeUs;
  if (!sms_paddle::isHpdHalfPeriodValid(halfUs)) return false;
  delayMicroseconds(sms_paddle::kNibbleSettleUs);
  const uint8_t highNibble = readSmsLines(pins);
  outPos = sms_paddle::combineNibbles(lowNibble, highNibble);
  return true;
}

// Probe or sample an Export SMS Paddle: TH falling edge triggers conversion
// and presents the low nibble with TR mirroring TH low; TH rising edge
// presents the high nibble with TR mirroring TH high.
// On failure, completes a second TH low->high pair so any attached Sports Pad
// returns cleanly to phase 0 without a mid-packet timeout.
bool readSmsExportPaddle(const input_sms_config_t& pins, bool active,
                         uint8_t& outLow, uint8_t& outHigh,
                         uint16_t& outRecoveryPacket, bool& outDidRecovery,
                         bool& outDroveTh) {
  outDidRecovery = false;
  outRecoveryPacket = 0;
  outDroveTh = false;

  if (!active) {
    if (readSmsPin(pins.tr) != HIGH) return false;
  } else {
    if (!waitForSmsPinLevel(pins.tr, HIGH, sms_paddle::kExportHandshakeTimeoutUs)) return false;
  }

  outDroveTh = true;
  driveSmsTh(pins.th, false);
  const bool trWentLow = waitForSmsPinLevel(pins.tr, LOW, sms_paddle::kExportHandshakeTimeoutUs);
  if (trWentLow) {
    delayMicroseconds(sms_paddle::kNibbleSettleUs);
    const uint8_t lowNibble = readSmsLines(pins);
    driveSmsTh(pins.th, true);
    const bool trWentHigh = waitForSmsPinLevel(pins.tr, HIGH, sms_paddle::kExportHandshakeTimeoutUs);
    if (trWentHigh) {
      delayMicroseconds(sms_paddle::kNibbleSettleUs);
      outLow = lowNibble;
      outHigh = readSmsLines(pins);
      if (!active) releaseSmsTh(pins.th);
      return true;
    }
    const uint8_t n1 = readSmsLines(pins);
    driveSmsTh(pins.th, false);
    delayMicroseconds(sms_paddle::kExportRecoveryWaitUs);
    const uint8_t n2 = readSmsLines(pins);
    driveSmsTh(pins.th, true);
    delayMicroseconds(sms_paddle::kExportRecoveryWaitUs);
    const uint8_t n3 = readSmsLines(pins);
    if (!active) releaseSmsTh(pins.th);
    outRecoveryPacket = static_cast<uint16_t>((lowNibble << 12) | (n1 << 8) | (n2 << 4) | n3);
    outDidRecovery = true;
    return false;
  }

  const uint8_t n0 = readSmsLines(pins);
  driveSmsTh(pins.th, true);
  delayMicroseconds(sms_paddle::kExportRecoveryWaitUs);
  const uint8_t n1 = readSmsLines(pins);
  driveSmsTh(pins.th, false);
  delayMicroseconds(sms_paddle::kExportRecoveryWaitUs);
  const uint8_t n2 = readSmsLines(pins);
  driveSmsTh(pins.th, true);
  delayMicroseconds(sms_paddle::kExportRecoveryWaitUs);
  const uint8_t n3 = readSmsLines(pins);
  if (!active) releaseSmsTh(pins.th);
  outRecoveryPacket = static_cast<uint16_t>((n0 << 12) | (n1 << 8) | (n2 << 4) | n3);
  outDidRecovery = true;
  return false;
}

}  // namespace

void __not_in_flash_func(RZInputSms::stageWebhidRawData)(uint8_t state, uint8_t select, uint8_t runCombo,
                                                         uint8_t port, uint8_t currentDrivingState,
                                                         int8_t drivingDelta) {
  pendingWebhidRaw[0] = isJPC ? 2 : (drivingActive[port] ? 3 : 1);
  pendingWebhidRaw[1] = state;
  pendingWebhidRaw[2] = select;
  pendingWebhidRaw[3] = runCombo;
  pendingWebhidRaw[4] = port;
  pendingWebhidRaw[5] = currentDrivingState;
  pendingWebhidRaw[6] = (uint8_t)drivingDelta;
  pendingWebhidRaw[7] = (uint8_t)drivingPosition[port];
  pendingWebhidRawDirty = true;
}

void RZInputSms::flushPendingWebhidRawData() {
  if (!pendingWebhidRawDirty) {
    return;
  }
  uint8_t raw[16] = {0};
  memcpy(raw, pendingWebhidRaw, sizeof(pendingWebhidRaw));
  webhid_store_raw_data(raw, 16);
  pendingWebhidRawDirty = false;
}

bool __not_in_flash_func(RZInputSms::poll)() {
  beginPollCycle();
  const outputMode_t output = get_effective_output_mode();
  const bool paddleOutput = output == OUTPUT_MISTER_PADDLE;
  const RotaryTuning tuning = currentRotaryTuning(RotaryInputKind::Driving);
  const bool canonicalProfile = rotaryProfileConfigured(rotary_profile);
  if (paddleOutput != paddleOutputActive) {
    for (auto& divider : paddleDivider) divider.reset();
    paddleOutputActive = paddleOutput;
  }

  for (uint8_t port = 0; port < input_ports && port < MAX_USB_OUT; ++port) {
    if (!physical_port_enabled(port)) continue;
    const input_sms_config_t& pins = input_sms_config[port];

    if (!isJPC) {
      const uint32_t nowUs = micros();
      if (!sportsPad[port].active &&
          static_cast<int32_t>(nowUs - smsPaddle[port].dueUs) >= 0) {
        serviceSmsPaddle(port, nowUs);
      }
      if (smsPaddle[port].active()) {
        drivingStep[port] = 0;
        continue;
      }
      const uint32_t afterPaddleUs = micros();
      if (static_cast<int32_t>(afterPaddleUs - sportsPad[port].dueUs) >= 0) {
        serviceSportsPad(port, afterPaddleUs);
      }
      if (sportsPad[port].active) {
        drivingStep[port] = 0;
        continue;
      }
    } else if (msxMouseHoldsPort(port, readSmsLines(pins))) {
      continue;
    }

    uint8_t up    = readSmsPin(pins.up);
    uint8_t down  = readSmsPin(pins.down);
    uint8_t left  = readSmsPin(pins.left);
    uint8_t right = readSmsPin(pins.right);
    uint8_t btn1  = readSmsPin(pins.tl);
    uint8_t btn2  = HIGH;
    if (isJPC) {
      btn2 = readSmsPin(pins.th);
    } else {
      btn2 = readSmsPin(pins.tr);
    }

    // A Sports Pad holds a packet's last nibble until the next TH edge: all
    // four lines low at rest, which no pad or Driving controller can show, or
    // whatever the last probe left. Neither is a press or a Driving step.
    bool sportsPadResidue = false;
    if (!isJPC) {
      const uint8_t lines = static_cast<uint8_t>(up | (down << 1) | (left << 2) | (right << 3));
      if (lines != sportsPad[port].tail) sportsPad[port].tail = sms_sports_pad::kNoTail;
      sportsPadResidue = sportsPad[port].tail != sms_sports_pad::kNoTail;
      if (lines == 0) up = down = left = right = HIGH;
    }

    uint8_t currentDrivingState = ((up == HIGH) ? 1 : 0) << 1 | ((down == HIGH) ? 1 : 0);
    int8_t drivingDelta = 0;
    bool drivingActivatedThisPoll = false;
    controller_state_t& frame = inputFrame(port);
    if (!isJPC && !drivingActive[port] && !sportsPadResidue && up == LOW && down == LOW) {
      drivingActive[port] = true;
      drivingActivatedThisPoll = true;
      frame.HAS_ANALOG_STICK_MAIN = 1;
      frame.sticks_precision_bits = ANALOG_STICK_PRECISION_16;
      setInputFrameTypeName(frame, "Driving");
    }
    if (!isJPC && currentDrivingState != lastDrivingState[port]) {
      uint8_t drivingTableIndex = (lastDrivingState[port] << 2) | currentDrivingState;
      drivingDelta = drivingQuadTable[drivingTableIndex];

      if (!drivingActive[port] && !sportsPadResidue &&
          (currentDrivingState == 0 || lastDrivingState[port] == 0) &&
          drivingDelta != 0) {
        drivingActive[port] = true;
        drivingActivatedThisPoll = true;
        frame.HAS_ANALOG_STICK_MAIN = 1;
        frame.sticks_precision_bits = ANALOG_STICK_PRECISION_16;
        setInputFrameTypeName(frame, "Driving");
      }

      if (drivingActive[port] && drivingDelta != 0) {
        const int32_t scaled = static_cast<int32_t>(drivingDelta) * 8 *
                               rotaryGainNumerator(tuning.gain);
        const bool wrap = canonicalProfile ? driving_wrap :
                          (paddleOutput ? driving_wrap : false);
        drivingPosition[port] = advanceDrivingPaddle(drivingPosition[port],
            static_cast<int16_t>(scaled), paddleDivider[port],
            rotaryGainDenominator(tuning.gain), wrap);
      }
    }
    lastDrivingState[port] = currentDrivingState;
    drivingStep[port] = drivingDelta;

    uint8_t state = (HIGH << 6) | (btn2 << 5) | (btn1 << 4) | (right << 3) | (left << 2) | (down << 1) | up;

    uint8_t select = 0, runCombo = 0;
    if (isJPC) {
      if ((state & 0x03) == 0x00) select = 1;
      if ((state & 0x0C) == 0x00) runCombo = 1;
    }

    if (state != lastState[port] || drivingActivatedThisPoll) {
      lastState[port] = state;

      if (!drivingActive[port]) {
        uint32_t buttons = 0;
        buttons |= (up == LOW) ? INPUT_PAD_U : 0;
        buttons |= (down == LOW) ? INPUT_PAD_D : 0;
        buttons |= (left == LOW) ? INPUT_PAD_L : 0;
        buttons |= (right == LOW) ? INPUT_PAD_R : 0;

        if (isJPC) {
          buttons |= (btn2 == LOW) ? INPUT_A : 0;
          buttons |= (btn1 == LOW) ? INPUT_B : 0;
          if (select) {
            buttons = (buttons & ~(INPUT_PAD_U | INPUT_PAD_D)) | INPUT_SELECT;
          }
          if (runCombo) {
            buttons = (buttons & ~(INPUT_PAD_L | INPUT_PAD_R)) | INPUT_START;
          }
        } else {
          buttons |= (btn1 == LOW) ? INPUT_A : 0;
          buttons |= (btn2 == LOW) ? INPUT_B : 0;
        }

        frame.digital_buttons = buttons;
      } else {
        resetState(port);

        frame.PAD_U = (up == LOW) ? 1 : 0;
        frame.PAD_D = (down == LOW) ? 1 : 0;
        frame.PAD_L = (left == LOW) ? 1 : 0;
        frame.PAD_R = (right == LOW) ? 1 : 0;
      }

      if (drivingActive[port]) {
        frame.A = (btn1 == LOW) ? 1 : 0;
        frame.B = (btn2 == LOW) ? 1 : 0;

        int16_t axisValue = ((int32_t)drivingPosition[port] * 256) - 32768;
        frame.HAS_ANALOG_STICK_MAIN = 1;
        frame.sticks_precision_bits = ANALOG_STICK_PRECISION_16;
        frame.LX = axisValue;
        frame.LY = 0;
        frame.RX = 0;
        frame.RY = 0;
        frame.paddle = (uint8_t)drivingPosition[port];
        frame.PAD_U = 0;
        frame.PAD_D = 0;
        setInputFrameTypeName(frame, "Driving");
      }

      latchPassiveInputFrameConnection(frame);
      // Turning sets no button bits, and only a real encoder step activates this.
      if (drivingActive[port]) setInputFrameConnected(frame, true);
      setUpdated(port);

      if (port == 0) {
        stageWebhidRawData(state, select, runCombo, port, currentDrivingState, drivingDelta);
      }
    }
  }

  queueDrivingMotion(output, tuning.gain, tuning.reverse);
  return endPollCycle();
}

// Runs from flash: the RAM-resident poll above only records each port's step.
void __attribute__((noinline)) RZInputSms::queueDrivingMotion(outputMode_t output,
                                                              uint8_t gain, bool reverse) {
  for (uint8_t port = 0; port < input_ports && port < MAX_USB_OUT; ++port) {
    if (!physical_port_enabled(port)) continue;
    drivingMotion[port].sample(port, drivingStep[port], drivingActive[port], output,
                               gain, reverse);
  }
}

// Runs from flash when a port's next SMS Paddle probe or read is due.
// Detects HPD-200 (~8 kHz TR clock) first without driving TH, then Export
// SMS Paddle (TH -> TR mirror handshake). Once active, samples at 250 Hz,
// debounces TL onto button A, and maps the 8-bit position to LX and paddle.
void __attribute__((noinline)) RZInputSms::serviceSmsPaddle(uint8_t port, uint32_t nowUs) {
  using namespace sms_paddle;
  if (port >= input_ports || port >= MAX_USB_OUT || !physical_port_enabled(port)) return;
  if (sportsPad[port].active) return;

  SmsPaddlePort& paddle = smsPaddle[port];
  const input_sms_config_t& pins = input_sms_config[port];
  controller_state_t& frame = inputFrame(port);

  if (!paddle.active()) {
    if (sportsPad[port].confirm > 0) {
      paddle.dueUs = nowUs + kThGuardUs;
      return;
    }

    sms_paddle::Kind detected = sms_paddle::Kind::None;
    uint8_t sampledPos = 128;

    if (probeSmsHpd200Paddle(pins, sampledPos)) {
      detected = sms_paddle::Kind::Hpd200;
    } else if (static_cast<uint32_t>(micros() - lastThDriveUs[port]) >= kThGuardUs) {
      uint8_t lo = 0;
      uint8_t hi = 0;
      uint16_t recoveryPacket = 0;
      bool didRecovery = false;
      bool droveTh = false;
      const bool ok = readSmsExportPaddle(pins, false, lo, hi, recoveryPacket, didRecovery, droveTh);
      if (droveTh) lastThDriveUs[port] = micros();
      if (didRecovery) {
        sportsPad[port].tail = sms_sports_pad::padLikePacket(recoveryPacket)
                                   ? sms_sports_pad::kNoTail
                                   : static_cast<uint8_t>(recoveryPacket & 0x0F);
      }
      if (ok && !isGenesisStartLikePair(lo, hi)) {
        detected = sms_paddle::Kind::Export;
        sampledPos = combineNibbles(lo, hi);
      }
    } else {
      paddle.dueUs = lastThDriveUs[port] + kThGuardUs;
      return;
    }

    if (detected == sms_paddle::Kind::None) {
      paddle.candidate = sms_paddle::Kind::None;
      paddle.confirm = 0;
      paddle.dueUs = micros() + kProbeIntervalUs;
      return;
    }

    if (paddle.candidate != detected) {
      paddle.candidate = detected;
      paddle.confirm = 1;
      paddle.dueUs = micros() + kPacketIntervalUs;
      return;
    }

    paddle.dueUs = micros() + kPacketIntervalUs;
    if (++paddle.confirm < kConfirmPackets) return;

    const bool rawBtn = (readSmsPin(pins.tl) == LOW);
    paddle = {};
    paddle.kind = detected;
    paddle.dueUs = micros() + kPacketIntervalUs;
    paddle.position = sampledPos;
    paddle.buttonRaw = rawBtn;
    paddle.buttonPressed = rawBtn;
    paddle.buttonStable = kButtonDebounceSamples;
    if (detected == sms_paddle::Kind::Export) {
      driveSmsTh(pins.th, true);
      lastThDriveUs[port] = micros();
    }

    drivingActive[port] = false;
    drivingStep[port] = 0;
    sportsPad[port].confirm = 0;
    sportsPad[port].tail = sms_sports_pad::kNoTail;
    resetState(port);
    frame.HAS_ANALOG_STICK_MAIN = 1;
    frame.sticks_precision_bits = ANALOG_STICK_PRECISION_16;
    frame.LX = positionToAxis16(sampledPos);
    frame.LY = 0;
    frame.RX = 0;
    frame.RY = 0;
    frame.paddle = sampledPos;
    frame.digital_buttons = rawBtn ? INPUT_A : 0;
    setInputFrameTypeName(frame, "SMS Paddle");
    setInputFrameConnected(frame, true);
    setUpdated(port);
    return;
  }

  uint8_t sampledPos = paddle.position;
  bool ok = false;
  if (paddle.kind == sms_paddle::Kind::Hpd200) {
    ok = readSmsHpd200Paddle(pins, sampledPos);
  } else {
    uint8_t lo = 0;
    uint8_t hi = 0;
    uint16_t recoveryPacket = 0;
    bool didRecovery = false;
    bool droveTh = false;
    ok = readSmsExportPaddle(pins, true, lo, hi, recoveryPacket, didRecovery, droveTh);
    if (droveTh) lastThDriveUs[port] = micros();
    if (ok) sampledPos = combineNibbles(lo, hi);
  }
  paddle.dueUs = micros() + kPacketIntervalUs;

  if (!ok) {
    if (++paddle.leave >= kLeavePackets) {
      const bool wasExport = (paddle.kind == sms_paddle::Kind::Export);
      paddle = {};
      paddle.dueUs = micros() + kProbeIntervalUs;
      if (wasExport) releaseSmsTh(pins.th);
      frame.HAS_ANALOG_STICK_MAIN = 0;
      frame.sticks_precision_bits = ANALOG_STICK_PRECISION_8;
      frame.LX = 0;
      frame.LY = 0;
      frame.RX = 0;
      frame.RY = 0;
      frame.paddle = 128;
      setInputFrameConnected(frame, false);
      setInputFrameTypeName(frame, "Atari/C64/SMS");
      lastState[port] = 0xFF;
      lastDrivingState[port] = static_cast<uint8_t>((readSmsPin(pins.up) << 1) | readSmsPin(pins.down));
      setUpdated(port);
    }
    return;
  }

  paddle.leave = 0;
  paddle.position = sampledPos;

  const bool pressed = updateDebouncedButton(paddle, readSmsPin(pins.tl) == LOW);
  const uint32_t buttons = pressed ? INPUT_A : 0;
  const int16_t axisX = positionToAxis16(sampledPos);

  bool changed = false;
  if (!frame.connected) {
    setInputFrameTypeName(frame, "SMS Paddle");
    setInputFrameConnected(frame, true);
    changed = true;
  }
  if (!frame.HAS_ANALOG_STICK_MAIN || frame.sticks_precision_bits != ANALOG_STICK_PRECISION_16) {
    frame.HAS_ANALOG_STICK_MAIN = 1;
    frame.sticks_precision_bits = ANALOG_STICK_PRECISION_16;
    changed = true;
  }
  if (frame.LX != axisX || frame.paddle != sampledPos || frame.digital_buttons != buttons) {
    frame.LX = axisX;
    frame.LY = 0;
    frame.RX = 0;
    frame.RY = 0;
    frame.paddle = sampledPos;
    frame.digital_buttons = buttons;
    changed = true;
  }
  if (changed) setUpdated(port);
}

// Runs from flash when a port's next Sports Pad packet is due. A port that
// reads idle, all four lines low or what the last probe left is probed at
// most every kProbeIntervalUs; consecutive all-zero packets identify a pad at
// rest. An identified port keeps TH high and is read every kPacketIntervalUs
// as a native mouse until a run of pad-like packets returns it to pad reading.
void __attribute__((noinline)) RZInputSms::serviceSportsPad(uint8_t port, uint32_t nowUs) {
  using namespace sms_sports_pad;
  if (port >= input_ports || port >= MAX_USB_OUT || !physical_port_enabled(port)) return;
  if (smsPaddle[port].active() || smsPaddle[port].confirm > 0) return;
  SmsSportsPadPort& sports = sportsPad[port];
  const input_sms_config_t& pins = input_sms_config[port];
  controller_state_t& frame = inputFrame(port);
  if (!sports.active) {
    if (static_cast<uint32_t>(nowUs - lastThDriveUs[port]) < sms_paddle::kThGuardUs) {
      sports.dueUs = lastThDriveUs[port] + sms_paddle::kThGuardUs;
      return;
    }
    const uint8_t lines = readSmsLines(pins);
    if (drivingActive[port] || (lines != 0x0F && lines != 0 && lines != sports.tail)) {
      sports.confirm = 0;
      sports.dueUs = nowUs + kProbeIntervalUs;
      return;
    }
    const uint16_t packet = readSmsSportsPadPacket(pins);
    releaseSmsTh(pins.th);
    lastThDriveUs[port] = micros();
    sports.tail = padLikePacket(packet) ? kNoTail : static_cast<uint8_t>(packet & 0x0F);
    if (packet != 0) {
      sports.confirm = 0;
      sports.dueUs = nowUs + kProbeIntervalUs;
      return;
    }
    sports.dueUs = nowUs + kPacketIntervalUs;
    if (++sports.confirm < kConfirmPackets) return;
    sports = {};
    sports.active = true;
    sports.dueUs = nowUs + kPacketIntervalUs;
    driveSmsTh(pins.th, true);
    resetClassicMouseMotion(port);
    resetState(port);
    frame.mouse_x = 0;
    frame.mouse_y = 0;
    setInputFrameTypeName(frame, "Sports Pad");
    setInputFrameConnected(frame, true);
    setClassicMouseInput(port, true);
    setUpdated(port);
    return;
  }

  const uint16_t packet = readSmsSportsPadPacket(pins);
  lastThDriveUs[port] = micros();
  sports.dueUs = lastThDriveUs[port] + kPacketIntervalUs;
  int16_t dx = 0;
  int16_t dy = 0;
  if (padLikePacket(packet)) {
    if (++sports.leave >= kLeavePackets) {
      // A pad, a Driving controller, a Genesis pad or an empty port.
      sports = {};
      sports.dueUs = nowUs + kProbeIntervalUs;
      releaseSmsTh(pins.th);
      resetClassicMouseMotion(port);
      setClassicMouseInput(port, false);
      setInputFrameConnected(frame, false);
      setInputFrameTypeName(frame, "Atari/C64/SMS");
      lastState[port] = 0xFF;
      lastDrivingState[port] = static_cast<uint8_t>((readSmsPin(pins.up) << 1) | readSmsPin(pins.down));
      setUpdated(port);
      return;
    }
    // Held until the run ends, so a swapped or unplugged port never moves
    // the pointer; a moving pad's rare equal nibbles still arrive.
    sports.deferX = classicMouseBoundedAdd(sports.deferX, usbDx(packet));
    sports.deferY = classicMouseBoundedAdd(sports.deferY, usbDy(packet));
  } else {
    dx = classicMouseBoundedAdd(sports.deferX, usbDx(packet));
    dy = classicMouseBoundedAdd(sports.deferY, usbDy(packet));
    sports.deferX = 0;
    sports.deferY = 0;
    sports.leave = 0;
  }
  if (dx != 0 || dy != 0) queueClassicMouseMotion(port, dx, dy);

  // Auto's frame clearing drops the identity; the pad is still here.
  if (!frame.connected) {
    setInputFrameTypeName(frame, "Sports Pad");
    setInputFrameConnected(frame, true);
    setUpdated(port);
  }
  setClassicMouseInput(port, true);
  const uint32_t buttons = (readSmsPin(pins.tl) == LOW ? INPUT_A : 0) |
                           (readSmsPin(pins.tr) == LOW ? INPUT_B : 0);
  const int8_t mouseX = classicMouseChunk(dx);
  const int8_t mouseY = classicMouseChunk(dy);
  if (dx != 0 || dy != 0 || frame.digital_buttons != buttons ||
      frame.mouse_x != mouseX || frame.mouse_y != mouseY) {
    frame.digital_buttons = buttons;
    frame.mouse_x = mouseX;
    frame.mouse_y = mouseY;
    setUpdated(port);
  }
}

// True while a Japanese PC port's lines are not a pad's: an identified mouse,
// one being identified, or what a moving mouse's last probe left. A port is
// probed until a pad's first press, and whenever all four lines go low. A pad
// in use is read on between those probes.
bool RZInputSms::msxMouseHoldsPort(uint8_t port, uint8_t lines) {
  MsxMousePort& mouse = msxMouse[port];
  const uint32_t nowUs = micros();
  const bool wentLow = lines == 0 && !mouse.allLow;
  const bool due = (wentLow && !mouse.active) || static_cast<int32_t>(nowUs - mouse.dueUs) >= 0;
  mouse.allLow = lines == 0;
  if (due) {
    serviceMsxMouse(port, nowUs);
    if (!mouse.active) mouse.allLow = readSmsLines(input_sms_config[port]) == 0;
  } else if (lines != mouse.tail) {
    mouse.tail = msx_mouse::kNoTail;
  }
  if (mouse.active) return true;
  if (inputFrame(port).connected) return due && lines == 0;
  return mouse.confirm != 0 || mouse.tail != msx_mouse::kNoTail;
}

// Runs from flash when a port's next packet is due. An identified mouse is
// left after a run of pad-like packets, whose motion is held back until then:
// a mouse moving equally on both axes sends the same nibbles as an empty port.
void __attribute__((noinline)) RZInputSms::serviceMsxMouse(uint8_t port, uint32_t nowUs) {
  using namespace msx_mouse;
  MsxMousePort& mouse = msxMouse[port];
  const input_sms_config_t& pins = input_sms_config[port];
  controller_state_t& frame = inputFrame(port);
  if (!mouse.active) {
    if (frame.connected && readSmsLines(pins) != 0) {
      mouse.confirm = 0;
      mouse.tail = kNoTail;
      mouse.dueUs = nowUs + kProbeIntervalUs;
      return;
    }
    const uint16_t packet = readMsxMousePacket(pins);
    const bool pad = padLikePacket(packet) || (packet & 0xF0F0) == 0xF0F0;
    mouse.tail = pad ? kNoTail : static_cast<uint8_t>(packet & 0x0F);
    mouse.dueUs = nowUs + (pad ? kProbeIntervalUs : kPacketIntervalUs);
    if (packet != 0) {
      mouse.confirm = 0;
      return;
    }
    if (++mouse.confirm < (frame.connected ? kConfirmPacketsInUse : kConfirmPackets)) return;
    mouse = {};
    mouse.active = true;
    mouse.dueUs = nowUs + kPacketIntervalUs;
    resetClassicMouseMotion(port);
    resetState(port);
    frame.HAS_BTN_SELECT = 0;
    frame.HAS_BTN_START = 0;
    setInputFrameTypeName(frame, "MSX Mouse");
    setInputFrameConnected(frame, true);
    setClassicMouseInput(port, true);
    setUpdated(port);
    return;
  }

  const uint16_t packet = readMsxMousePacket(pins);
  mouse.dueUs = nowUs + kPacketIntervalUs;
  int16_t dx = 0;
  int16_t dy = 0;
  if (padLikePacket(packet)) {
    if (++mouse.leave >= kLeavePackets) {
      mouse = {};
      mouse.dueUs = nowUs + kProbeIntervalUs;
      resetClassicMouseMotion(port);
      setClassicMouseInput(port, false);
      frame.HAS_BTN_SELECT = 1;
      frame.HAS_BTN_START = 1;
      setInputFrameConnected(frame, false);
      setInputFrameTypeName(frame, "JPN PC");
      lastState[port] = 0xFF;
      setUpdated(port);
      return;
    }
    mouse.deferX = classicMouseBoundedAdd(mouse.deferX, usbDx(packet));
    mouse.deferY = classicMouseBoundedAdd(mouse.deferY, usbDy(packet));
  } else {
    dx = classicMouseBoundedAdd(mouse.deferX, usbDx(packet));
    dy = classicMouseBoundedAdd(mouse.deferY, usbDy(packet));
    mouse.deferX = 0;
    mouse.deferY = 0;
    mouse.leave = 0;
  }
  if (dx != 0 || dy != 0) queueClassicMouseMotion(port, dx, dy);

  // Auto's frame clearing drops the identity; the mouse is still here.
  if (!frame.connected) {
    setInputFrameTypeName(frame, "MSX Mouse");
    setInputFrameConnected(frame, true);
    setUpdated(port);
  }
  setClassicMouseInput(port, true);
  const uint32_t buttons = (readSmsPin(pins.tl) == LOW ? INPUT_A : 0) |
                           (readSmsPin(pins.th) == LOW ? INPUT_B : 0);
  const int8_t mouseX = classicMouseChunk(dx);
  const int8_t mouseY = classicMouseChunk(dy);
  if (dx != 0 || dy != 0 || frame.digital_buttons != buttons ||
      frame.mouse_x != mouseX || frame.mouse_y != mouseY) {
    frame.digital_buttons = buttons;
    frame.mouse_x = mouseX;
    frame.mouse_y = mouseY;
    setUpdated(port);
  }
}

void RZInputSms::afterOutputFrameSent(bool polled, bool updated) {
  (void)polled;
  (void)updated;
  flushPendingWebhidRawData();
}
