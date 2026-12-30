#pragma once

// Pins of the two Famicom expansion-port devices that need the rewired plug
// in docs/internal/classic2usb/famicom-keyboard.md: the Family BASIC keyboard
// and the Konami Hyper Shot. The three outputs stay on lines that the Famicom
// adapter already uses as outputs.
namespace {

struct FamicomExpansionPins {
  uint8_t out0, out1, out2;
  uint8_t data[4];  // $4017 D1-D4
};

constexpr FamicomExpansionPins kPins[] = {
  {HDMI_1_02, HDMI_1_01, HDMI_1_04, {HDMI_1_07, HDMI_1_03, HDMI_1_05, HDMI_1_06}},
  {HDMI_2_02, HDMI_2_01, HDMI_2_04, {HDMI_2_07, HDMI_2_03, HDMI_2_05, HDMI_2_06}},
};

uint8_t readLines(const FamicomExpansionPins& pins) {
  uint8_t lines = 0;
  for (uint8_t i = 0; i < 4; ++i) {
    if (digitalRead(pins.data[i])) lines |= 1u << i;
  }
  return lines;
}

}  // namespace
