#include "input_usb_host_runtime_state.h"

usb_input_report_t usb_host_last_report_list[kUsbHostRuntimeDevices]{};
uint32_t usb_host_last_mapping_revision[kUsbHostRuntimeDevices] = { 0 };
uint8_t usb_host_axis_capabilities[kUsbHostRuntimeDevices] = { 0 };
