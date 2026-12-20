#include "../../product_config.h"
#include "Input_UsbHost.h"

#include "../../core/hid_mapping_profiles.h"
#include "../../core/usb_poll_alignment.h"
#include "../../core/usb_latency_trace.h"
#include "input_usb/sonik_dinput_decoder.h"
#include "input_usb/steam_controller_input_decoder.h"

#if defined(ENABLE_USB_XINPUT_HOST) || defined(ENABLE_USB_XINPUT_AUTH_HOST)
#include "usb_xinput_host.h"
#endif

#ifdef ENABLE_INPUT_USB
#ifdef ENABLE_USB_BT_HCI
#include "../../core/bluetooth_bond_storage.h"
#endif

namespace {

#ifdef ENABLE_USB_BT_HCI
const char* bluetoothInputDeviceTypeName(uint8_t type) {
  switch (type) {
    case BLUETOOTH_CONTROLLER_TYPE_DUALSHOCK3: return "DualShock3";
    case BLUETOOTH_CONTROLLER_TYPE_DUALSHOCK4: return "DualShock4";
    case BLUETOOTH_CONTROLLER_TYPE_DUALSENSE: return "DualSense";
    case BLUETOOTH_CONTROLLER_TYPE_SWITCH_PRO: return "Switch Pro";
    case BLUETOOTH_CONTROLLER_TYPE_XBOX: return "Xbox Pad";
    case BLUETOOTH_CONTROLLER_TYPE_WII: return "Wii Remote";
    case BLUETOOTH_CONTROLLER_TYPE_WIIU_PRO: return "Wii U Pro";
    case BLUETOOTH_CONTROLLER_TYPE_8BITDO: return "8BitDo";
    case BLUETOOTH_CONTROLLER_TYPE_GENERIC: return "BT Pad";
    case BLUETOOTH_CONTROLLER_TYPE_UNKNOWN:
    default:
      return nullptr;
  }
}
#endif

const char* usbInputDeviceTypeName(uint8_t type) {
  switch (type) {
    case DEVICE_TYPE_PS3: return "DualShock3";
    case DEVICE_TYPE_PS4: return "DualShock4";
    case DEVICE_TYPE_PS5: return "DualSense";
    case DEVICE_TYPE_8BITDO: return "8BitDo";
    case DEVICE_TYPE_SWITCH: return "Switch Pro";
    case DEVICE_TYPE_XINPUT: return "XInput";
    case DEVICE_TYPE_XID: return "Xbox Classic";
    case DEVICE_TYPE_DUALSTICK:
    case DEVICE_TYPE_DIGITAL: return "Dinput";
    default: return "USB";
  }
}

const char* usbInputDeviceTypeName(const usb_input_device_t& device,
                                   uint8_t deviceIndex) {
#ifdef ENABLE_USB_BT_HCI
  if (device.bluetooth_controller_type != BLUETOOTH_CONTROLLER_TYPE_UNKNOWN) {
    const char* btName = bluetoothInputDeviceTypeName(device.bluetooth_controller_type);
    if (btName) {
      return btName;
    }
  }
#endif
  // Amazon Luna exposes distinct wired identities for its Xbox-compatible
  // XUSB and generic HID personalities. Keep the model visible on the OLED;
  // the suffix tells the user which personality the controller selected.
  if (device.vid == 0x1949 && device.pid == 0x041A) {
    return "Luna-X";
  }
  if (device.vid == 0x1949 && device.pid == 0x0419) {
    return "Luna-D";
  }
  if (device.vid == 0x0F0D && device.pid == 0x01C8) {
    return "OctaProPS5";
  }
  if (device.vid == 0x0F0D && device.pid == 0x01CA) {
    return "OctaProPS4";
  }
  if (device.vid == 0x0F0D && device.pid == 0x01CC) {
    return "OctaProPC";
  }
  if (device.vid == 0x054C && device.pid == 0x0DF2) {
    return "DS Edge";
  }
  if (device.vid == 0x057E && device.pid == 0x2069) {
    return "Switch 2 Pro";
  }
  if (device.vid == 0x057E && device.pid == 0x2019) {
    return "N64 NSO";
  }
  if (device.vid == 0x057E && device.pid == 0x2017) {
    return "SNES NSO";
  }
  if (device.vid == 0x057E && device.pid == 0x201E) {
    return "Genesis NSO";
  }
  if (device.vid == 0x054C && device.pid == 0x0CDA) {
    return "PS Classic";
  }
  if (device.vid == 0x0CA3 && device.pid == 0x0024) {
    return "Gen Mini";
  }
  if (const char* exactName = inputusb_device_display_name(deviceIndex)) {
    return exactName;
  }
  if (inputusb_device_is_wheel(deviceIndex)) {
    return device.report.CONFIG.DEVICE_TYPE == DEVICE_TYPE_XINPUT
        ? "XInput Whl"
        : "USB Wheel";
  }
  if (const char* exactName =
          inputusb_sonik_dinput_device_name(device.vid, device.pid)) {
    return exactName;
  }
  if (const char* exactName =
          inputusb_steam_controller_device_name(device.vid, device.pid)) {
    return exactName;
  }
#if defined(ENABLE_USB_XINPUT_HOST) || defined(ENABLE_USB_XINPUT_AUTH_HOST)
  if (device.report.CONFIG.DEVICE_TYPE == DEVICE_TYPE_XINPUT &&
      usb_xinput_host_type(device.dev_addr, device.instance) ==
          USB_XINPUT_HOST_XBOXONE) {
    return "XB One/S";
  }
#endif
  const uint8_t deviceType = device.report.CONFIG.DEVICE_TYPE;
  if (deviceType == DEVICE_TYPE_DUALSTICK ||
      deviceType == DEVICE_TYPE_DIGITAL) {
    (void)deviceIndex;
    return "Dinput";
  }
  return usbInputDeviceTypeName(deviceType);
}

constexpr uint8_t kUsbAxisCapabilityMain = 0x01;
constexpr uint8_t kUsbAxisCapabilityAux = 0x02;

uint8_t axisCapabilities(const usb_input_report_t& report) {
  uint8_t capabilities = 0;
  if (report.LX.precision != 0 || report.LY.precision != 0) {
    capabilities |= kUsbAxisCapabilityMain;
  }
  if (report.RX.precision != 0 || report.RY.precision != 0) {
    capabilities |= kUsbAxisCapabilityAux;
  }
  return capabilities;
}

// `published` is the report the poll copied once from core1 (D1-01); host
// harnesses that hold the device themselves leave it out.
void copyDeviceReportToFrame(controller_state_t& frame,
                             const usb_input_device_t& device,
                             uint8_t axisCapabilitiesMask,
                             const usb_input_report_t* published = nullptr) {
  const usb_input_report_t& report =
      published != nullptr ? *published : device.report;
  frame.PAD_U = report.PAD_U;
  frame.PAD_D = report.PAD_D;
  frame.PAD_L = report.PAD_L;
  frame.PAD_R = report.PAD_R;
  frame.A   = report.A;
  frame.B   = report.B;
  frame.X   = report.X;
  frame.Y   = report.Y;
  frame.L1  = report.L1;
  frame.R1  = report.R1;
  frame.L2  = report.L2;
  frame.R2  = report.R2;
  frame.L3  = report.L3;
  frame.R3  = report.R3;
  frame.SELECT = report.SELECT;
  frame.START  = report.START;
  frame.HOME   = report.HOME;
  frame.CAPTURE = report.CAPTURE;
  frame.touch[0] = report.touch[0];
  frame.touch[1] = report.touch[1];
  frame.EXTRA = 0;
  if (device.vid == 0x057E && device.pid == 0x2069) {
    // Switch 2: reserved input bits are C, GL, and GR. Keep C available in
    // the neutral frame even though the compact OLED only draws GL/GR.
    frame.EXTRA = static_cast<uint16_t>(
        ((report.reserved_btns & 0x01u) ? 0x02u : 0u) |
        ((report.reserved_btns & 0x02u) ? 0x04u : 0u) |
        ((report.reserved_btns & 0x04u) ? 0x08u : 0u));
  } else {
    // Generic learned HID destinations 14..18 follow the canonical neutral
    // extras order: C, Z, spare, GL, GR.
    frame.EXTRA = static_cast<uint16_t>(
        ((report.reserved_btns & 0x01u) ? 0x02u : 0u) |
        ((report.reserved_btns & 0x02u) ? 0x10u : 0u) |
        ((report.reserved_btns & 0x04u) ? 0x01u : 0u) |
        ((report.reserved_btns & 0x08u) ? 0x04u : 0u) |
        ((report.reserved_btns & 0x10u) ? 0x08u : 0u));
  }
  frame.HAS_BTN_SELECT = 1;
  frame.HAS_BTN_START = 1;
  frame.HAS_BTN_HOME = report.CONFIG.HAS_BTN_HOME;

  // bring input axis to 16 bits
  frame.LX = inputusb_convertAnalogPrecision(report.LX, AXIS_16BITS);
  frame.LY = inputusb_convertAnalogPrecision(report.LY, AXIS_16BITS);
  frame.RX = inputusb_convertAnalogPrecision(report.RX, AXIS_16BITS);
  frame.RY = inputusb_convertAnalogPrecision(report.RY, AXIS_16BITS);
  frame.HAS_ANALOG_STICK_MAIN =
      (axisCapabilitiesMask & kUsbAxisCapabilityMain) != 0;
  frame.HAS_ANALOG_STICK_AUX =
      (axisCapabilitiesMask & kUsbAxisCapabilityAux) != 0;

  bool hasAnalogTriggerSources = report.CONFIG.HAS_ANALOG_TRIGGERS;
#if defined(ADAPT_CAP_ARCADE_MAPPING_SESSION)
  // DB15 has digital trigger lines even when a generic HID decoder forgot to
  // publish the optional capability bit. Precision is assigned only when a
  // real trigger axis was decoded, so it is a safe product-local fallback.
  hasAnalogTriggerSources = hasAnalogTriggerSources ||
      report.ANALOG_L2.precision != 0 ||
      report.ANALOG_R2.precision != 0;
#endif
  if (hasAnalogTriggerSources) {
    frame.HAS_ANALOG_TRIGGERS = true;
    frame.ANALOG_L2 = static_cast<uint8_t>(inputusb_convertAnalogPrecision(
        report.ANALOG_L2, AXIS_8BITS));
    frame.ANALOG_R2 = static_cast<uint8_t>(inputusb_convertAnalogPrecision(
        report.ANALOG_R2, AXIS_8BITS));
  } else {
    frame.HAS_ANALOG_TRIGGERS = false;
    frame.ANALOG_L2 = 0;
    frame.ANALOG_R2 = 0;
  }

  if (report.CONFIG.HAS_ANALOG_MAIN_BUTTONS) {
    frame.HAS_ANALOG_MAIN_BUTTONS = true;
    frame.ANALOG_A = report.ANALOG_A;
    frame.ANALOG_B = report.ANALOG_B;
    frame.ANALOG_X = report.ANALOG_X;
    frame.ANALOG_Y = report.ANALOG_Y;
    frame.ANALOG_L1 = report.ANALOG_L1;
    frame.ANALOG_R1 = report.ANALOG_R1;
  } else {
    frame.HAS_ANALOG_MAIN_BUTTONS = false;
  }

  if (report.CONFIG.HAS_ANALOG_DPAD) {
    frame.HAS_ANALOG_DPAD = true;
    frame.ANALOG_PAD_U = report.ANALOG_PAD_U;
    frame.ANALOG_PAD_D = report.ANALOG_PAD_D;
    frame.ANALOG_PAD_L = report.ANALOG_PAD_L;
    frame.ANALOG_PAD_R = report.ANALOG_PAD_R;
  } else {
    frame.HAS_ANALOG_DPAD = false;
  }
}

}  // namespace

bool RZInputUsbHost::poll() {
  input_usb_loop();

  beginPollCycle();

  for (uint8_t port = 0; port < inputPortCount(); ++port) {
    if (port >= MAX_USB_DEVICES || port >= MAX_USB_OUT)
      break;

    uint8_t i = port;
    uint8_t device_index = port;

    usb_input_device_t* device = get_usb_device(device_index);

    input_usb_set_rumble(device_index, rumble_left[port], rumble_right[port]);

    // Core1 rewrites device->report in place. Copy it once, whole, and use
    // only that copy to compare, build the frame and record what was
    // published: reading the live report three times let a write between the
    // frame build and the record leave the frame stale until the pad sent a
    // different report. A copy that overlapped a write is retried on the
    // next pass.
    usb_input_report_t report;
    uint32_t mappingRevision = 0;
    if (!inputusb_copy_device_report(device_index, &report,
                                     &mappingRevision)) {
      continue;
    }

    controller_state_t& frame = inputFrame(i);
    const bool connectionChanged = frame.connected != device->connected;
    const bool reportChanged =
        memcmp(&usb_host_last_report_list[device_index], &report, sizeof(report)) != 0;
    const bool mappingChanged =
        usb_host_last_mapping_revision[device_index] != mappingRevision;
    const char* liveTypeName =
        device->connected
            ? usbInputDeviceTypeName(*device, device_index)
            : nullptr;
    const bool typeNameChanged =
        liveTypeName != nullptr &&
        strncmp(frame.controller_type_name, liveTypeName,
                sizeof(frame.controller_type_name)) != 0;
    if (reportChanged && device->connected) {
      usbPollAlignmentNoteInputObserved(port);
    }

    if (connectionChanged || reportChanged || mappingChanged ||
        typeNameChanged) {
      setInputFrameConnected(frame, device->connected);
      if (!device->connected) {
        usb_host_axis_capabilities[device_index] = 0;
      } else if (connectionChanged || mappingChanged) {
        usb_host_axis_capabilities[device_index] =
            axisCapabilities(report);
      } else {
        // Axis presence comes from the mounted descriptor/mapping and is
        // stable for that device lifetime. Generic HID reports are produced
        // on the USB core while the neutral frame is consumed on the main
        // core, so a reader can briefly observe a partially published report.
        // Never let that transient downgrade a dual-stick pad to one stick.
        usb_host_axis_capabilities[device_index] |=
            axisCapabilities(report);
      }
      resetState(i);

      if (device->connected) {
        setInputFrameTypeName(frame, liveTypeName);
      } else {
        clearInputFrameTypeName(frame);
      }

      //if (usb_host_last_report_list[device_index].CONFIG.DEVICE_TYPE != device->report.CONFIG.DEVICE_TYPE) { } // type changed
      switch(report.CONFIG.DEVICE_TYPE) {
        case DEVICE_TYPE_DIGITAL:
        {
          break;
        }
        case DEVICE_TYPE_DUALSTICK:
        {
          break;
        }
      }
      //        switch (device->report.CONFIG.FACE_BUTTONS_LAYOUT) {
      //          case FACE_BUTTONS_4: strcpy(face_btn_layout, "FACE_BUTTONS_4"); break;
      //          case FACE_BUTTONS_6: strcpy(face_btn_layout, "FACE_BUTTONS_6"); break;
      //          default:             strcpy(face_btn_layout, "ERROR"); break;
      //        }

      copyDeviceReportToFrame(
          frame, *device, usb_host_axis_capabilities[device_index], &report);
      if (reportChanged && device->connected) {
        usbLatencyTraceNoteNeutralCommit(port);
      }

      setUpdated(i);
      memcpy(&usb_host_last_report_list[device_index], &report, sizeof(report));
      usb_host_last_mapping_revision[device_index] = mappingRevision;
    } // end if state changed

  } // end port loop

  return endPollCycle();
}
#endif
