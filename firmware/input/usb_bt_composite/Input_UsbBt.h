#pragma once

#include "../../product_config.h"

#ifdef ENABLE_INPUT_USB_BT

#include "../base/RZInputModule.h"
#include "../esp32_spi/Input_Esp32Spi.h"
#include "../usb_host/Input_UsbHost.h"
#include "usb_bt_slot_allocator.h"
#include "usb_bt_output_routing.h"

struct UsbBtPlayerInfo {
  bool connected;
  UsbBtInputSource source;
  uint8_t source_slot;
  uint8_t device_type;
  uint8_t battery_percent;
  uint16_t vid;
  uint16_t pid;
  char type_name[16];
};

UsbBtSlotOwner usbBtLogicalPlayerOwner(uint8_t logical_player);
bool usbBtGetPlayerInfo(uint8_t logical_player, UsbBtPlayerInfo* info);
uint8_t usbBtPlayerRumbleMotorCount(uint8_t logical_player);
bool usbBtPlayerSupportsRgbLed(uint8_t logical_player);
bool usbBtPlayerHasSavedDinputMapping(uint8_t logical_player);
bool usbBtPlayerCanMapDinput(uint8_t logical_player);
bool usbBtCapturePlayerDinputMapping(
    uint8_t logical_player, usb_hid_mapping_target_t* target);
bool usbBtResetCapturedDinputMapping(
    const usb_hid_mapping_target_t* target);
bool usbBtPrepareCapturedDinputRemap(
    const usb_hid_mapping_target_t* target);

class RZInputUsbBt : public RZInputModule {
public:
  RZInputUsbBt();

  const char* getUsbId() override;
  void configureBcdDeviceVersion() override;
  const char* getDescription() override;
  void setup() override;
  void setup2() override;
  bool poll() override;
  void afterOutputFrameSent(bool polled, bool updated) override;

private:
  RZInputUsbHost usb_input_;
  RZInputEsp32Spi bluetooth_input_;
  UsbBtSlotAllocator allocator_;
  controller_state_t usb_frames_[MAX_USB_OUT] = {};
  controller_state_t bluetooth_frames_[MAX_USB_OUT] = {};
  bool bluetooth_updated_pending_ = false;

  void captureSourceFrames(controller_state_t (&destination)[MAX_USB_OUT]);
  void restoreSourceFrames(const controller_state_t (&source)[MAX_USB_OUT]);
  uint8_t connectedMask(const controller_state_t (&source)[MAX_USB_OUT]) const;
  void routeLogicalRumbleToSource(UsbBtInputSource source,
                                  const uint8_t (&logical_left)[MAX_USB_OUT],
                                  const uint8_t (&logical_right)[MAX_USB_OUT]);
  void buildAggregateFrames(controller_state_t (&aggregate)[MAX_USB_OUT]) const;
  void joinJoyconHalves(controller_state_t (&aggregate)[MAX_USB_OUT],
                        const Esp32SpiRuntimeStatus& bluetoothStatus);
};

#endif
