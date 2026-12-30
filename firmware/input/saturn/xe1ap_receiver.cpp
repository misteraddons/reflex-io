#include "xe1ap_receiver.h"

#include <hardware/clocks.h>
#include <hardware/pio.h>

#include "../../product_config.h"

namespace xe1ap_receiver {
namespace {

constexpr uint8_t kPorts = 2;
#if ADAPT_POLICY_MAPLE_COMPACT_TX
constexpr uint8_t kPioAllocationBlocks = 1;  // Keep PIO1 available for Maple.
#else
constexpr uint8_t kPioAllocationBlocks = 2;
#endif
constexpr uint32_t kClockHz = 4000000;
// Data changes as TR falls and stays valid for about 11 us. Read it after 4 us.
constexpr uint8_t kSettleCycles = 16;
// Two waits, one snapshot, five reads and the four skips between them.
constexpr uint8_t kMaxInstructions = 12;

struct Program {
  uint16_t instructions[kMaxInstructions];
  uint8_t length;
};

struct Receiver {
  PIO pio;
  int sm;
  uint offset;
  Program program;
};

Receiver receivers[kPorts] = {{nullptr, -1, 0, {}}, {nullptr, -1, 0, {}}};

// Built for the port's own wiring: the five lines are not next to each other.
Program buildProgram(const xe1ap::Capture& capture, uint8_t trPin) {
  Program program = {};
  const auto emit = [&](uint instruction) {
    program.instructions[program.length++] = static_cast<uint16_t>(instruction);
  };
  emit(pio_encode_wait_gpio(false, trPin) | pio_encode_delay(kSettleCycles));
  emit(pio_encode_mov(pio_osr, pio_pins));
  for (uint8_t i = 0; i < capture.runCount; ++i) {
    if (i != 0) {
      emit(pio_encode_out(pio_null, capture.runs[i].first - capture.runs[i - 1].first));
    }
    emit(pio_encode_in(pio_osr, capture.runs[i].length));
  }
  emit(pio_encode_wait_gpio(true, trPin));
  return program;
}

pio_program_t describe(const Program& program) {
  pio_program_t description = {};
  description.instructions = program.instructions;
  description.length = program.length;
  description.origin = -1;
  return description;
}

bool claim(Receiver& rx, const xe1ap::Capture& capture, uint8_t trPin) {
  rx.program = buildProgram(capture, trPin);
  const pio_program_t program = describe(rx.program);
  for (uint8_t index = 0; index < kPioAllocationBlocks; ++index) {
    PIO pio = index == 0 ? pio0 : pio1;
    if (!pio_can_add_program(pio, &program)) continue;
    const int sm = pio_claim_unused_sm(pio, false);
    if (sm < 0) continue;
    rx.pio = pio;
    rx.sm = sm;
    rx.offset = static_cast<uint>(pio_add_program(pio, &program));
    return true;
  }
  return false;
}

}  // namespace

bool start(uint8_t port, const xe1ap::Capture& capture, uint8_t trPin) {
  if (port >= kPorts) return false;
  Receiver& rx = receivers[port];
  if (rx.sm < 0 && !claim(rx, capture, trPin)) return false;

  pio_sm_config config = pio_get_default_sm_config();
  sm_config_set_wrap(&config, rx.offset, rx.offset + rx.program.length - 1);
  sm_config_set_in_pins(&config, capture.runs[0].first);
  sm_config_set_in_shift(&config, false, true,
                         xe1ap::kSampleBits * xe1ap::kSamplesPerWord);
  sm_config_set_out_shift(&config, true, false, 32);
  sm_config_set_fifo_join(&config, PIO_FIFO_JOIN_RX);
  sm_config_set_clkdiv(&config, (float)clock_get_hz(clk_sys) / (float)kClockHz);
  // Also clears the FIFO and any partial report, and returns to the first wait.
  pio_sm_init(rx.pio, rx.sm, rx.offset, &config);
  pio_sm_set_enabled(rx.pio, rx.sm, true);
  return true;
}

bool take(uint8_t port, uint32_t (&words)[xe1ap::kWords]) {
  if (port >= kPorts || receivers[port].sm < 0) return false;
  const Receiver& rx = receivers[port];
  pio_sm_set_enabled(rx.pio, rx.sm, false);
  if (pio_sm_get_rx_fifo_level(rx.pio, rx.sm) != xe1ap::kWords) return false;
  for (uint32_t& word : words) word = pio_sm_get(rx.pio, rx.sm);
  return true;
}

void stop(uint8_t port) {
  if (port >= kPorts || receivers[port].sm < 0) return;
  Receiver& rx = receivers[port];
  pio_sm_set_enabled(rx.pio, rx.sm, false);
  const pio_program_t program = describe(rx.program);
  pio_remove_program(rx.pio, &program, rx.offset);
  pio_sm_unclaim(rx.pio, rx.sm);
  rx.pio = nullptr;
  rx.sm = -1;
}

}  // namespace xe1ap_receiver
