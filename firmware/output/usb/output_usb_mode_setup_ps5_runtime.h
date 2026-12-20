#pragma once

static void configure_ps5_output_runtime() {
  use_device_hid_class = true;
  usb_device_hid[0] = new Adafruit_USBD_P5General();
  TinyUSBDevice.setID(P5GENERAL_VENDOR_ID, P5GENERAL_PRODUCT_ID);
  TinyUSBDevice.setDeviceClass(0x00);
  TinyUSBDevice.setDeviceSubClass(0x00);
  TinyUSBDevice.setDeviceProtocol(0x00);
  TinyUSBDevice.setMaxPacketSize0(64);
  TinyUSBDevice.setManufacturerDescriptor("Activtor");
  TinyUSBDevice.setProductDescriptor("P5General");
  TinyUSBDevice.ClearStringSerialIndex();
  TinyUSBDevice.setVersion(p5general_bcd_usb);
  TinyUSBDevice.setDeviceVersion(p5general_bcd_device);
  TinyUSBDevice.setConfigurationAttribute(0x80);
  TinyUSBDevice.setConfigurationMaxPower(500);
}
