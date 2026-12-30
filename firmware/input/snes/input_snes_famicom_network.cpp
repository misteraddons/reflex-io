#include "Input_Snes.h"
#include "famicom_network_reader.h"
#include "hori_track_reader.h"
#include "../../core/classic_mouse_motion.h"
#include "../../core/classic_mouse_source.h"
#include "../../core/device_runtime_state.h"
#include "../mixed/input_mixed_runtime_state.h"

namespace {

struct FamicomNetworkBus {
  const input_snes_config_t& pins;
  void clock(bool high) { digitalWrite(pins.clk, high ? HIGH : LOW); }
  void latch(bool high) { digitalWrite(pins.lat, high ? HIGH : LOW); }
  bool data() { return digitalRead(pins.dat0); }
  void waitUs(unsigned us) { delayMicroseconds(us); }
};

constexpr unsigned kRuntimeHalfPeriodUs = 6;

}  // namespace

bool RZInputSnes::famicomNetworkEligible(uint8_t port) {
  // The HVC-051 is a Famicom expansion-port device; NES and SNES modes both
  // read that adapter's pins. Accessory and multitap paths keep the port.
  const uint8_t mode = getInternalMode();
  return (mode == 1 || mode == 2) && port < input_ports && snes[port] != nullptr &&
         !snes[port]->getMultitapPorts() && !snes[port]->isPowerPadMode() &&
         !snes[port]->isZapperMode();
}

// An idle HVC-051 reads as an empty port to SnesLib and a Hori Track at rest as
// an NES pad, so a port is probed while nothing is identified and for a short
// time after an NES pad appears.
bool RZInputSnes::famicomProbeAllowed(uint8_t port) {
  if (!is_port_connected(port)) {
    hori_probes_left[port] = HORI_PAD_PROBES;
    return true;
  }
  if (hori_probes_left[port] == 0) return false;
  for (uint8_t slot = 0; slot < MAX_USB_OUT; ++slot) {
    if (slot_physical_port[slot] == port && dtype[slot] == SNES_DEVICE_NES) return true;
  }
  return false;
}

// The port goes back to SnesLib, which finds a pad or an empty port.
void RZInputSnes::leaveHoriTrack(uint8_t port) {
  hori_active[port] = false;
  hori_misses[port] = 0;
  hori_probes_left[port] = HORI_PAD_PROBES;
  for (uint8_t slot = 0; slot < MAX_USB_OUT; ++slot) {
    if (slot_physical_port[slot] != port) continue;
    resetClassicMouseMotion(slot);
    setClassicMouseInput(slot, false);
  }
}

// Hands the ball's motion to the mouse output. True on the first frame after an
// NES pad: the type stays NES, so the caller still has to refresh the name.
// Kept in flash, because poll() runs from RAM.
bool __attribute__((noinline)) RZInputSnes::publishHoriTrack(uint8_t port, uint8_t slot) {
  const auto& report = snes_fcnet[port].currentState;
  const bool first = (classicMouseInputMask() & (uint32_t(1) << slot)) == 0;
  setClassicMouseInput(slot, true);
  if (report.mouseX || report.mouseY) {
    queueClassicMouseMotion(slot, report.mouseX, report.mouseY);
    setUpdated(slot);
  }
  return first;
}

// True while the port holds an HVC-051 or a Hori Track; its report is then in
// snes_fcnet[port].
bool RZInputSnes::tryPollFamicomNetwork(uint8_t port) {
  if (!fcnet_active[port] && !hori_active[port] && !famicomProbeAllowed(port)) return false;
  SnesController& pad = snes_fcnet[port];
  const uint32_t now = micros();
  // A read waits only while its time is at most one probe interval ahead. The
  // stamp is not moved while another controller holds the port, and a new
  // session starts from zero, so it can be any age. micros() wraps every 71.6
  // minutes, and a signed comparison took an old stamp for a read still to
  // come through half of every period.
  static_assert(FCNET_ACTIVE_POLL_US <= FCNET_PROBE_INTERVAL_US &&
                HORI_ACTIVE_POLL_US <= FCNET_PROBE_INTERVAL_US,
                "the probe interval is the longest wait");
  const uint32_t untilDue = fcnet_next_read_us[port] - now;
  if (untilDue != 0 && untilDue <= FCNET_PROBE_INTERVAL_US) {
    if (!fcnet_active[port] && !hori_active[port]) return false;
    pad.copyCurrentToLast();
    pad.currentState.mouseX = 0;  // each read's ball motion counts once
    pad.currentState.mouseY = 0;
    return true;
  }
  const bool probing = !fcnet_active[port] && !hori_active[port];
  if (probing && is_port_connected(port)) --hori_probes_left[port];
  FamicomNetworkBus bus{input_snes_config[port]};
  uint32_t levels = famicom_network::readLevels(bus, kRuntimeHalfPeriodUs);
  if (probing && hori_track::atRest(levels)) {
    levels = famicom_network::readLevels(bus, kRuntimeHalfPeriodUs);
    hori_active[port] = hori_track::signature(levels);
  }
  pad.copyCurrentToLast();
  pad.currentState.mouseX = 0;
  pad.currentState.mouseY = 0;
  if (famicom_network::signature(levels)) {
    const famicom_network::NttShapedReport report =
        famicom_network::toNttShape(famicom_network::decodePressed(levels));
    pad.currentState.id = 0x2;  // NTT Data; see famicom_network_reader.h
    pad.currentState.digital = report.digital;
    pad.currentState.extended = report.extended;
    fcnet_active[port] = true;
    fcnet_misses[port] = 0;
  } else if (hori_active[port]) {
    if (hori_track::signature(levels)) {
      const hori_track::Report report = hori_track::decode(levels);
      pad.currentState.id = 0xF;  // SnesLib's report for an NES pad
      pad.currentState.digital = static_cast<uint16_t>(0xFF00U | report.pad);
      pad.currentState.extended = 0xFFFF;
      pad.currentState.mouseX = report.dx;
      pad.currentState.mouseY = report.dy;
      hori_misses[port] = 0;
    } else if (++hori_misses[port] >= HORI_LEAVE_MISSES) {
      leaveHoriTrack(port);
    }
  } else if (fcnet_active[port] && ++fcnet_misses[port] >= FCNET_LEAVE_MISSES) {
    // A few bad reads keep the last report; an unplug drops it.
    fcnet_active[port] = false;
    fcnet_misses[port] = 0;
  }
  fcnet_next_read_us[port] =
      now + (fcnet_active[port] ? FCNET_ACTIVE_POLL_US
             : hori_active[port] ? HORI_ACTIVE_POLL_US : FCNET_PROBE_INTERVAL_US);
  return fcnet_active[port] || hori_active[port];
}

void RZInputSnes::resetFamicomNetworkPorts() {
  for (uint8_t port = 0; port < input_ports; ++port) {
    snes_fcnet[port].reset(true, true);
    fcnet_active[port] = false;
    fcnet_misses[port] = 0;
    fcnet_next_read_us[port] = 0;
    hori_active[port] = false;
    hori_misses[port] = 0;
    hori_probes_left[port] = HORI_PAD_PROBES;
  }
}

void printFamicomNetworkRawDump(Print& out) {
  if (inputMixedModeActive()) {
    out.println(F("ERR:FCNET_UNAVAILABLE_IN_MIXED_INPUT"));
    return;
  }
  if (deviceMode != RZORD_NES && deviceMode != RZORD_SNES) {
    out.println(F("ERR:FCNET_NEEDS_NES_OR_SNES_INPUT"));
    return;
  }
  static constexpr unsigned kHalfPeriodsUs[] = {1, 3, 6, 12};
  const uint8_t ports = sizeof(input_snes_config) / sizeof(input_snes_config[0]);
  for (uint8_t port = 0; port < ports; ++port) {
    FamicomNetworkBus bus{input_snes_config[port]};
    for (unsigned halfUs : kHalfPeriodsUs) {
      const uint32_t levels = famicom_network::readLevels(bus, halfUs);
      out.print(F("FCNET P"));
      out.print(port);
      out.print(F(" HALF_US="));
      out.print(halfUs);
      out.print(F(" LEVELS=0x"));
      out.print(levels, HEX);
      out.print(F(" SIG="));
      out.print(famicom_network::signature(levels) ? 1 : 0);
      out.print(F(" HORI="));
      out.print(hori_track::signature(levels) ? 1 : 0);
      out.print(F(" PRESSED=0x"));
      out.println(famicom_network::decodePressed(levels), HEX);
    }
  }
  out.println(F("OK:FCNET"));
}
