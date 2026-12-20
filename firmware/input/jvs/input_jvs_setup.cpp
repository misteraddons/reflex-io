#include "Input_Jvs.h"

#ifdef ENABLE_INPUT_JVS

#include "jvs_host_runtime.h"

namespace {

#ifdef ADAPT_CAP_JVS_INPUT_STATUS
constexpr uint8_t kDefaultJvsVisiblePlayers = 2;
#else
constexpr uint8_t kDefaultJvsVisiblePlayers = 1;
#endif
constexpr uint32_t kJvsPollIntervalUs = 3000;

}

RZInputJvs::RZInputJvs() : RZInputModule() {}

const char* RZInputJvs::getUsbId() {
  return "RZRJvs";
}

void RZInputJvs::configureBcdDeviceVersion() {
  bcd_device_version.platform = BCD_PLAT_JVS;
  bcd_device_version.platform_sub = 0;
}

const char* RZInputJvs::getDescription() {
  return "JVS";
}

void RZInputJvs::setup() {
  // MiSTer/DInput allocates one HID interface per visible player at boot.
  // The dedicated JVS firmware should expose both cabinet players immediately
  // so the USB descriptor comes up as 2 pads before the JVS board finishes its
  // first function check.
  setInputPortCount(kDefaultJvsVisiblePlayers);
  // The JVS2USB donor snapshot retained in Adapt-Dev is stable at a 3 ms host-state-machine gate.
  // Faster cadences can overrun the bus or confuse slower I/O boards.
  pollInterval = kJvsPollIntervalUs;

  for (uint8_t i = 0; i < MAX_USB_OUT; ++i) {
    controller_state_t& frame = inputFrame(i);
    frame.HAS_BTN_HOME = 1;
    frame.HAS_BTN_SELECT = 1;
    frame.HAS_BTN_START = 1;
    frame.sticks_precision_bits = ANALOG_STICK_PRECISION_8;
  }

  initJvsHostRuntime();
}

void RZInputJvs::setup2() {
}

#endif
