#include "../../product_config.h"

#if defined(ENABLE_USB_XINPUT_HOST) || defined(ENABLE_USB_XINPUT_AUTH_HOST)
#define REFLEX_ENABLE_USB_XINPUT_HOST_DRIVER
#endif

#if (defined(ENABLE_USB_BT_HCI) || defined(REFLEX_ENABLE_USB_XINPUT_HOST_DRIVER)) && \
    (defined(ENABLE_INPUT_USB) || defined(ENABLE_USB_AUTH_SIDECAR))

#include <Adafruit_TinyUSB.h>
#include <tusb.h>

#ifdef ENABLE_USB_BT_HCI
#include "../usb_bt/usb_bt_hci_host.h"
#endif

#ifdef REFLEX_ENABLE_USB_XINPUT_HOST_DRIVER
#include "usb_xinput_host.h"
#endif

extern "C" usbh_class_driver_t const* usbh_app_driver_get_cb(uint8_t* driverCount) {
#if defined(ENABLE_USB_BT_HCI) && defined(REFLEX_ENABLE_USB_XINPUT_HOST_DRIVER)
  static const usbh_class_driver_t drivers[] = {
    *usb_bt_hci_host_driver(),
    *usb_xinput_host_driver(),
  };
  constexpr uint8_t count = sizeof(drivers) / sizeof(drivers[0]);
#elif defined(ENABLE_USB_BT_HCI)
  static const usbh_class_driver_t drivers[] = {
    *usb_bt_hci_host_driver(),
  };
  constexpr uint8_t count = sizeof(drivers) / sizeof(drivers[0]);
#elif defined(REFLEX_ENABLE_USB_XINPUT_HOST_DRIVER)
  static const usbh_class_driver_t drivers[] = {
    *usb_xinput_host_driver(),
  };
  constexpr uint8_t count = sizeof(drivers) / sizeof(drivers[0]);
#else
  constexpr uint8_t count = 0;
#endif
  if (driverCount) {
    *driverCount = count;
  }
#if defined(ENABLE_USB_BT_HCI) || defined(REFLEX_ENABLE_USB_XINPUT_HOST_DRIVER)
  return (count == 0) ? nullptr : drivers;
#else
  return nullptr;
#endif
}

#endif

#ifdef REFLEX_ENABLE_USB_XINPUT_HOST_DRIVER
#undef REFLEX_ENABLE_USB_XINPUT_HOST_DRIVER
#endif
