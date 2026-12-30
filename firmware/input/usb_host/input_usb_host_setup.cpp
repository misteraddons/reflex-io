#include "Input_UsbHost.h"

#ifdef ENABLE_INPUT_USB
#ifdef ENABLE_XUSB_RECEIVER_COMPARE
#include "input_usb/xusb_receiver_compare.h"
#endif
extern "C" volatile uint8_t tusb_interval_override;

RZInputUsbHost::RZInputUsbHost() : RZInputModule() {}

const char* RZInputUsbHost::getUsbId() {
  return "RZRUsb"; // todo multiple modes?
}

void RZInputUsbHost::configureBcdDeviceVersion() {
  //todo also use max_devices
  bcd_device_version.platform = 0;
  bcd_device_version.platform_sub = 0;
}

const char* RZInputUsbHost::getDescription() {
  return "USB";
}

void RZInputUsbHost::setup() {
  pollInterval = 0; //us
  setInputPortCount(MAX_USB_DEVICES);

  //configure analog stick precision
  for (uint8_t i = 0; i < MAX_USB_OUT; ++i) {
    inputFrame(i).sticks_precision_bits = ANALOG_STICK_PRECISION_16;
  }

  input_usb_setup();

  #if __has_include("pio_usb.h") && defined(PIO_USB_SUPPORTS_INTERVAL_OVERRIDE) && \
      !defined(ADAPT_USB_HOST_NATIVE_RHPORT)
    #ifdef ENABLE_XUSB_RECEIVER_COMPARE
      tusb_interval_override = xusb_compare::intervalMs();
    #else
      #warning using PIO-USB 1 ms interval override
      tusb_interval_override = 1;
    #endif
  #endif
}

void RZInputUsbHost::setup2() {
}
#endif
