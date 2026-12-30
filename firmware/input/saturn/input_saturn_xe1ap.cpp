#include "Input_Saturn.h"

#include "../../core/classic_mouse_motion.h"
#include "../../core/classic_mouse_source.h"
#include "xe1ap_receiver.h"

namespace {

xe1ap::Capture captureForPort(const input_saturn_config_t& pins) {
  return xe1ap::captureFor({pins.d0, pins.d1, pins.d2, pins.d3, pins.tl});
}

int8_t signedAxis(uint8_t raw) {
  return static_cast<int16_t>(raw) - 0x80;
}

// The throttle counts up as it is pushed up, where a stick is negative.
int8_t throttleAxis(uint8_t raw) {
  return raw == 0 ? INT8_MAX : 0x80 - static_cast<int16_t>(raw);
}

}  // namespace

// True while the XE-1AP or a search for one is using the port, so the Genesis
// pad reader must leave it alone.
bool RZInputSaturn::serviceXe1ap(uint8_t port, uint8_t slot) {
  xe1ap::PortState& pad = xe1ap_port[port];
  const input_saturn_config_t& pins = input_saturn_config[port];
  const uint32_t now = micros();

  if (pad.waiting) {
    if (now - pad.requestedUs < xe1ap::kReportUs) return true;
    uint32_t words[xe1ap::kWords];
    xe1ap::Report report;
    const bool complete = xe1ap_receiver::take(port, words) &&
                          xe1ap::decode(words, captureForPort(pins), report);
    gpio_put(pins.th, 1);
    pad.waiting = false;
    if (complete) {
      pad.misses = 0;
      if (!pad.active) pad.active = ++pad.good >= xe1ap::kConfirmReports;
      if (!(report == pad.report)) pad.fresh = true;
      pad.report = report;
    } else if (!pad.active || ++pad.misses >= xe1ap::kLeaveMisses) {
      pad.active = false;
      pad.good = pad.misses = 0;
      xe1ap_receiver::stop(port);
    }
    return true;
  }

  if (pad.active) {
    if (now - pad.requestedUs < xe1ap::kRequestIntervalUs) return true;
  } else {
    if (pad.good == 0) {
      const bool empty = dtype[slot] == SAT_DEVICE_NONE;
      if (empty) {
        pad.padProbes = xe1ap::kPadProbes;
      } else if (!isMegadriveType(dtype[slot]) || pad.padProbes == 0 ||
                 gpio_get(pins.tl) || !gpio_get(pins.tr)) {
        // At rest TL is low and TR high, like a Genesis pad with B held.
        return false;
      }
      if (now - pad.requestedUs < xe1ap::kProbeIntervalUs) return false;
      if (!empty) --pad.padProbes;
    }
    // The pad drives TR itself.
    if (gpio_get_dir(pins.tr)) return false;
  }

  pad.requestedUs = now;
  if (!xe1ap_receiver::start(port, captureForPort(pins), pins.tr)) return false;
  gpio_put(pins.th, 0);
  pad.waiting = true;
  return true;
}

void RZInputSaturn::publishXe1ap(uint8_t port, uint8_t slot) {
  xe1ap::PortState& pad = xe1ap_port[port];
  controller_state_t& frame = inputFrame(slot);
  slotLastSeenMs[slot] = millis();
  // SaturnLib never reports a 3D Pad in Genesis mode, so this type is free. It
  // also selects the 1 ms poll the request timing needs.
  const bool arrived = dtype[slot] != SAT_DEVICE_3DPAD || !frame.connected;
  if (arrived) {
    resetClassicMouseMotion(slot);
    setClassicMouseInput(slot, false);
    resetMegadriveTypeStability(slot);
    megadrivePceAlias[slot].reset();
    m30Identity[slot].reset();
    dtype[slot] = SAT_DEVICE_3DPAD;
    input_saturn_debug_update_slot(slot, dtype[slot], dtype[slot], SAT_DEVICE_NONE,
                                   0, port, 0, 0);
  }

  // The stages after each poll change the frame in place, so rebuild it every
  // time. Doing it only for a new report made them act on their own result.
  const xe1ap::Report& report = pad.report;
  resetState(slot);
  setInputFrameConnected(frame, true);
  setInputFrameTypeName(frame, "XE-1AP");
  frame.HAS_ANALOG_TRIGGERS = false;
  frame.HAS_ANALOG_STICK_MAIN = true;
  frame.HAS_ANALOG_STICK_AUX = true;
  frame.ANALOG_L2 = 0;
  frame.ANALOG_R2 = 0;
  frame.LX = signedAxis(report.x);
  frame.LY = signedAxis(report.y);
  frame.RX = 0;
  frame.RY = throttleAxis(report.throttle);
  frame.A = report.a2;
  frame.B = report.b2;
  frame.X = report.e1;
  frame.Y = report.e2;
  frame.L1 = report.c;
  frame.L2 = report.d;
  frame.R1 = report.a;
  frame.R2 = report.b;
  frame.SELECT = report.select;
  frame.START = report.start;
  if (arrived || pad.fresh) setUpdated(slot);
  pad.fresh = false;
}

void RZInputSaturn::releaseXe1ap() {
  for (uint8_t port = 0; port < input_ports; ++port) {
    xe1ap_receiver::stop(port);
    if (xe1ap_port[port].waiting) gpio_put(input_saturn_config[port].th, 1);
    xe1ap_port[port] = {};
  }
}
