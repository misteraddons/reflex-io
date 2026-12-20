#include "mini_console_input_decoder.h"

#include <cstddef>
#include <cstring>

namespace {

// These bytes are the stable GCC layout already used by the USB host report.
// Packing once avoids dozens of bitfield read/modify/write sequences.
static_assert(sizeof(usb_input_config_t) == 2, "USB config layout changed");
static_assert(offsetof(usb_input_report_t, LX) >= 5,
              "USB button storage changed");
constexpr uint8_t kPsClassicHat[16] = {
    0x05, 0x01, 0x09, 0x00, 0x04, 0x00, 0x08, 0x00,
    0x06, 0x02, 0x0A, 0x00, 0x00, 0x00, 0x00, 0x00};
constexpr uint8_t kFaceNibble[16] = {
    0x00, 0x80, 0x20, 0xA0, 0x10, 0x90, 0x30, 0xB0,
    0x40, 0xC0, 0x60, 0xE0, 0x50, 0xD0, 0x70, 0xF0};

uint8_t* clearAndGetButtons(usb_input_report_t* out, uint8_t faceLayout) {
  memset(out, 0, sizeof(*out));
  out->CONFIG.DEVICE_TYPE = DEVICE_TYPE_DIGITAL;
  out->CONFIG.FACE_BUTTONS_LAYOUT = faceLayout;
  return reinterpret_cast<uint8_t*>(out) + sizeof(usb_input_config_t);
}

bool decodePsClassic(const uint8_t* report, uint16_t len,
                     usb_input_report_t* out) {
  if (report == nullptr || out == nullptr || len < 2) return false;

  const uint8_t buttons = report[0];
  const uint8_t systemAndHat = report[1];
  uint8_t* packed = clearAndGetButtons(out, 1);
  packed[0] = kPsClassicHat[(systemAndHat >> 2) & 0x0Fu] |
              kFaceNibble[buttons & 0x0Fu];
  const uint8_t shoulders = buttons >> 4;
  packed[1] = static_cast<uint8_t>(((shoulders & 0x03u) << 2) |
                                   ((shoulders & 0x0Cu) >> 2) |
                                   ((systemAndHat & 0x03u) << 6));
  return true;
}

bool decodeGenesisMini(const uint8_t* report, uint16_t len,
                       usb_input_report_t* out) {
  // Report 1 is followed by two reserved bytes, two digital-axis bytes, and
  // the controller bits. The final vendor bits are irrelevant to input.
  if (report == nullptr || out == nullptr || len < 7 || report[0] != 0x01) {
    return false;
  }

  uint8_t* packed = clearAndGetButtons(out, 2);
  packed[0] = static_cast<uint8_t>(
      (report[4] == 0x00 ? 0x01u : 0u) |
      (report[4] == 0xFF ? 0x02u : 0u) |
      (report[3] == 0x00 ? 0x04u : 0u) |
      (report[3] == 0xFF ? 0x08u : 0u) |
      kFaceNibble[report[5] >> 4]);
  const uint8_t extension = report[6];
  packed[1] = static_cast<uint8_t>(((extension >> 2) & 0x03u) |
                                   ((extension & 0x30u) << 2));
  // C/Z remain neutral-frame extras, not fake shoulder buttons.
  packed[2] = static_cast<uint8_t>(((extension & 0x02u) << 1) |
                                   ((extension & 0x01u) << 3));
  return true;
}

}  // namespace

bool inputusb_decode_mini_console_report(uint16_t vid, uint16_t pid,
                                         const uint8_t* report, uint16_t len,
                                         usb_input_report_t* out) {
  if (vid == INPUTUSB_VID_SONY && pid == INPUTUSB_PID_PS_CLASSIC) {
    return decodePsClassic(report, len, out);
  }
  if (vid == INPUTUSB_VID_SEGA && pid == INPUTUSB_PID_GENESIS_MINI) {
    return decodeGenesisMini(report, len, out);
  }
  return false;
}
