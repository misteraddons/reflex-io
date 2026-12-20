#include "xid_input_decoder.h"

#include <limits.h>

namespace {

uint16_t readLe16(const uint8_t* data) {
  return static_cast<uint16_t>(data[0]) |
         (static_cast<uint16_t>(data[1]) << 8);
}

int16_t readLeS16(const uint8_t* data) {
  return static_cast<int16_t>(readLe16(data));
}

int16_t invertYAxis(int16_t value) {
  return value == INT16_MIN ? INT16_MAX : static_cast<int16_t>(-value);
}

}  // namespace

bool inputusb_decode_xid_input_report(const uint8_t* report, uint16_t len,
                                      usb_input_report_t* out) {
  if (report == nullptr || out == nullptr || len < 20 ||
      report[0] != 0x00 || report[1] < 20) {
    return false;
  }

  usb_input_report_t decoded = {};
  const uint8_t digital = report[2];
  decoded.PAD_U = (digital >> 0) & 1;
  decoded.PAD_D = (digital >> 1) & 1;
  decoded.PAD_L = (digital >> 2) & 1;
  decoded.PAD_R = (digital >> 3) & 1;
  decoded.START = (digital >> 4) & 1;
  decoded.SELECT = (digital >> 5) & 1;
  decoded.L3 = (digital >> 6) & 1;
  decoded.R3 = (digital >> 7) & 1;

  decoded.ANALOG_A = report[4];
  decoded.ANALOG_B = report[5];
  decoded.ANALOG_X = report[6];
  decoded.ANALOG_Y = report[7];
  // Match the established output convention: L1 -> Black, R1 -> White.
  // Keep Original Xbox -> Original Xbox passthrough channel-identical.
  decoded.ANALOG_L1 = report[8];
  decoded.ANALOG_R1 = report[9];
  decoded.A = decoded.ANALOG_A != 0;
  decoded.B = decoded.ANALOG_B != 0;
  decoded.X = decoded.ANALOG_X != 0;
  decoded.Y = decoded.ANALOG_Y != 0;
  decoded.R1 = decoded.ANALOG_R1 != 0;
  decoded.L1 = decoded.ANALOG_L1 != 0;

  decoded.ANALOG_L2.value = report[10];
  decoded.ANALOG_L2.precision = 8;
  decoded.ANALOG_R2.value = report[11];
  decoded.ANALOG_R2.precision = 8;
  decoded.L2 = report[10] != 0;
  decoded.R2 = report[11] != 0;

  decoded.LX.value = readLeS16(report + 12);
  decoded.LX.precision = 16;
  decoded.LY.value = invertYAxis(readLeS16(report + 14));
  decoded.LY.precision = 16;
  decoded.RX.value = readLeS16(report + 16);
  decoded.RX.precision = 16;
  decoded.RY.value = invertYAxis(readLeS16(report + 18));
  decoded.RY.precision = 16;

  decoded.CONFIG.DEVICE_TYPE = DEVICE_TYPE_XID;
  decoded.CONFIG.HAS_ANALOG_TRIGGERS = 1;
  decoded.CONFIG.HAS_ANALOG_MAIN_BUTTONS = 1;
  *out = decoded;
  return true;
}
