#include "Input_Cdi.h"
#include "input_cdi_receiver.h"
#include "input_cdi_runtime_state.h"

#if ADAPT_POLICY_MIXED_RETRO_INPUT
#include "../mixed/input_mixed_runtime_state.h"
#endif

namespace {

cdi_receiver::PioBlock cdiReceiverPioBlock(uint8_t port) {
#if ADAPT_POLICY_MIXED_RETRO_INPUT
  if (inputMixedModeActive()) {
    const DeviceEnum peer = inputMixedPortMode(1 - port);
    if (peer == RZORD_N64 || peer == RZORD_GAMECUBE || peer == RZORD_GBA) {
      // Joybus always uses PIO0. Reserve its instruction capacity even when
      // CD-i is set up first and PIO0 is still empty.
      return cdi_receiver::PioBlock::Pio1;
    }
#if ADAPT_POLICY_MAPLE_COMPACT_TX
    if (peer == RZORD_DREAMCAST) return cdi_receiver::PioBlock::Pio0;
#endif
  }
#else
  (void)port;
#endif
  return cdi_receiver::PioBlock::Automatic;
}

}  // namespace

const input_cdi_config_t input_cdi_config[2] = {
  { .rxd = HDMI_1_02, .rts = HDMI_1_06 },
  { .rxd = HDMI_2_02, .rts = HDMI_2_06 },
};

RZInputCdi::RZInputCdi() : RZInputModule() {}

RZInputCdi::~RZInputCdi() {
  for (uint8_t port = 0; port < input_ports; ++port) {
    if (!physical_port_enabled(port)) continue;
    cdi_receiver::stop(port);
    setRts(port, true);
  }
}

// RTS is pulled low or released to the board's 5 V pull-up; its output latch
// stays 0, so it is never driven high.
void RZInputCdi::setRts(uint8_t port, bool asserted) {
  const uint8_t pin = input_cdi_config[port].rts;
  if (asserted) {
    gpio_set_dir(pin, GPIO_IN);
  } else {
    gpio_put(pin, 0);
    gpio_set_dir(pin, GPIO_OUT);
  }
}

const char* RZInputCdi::getUsbId() {
  return "RZRCDI";
}

void RZInputCdi::configureBcdDeviceVersion() {
  bcd_device_version.platform = BCD_CDI_PLATFORM;
  bcd_device_version.platform_sub = BCD_CDI_PLATFORM_SUB;
}

const char* RZInputCdi::getDescription() {
  return "CD-I";
}

void RZInputCdi::setup() {
  pollInterval = 1000;
  setInputPortCount(input_ports);
  const uint32_t now = micros();

  for (uint8_t port = 0; port < input_ports; ++port) {
    if (!physical_port_enabled(port)) continue;
    const input_cdi_config_t& pins = input_cdi_config[port];
    gpio_init(pins.rts);  // input, output latch 0
    gpio_put(pins.rts, 0);
    gpio_pull_up(pins.rts);

    cdi_protocol::reset(cdi_ports[port], now);
    cdi_last_output[port] = cdi_protocol::Output{};
    setRts(port, cdi_protocol::rtsAsserted(cdi_ports[port]));
    cdi_receiver_failed[port] =
        !cdi_receiver::start(port, pins.rxd, cdi_protocol::baudRate(cdi_ports[port]),
                             cdiReceiverPioBlock(port));

    if (port < MAX_USB_OUT) {
      controller_state_t& frame = inputFrame(port);
      frame.HAS_ANALOG_STICK_MAIN = 1;  // pointer motion as stick deflection
      setInputFrameTypeName(frame, cdi_receiver_failed[port] ? "CD-i no PIO" : "CD-i");
      setInputFrameConnected(frame, false);
    }
  }
}

void RZInputCdi::setup2() {
  for (uint8_t port = 0; port < input_ports; ++port) {
    if (physical_port_enabled(port)) setPortLed(port, LOW);
  }
}
