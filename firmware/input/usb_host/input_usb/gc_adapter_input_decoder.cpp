#include "gc_adapter_input_decoder.h"

namespace {

constexpr uint8_t kReportId = 0x21;
constexpr uint16_t kReportLength = 1 + kGcAdapterPorts * 9;

// Port bytes, after the report ID.
enum : uint8_t {
  kStatus = 0,
  kButtons1,
  kButtons2,
  kStickX,
  kStickY,
  kCStickX,
  kCStickY,
  kTriggerL,
  kTriggerR,
};

// kButtons1
constexpr uint8_t kA = 0x01;
constexpr uint8_t kB = 0x02;
constexpr uint8_t kX = 0x04;
constexpr uint8_t kY = 0x08;
constexpr uint8_t kLeft = 0x10;
constexpr uint8_t kRight = 0x20;
constexpr uint8_t kDown = 0x40;
constexpr uint8_t kUp = 0x80;
// kButtons2
constexpr uint8_t kStart = 0x01;
constexpr uint8_t kZ = 0x02;
constexpr uint8_t kR = 0x04;
constexpr uint8_t kL = 0x08;

constexpr uint8_t kStatusRumblePower = 0x04;

const uint8_t* portData(const uint8_t* report, uint8_t port) {
  return report + 1 + port * 9;
}

// A pad's sticks move about 100 counts either way, and its triggers rest near
// 0x20 and end about 160 counts higher. Classic2USB gives the same pads the
// same range (Input_GC64.h).
constexpr int32_t kStickTravel = 100;
constexpr int32_t kTriggerRest = 0x20;
constexpr int32_t kTriggerStart = 10;  // Travel that still reads as released.
constexpr int32_t kTriggerTravel = 160;

int32_t axis(int32_t value) {
  value = value * 127 / kStickTravel;
  return value > 127 ? 127 : value < -127 ? -127 : value;
}

int32_t axisX(uint8_t raw) { return axis(static_cast<int32_t>(raw) - 128); }

// Up is 0xFF on the wire; the neutral report has Y positive down.
int32_t axisY(uint8_t raw) { return axis(128 - static_cast<int32_t>(raw)); }

int32_t trigger(uint8_t raw) {
  const int32_t travel = static_cast<int32_t>(raw) - kTriggerRest;
  if (travel <= kTriggerStart) return 0;
  if (travel >= kTriggerTravel) return 255;
  return (travel - kTriggerStart) * 255 / (kTriggerTravel - kTriggerStart);
}

}  // namespace

bool inputusb_is_gc_adapter(uint16_t vid, uint16_t pid) {
  return vid == kGcAdapterVid && pid == kGcAdapterPid;
}

bool inputusb_is_gc_adapter_report(const uint8_t* report, uint16_t len) {
  return report != nullptr && len >= kReportLength && report[0] == kReportId;
}

GcAdapterPortType inputusb_gc_adapter_port_type(const uint8_t* report,
                                                uint16_t len, uint8_t port) {
  if (port >= kGcAdapterPorts || !inputusb_is_gc_adapter_report(report, len)) {
    return GC_ADAPTER_PORT_EMPTY;
  }
  switch ((portData(report, port)[kStatus] >> 4) & 0x03) {
    case 1:
      return GC_ADAPTER_PORT_WIRED;
    case 2:
      return GC_ADAPTER_PORT_WAVEBIRD;
    default:
      return GC_ADAPTER_PORT_EMPTY;
  }
}

bool inputusb_gc_adapter_rumble_powered(const uint8_t* report, uint16_t len,
                                        uint8_t port) {
  return port < kGcAdapterPorts && inputusb_is_gc_adapter_report(report, len) &&
         (portData(report, port)[kStatus] & kStatusRumblePower) != 0;
}

bool inputusb_decode_gc_adapter_port(const uint8_t* report, uint16_t len,
                                     uint8_t port, usb_input_report_t* out) {
  if (out == nullptr ||
      inputusb_gc_adapter_port_type(report, len, port) == GC_ADAPTER_PORT_EMPTY) {
    return false;
  }
  const uint8_t* data = portData(report, port);
  const uint8_t buttons1 = data[kButtons1];
  const uint8_t buttons2 = data[kButtons2];

  usb_input_report_t decoded = {};
  decoded.A = (buttons1 & kA) != 0;
  decoded.B = (buttons1 & kB) != 0;
  decoded.X = (buttons1 & kX) != 0;
  decoded.Y = (buttons1 & kY) != 0;
  decoded.PAD_L = (buttons1 & kLeft) != 0;
  decoded.PAD_R = (buttons1 & kRight) != 0;
  decoded.PAD_D = (buttons1 & kDown) != 0;
  decoded.PAD_U = (buttons1 & kUp) != 0;
  decoded.START = (buttons2 & kStart) != 0;
  decoded.R1 = (buttons2 & kZ) != 0;
  decoded.L2 = (buttons2 & kL) != 0;
  decoded.R2 = (buttons2 & kR) != 0;

  decoded.LX.value = axisX(data[kStickX]);
  decoded.LX.precision = 8;
  decoded.LY.value = axisY(data[kStickY]);
  decoded.LY.precision = 8;
  decoded.RX.value = axisX(data[kCStickX]);
  decoded.RX.precision = 8;
  decoded.RY.value = axisY(data[kCStickY]);
  decoded.RY.precision = 8;
  decoded.ANALOG_L2.value = trigger(data[kTriggerL]);
  decoded.ANALOG_L2.precision = 8;
  decoded.ANALOG_R2.value = trigger(data[kTriggerR]);
  decoded.ANALOG_R2.precision = 8;

  decoded.CONFIG.DEVICE_TYPE = DEVICE_TYPE_DUALSTICK;
  decoded.CONFIG.HAS_ANALOG_TRIGGERS = 1;
  *out = decoded;
  return true;
}

uint8_t inputusb_gc_adapter_rumble_report(const bool on[kGcAdapterPorts],
                                          uint8_t* buffer, uint8_t capacity) {
  if (on == nullptr || buffer == nullptr ||
      capacity < kGcAdapterRumbleReportLength) {
    return 0;
  }
  buffer[0] = kGcAdapterRumbleCommand;
  for (uint8_t port = 0; port < kGcAdapterPorts; ++port) {
    buffer[1 + port] = on[port] ? 1 : 0;
  }
  return kGcAdapterRumbleReportLength;
}
