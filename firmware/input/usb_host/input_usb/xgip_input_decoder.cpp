#include "xgip_input_decoder.h"

#include <limits.h>
#include <string.h>

namespace {

constexpr uint8_t kGipVirtualKey = 0x07;
constexpr uint8_t kGipInputReport = 0x20;
constexpr uint8_t kVirtualKeyGuide = 0x5B;
constexpr uint8_t kInputPayloadLength = 14;
constexpr uint8_t kStandardShareOffsetFromPacketEnd = 18;
constexpr uint8_t kSeriesShareOffsetFromPacketEnd = 26;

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

bool hasCompletePayload(const uint8_t* report, uint16_t len,
                        uint8_t command, uint8_t minimumPayload) {
  return report != nullptr && len >= 4 && report[0] == command &&
         report[3] >= minimumPayload &&
         len >= static_cast<uint16_t>(4u + report[3]);
}

uint8_t shareOffsetFromPacketEnd(uint16_t vid, uint16_t pid) {
  // Match the device-specific GIP layouts maintained by Linux xpad. The
  // Microsoft Series controller includes the DLI block and therefore places
  // Share 26 bytes from the packet end; current third-party Share-capable
  // controllers use the standard 18-byte offset.
  if (vid == 0x045E && pid == 0x0B12) {
    return kSeriesShareOffsetFromPacketEnd;
  }
  if ((vid == 0x03F0 && pid == 0x08B6) ||
      (vid == 0x0B05 &&
       (pid == 0x1A38 || pid == 0x1C96 || pid == 0x1D04)) ||
      (vid == 0x0F0D && pid == 0x01B2) ||
      (vid == 0x10F5 && (pid == 0x7008 || pid == 0x7073)) ||
      (vid == 0x20D6 &&
       (pid == 0x2064 || pid == 0x400B || pid == 0x890B)) ||
      (vid == 0x2DC8 && pid == 0x200F) ||
      (vid == 0x2E24 && pid == 0x0423) ||
      (vid == 0x2E95 && pid == 0x0504) ||
      (vid == 0x366C && pid == 0x0005)) {
    return kStandardShareOffsetFromPacketEnd;
  }
  return 0;
}

}  // namespace

bool inputusb_decode_xgip_input_report(const uint8_t* report, uint16_t len,
                                       uint16_t vid, uint16_t pid,
                                       usb_input_report_t* out) {
  if (out == nullptr ||
      !hasCompletePayload(report, len, kGipInputReport, kInputPayloadLength)) {
    return false;
  }

  const uint8_t* payload = report + 4;
  usb_input_report_t decoded = {};

  decoded.START = (payload[0] >> 2) & 1;
  decoded.SELECT = (payload[0] >> 3) & 1;
  decoded.A = (payload[0] >> 4) & 1;
  decoded.B = (payload[0] >> 5) & 1;
  decoded.X = (payload[0] >> 6) & 1;
  decoded.Y = (payload[0] >> 7) & 1;

  decoded.PAD_U = (payload[1] >> 0) & 1;
  decoded.PAD_D = (payload[1] >> 1) & 1;
  decoded.PAD_L = (payload[1] >> 2) & 1;
  decoded.PAD_R = (payload[1] >> 3) & 1;
  decoded.L1 = (payload[1] >> 4) & 1;
  decoded.R1 = (payload[1] >> 5) & 1;
  decoded.L3 = (payload[1] >> 6) & 1;
  decoded.R3 = (payload[1] >> 7) & 1;

  decoded.ANALOG_L2.value = readLe16(payload + 2);
  decoded.ANALOG_L2.precision = 10;
  decoded.ANALOG_R2.value = readLe16(payload + 4);
  decoded.ANALOG_R2.precision = 10;
  decoded.L2 = decoded.ANALOG_L2.value != 0;
  decoded.R2 = decoded.ANALOG_R2.value != 0;

  decoded.LX.value = readLeS16(payload + 6);
  decoded.LX.precision = 16;
  decoded.LY.value = invertYAxis(readLeS16(payload + 8));
  decoded.LY.precision = 16;
  decoded.RX.value = readLeS16(payload + 10);
  decoded.RX.precision = 16;
  decoded.RY.value = invertYAxis(readLeS16(payload + 12));
  decoded.RY.precision = 16;

  // Share is not at a fixed payload index. GIP revisions append optional
  // blocks, but keep Share at a device-specific offset from the packet end.
  const uint8_t shareOffset = shareOffsetFromPacketEnd(vid, pid);
  const uint16_t packetLen = static_cast<uint16_t>(4u + report[3]);
  if (shareOffset != 0 && packetLen >= shareOffset) {
    decoded.CAPTURE = (report[packetLen - shareOffset] & 0x01u) != 0;
  }

  decoded.CONFIG.DEVICE_TYPE = DEVICE_TYPE_XINPUT;
  decoded.CONFIG.HAS_ANALOG_TRIGGERS = 1;
  decoded.CONFIG.HAS_BTN_HOME = 1;
  *out = decoded;
  return true;
}

bool inputusb_apply_xgip_virtual_key(const uint8_t* report, uint16_t len,
                                     usb_input_report_t* in_out) {
  if (in_out == nullptr ||
      !hasCompletePayload(report, len, kGipVirtualKey, 2)) {
    return false;
  }
  const uint8_t* payload = report + 4;
  if (payload[1] != kVirtualKeyGuide) {
    return false;
  }
  in_out->HOME = payload[0] != 0;
  in_out->CONFIG.HAS_BTN_HOME = 1;
  return true;
}

bool inputusb_merge_xgip_report(const uint8_t* report, uint16_t len,
                                uint16_t vid, uint16_t pid,
                                usb_input_report_t* in_out) {
  if (in_out == nullptr) {
    return false;
  }
  usb_input_report_t parsed = {};
  if (inputusb_decode_xgip_input_report(report, len, vid, pid, &parsed)) {
    parsed.HOME = in_out->HOME;
    *in_out = parsed;
    return true;
  }
  return inputusb_apply_xgip_virtual_key(report, len, in_out);
}
