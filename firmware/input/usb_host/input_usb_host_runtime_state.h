#pragma once

#include <input_usb.h>

constexpr uint8_t kUsbHostRuntimeDevices = 4;
extern usb_input_report_t usb_host_last_report_list[kUsbHostRuntimeDevices];
extern uint32_t usb_host_last_mapping_revision[];
extern uint8_t usb_host_axis_capabilities[];

struct UsbHostTriggerPressure {
  uint8_t left, right;
  uint8_t leftPrecision, rightPrecision;
};

// The input poll keeps this decoded report on the main core. Output remaps
// and Digital trigger mode only edit the downstream controller frame.
inline UsbHostTriggerPressure usbHostLastTriggerPressure(uint8_t slot) {
  if (slot >= kUsbHostRuntimeDevices) return {};
  const auto& report = usb_host_last_report_list[slot];
  const auto toPressure = [](usb_analog_axis_t axis, bool pressed) -> uint8_t {
    if (!axis.precision) return pressed ? 255 : 0;
    const int32_t value = inputusb_convertAnalogPrecision(axis, AXIS_8BITS);
    if (value <= 0) return 0;
    return value >= 255 ? 255 : static_cast<uint8_t>(value);
  };
  return {toPressure(report.ANALOG_L2, report.L2),
          toPressure(report.ANALOG_R2, report.R2),
          report.ANALOG_L2.precision, report.ANALOG_R2.precision};
}
