#pragma once

// The DualSense (CFI-ZCT1) identity PS5 output presents while a Mayflash
// MagicBoots S5 signs, and the console-facing half of that path: feature
// reads held until the S5 answers, and the composite's audio interfaces
// claimed and answered but never streamed. Descriptors, audio values and the
// request handling come from GP2040-CE (headers/drivers/ps5/PS5Descriptors.h
// and src/drivers/ps5/PS5Driver.cpp, from its PR #1727):
//   SPDX-License-Identifier: MIT
//   SPDX-FileCopyrightText: Copyright (c) 2024 OpenStickCommunity (gp2040-ce.info)
// The MIT permission notice is in third_party/licenses/GP2040-CE-LICENSE.
// Included from output_usb_control_runtime.h, inside the USB device stack.

#ifdef ENABLE_OUTPUT_PS5

#include "../../core/usb_device_lock.h"
#include "../auth/ps_auth_dongle_runtime.h"

#if defined(ADAPT_OUTPUT_USB_DEVICE) && !PS_AUTH_S5_PS5_PROVIDER
inline void ps5ServiceDualSenseProxy() {}
inline void ps5ServiceUsbIdentity() {}
#elif defined(ADAPT_OUTPUT_USB_DEVICE)
// Feature-unit volume ranges as a DualSense reports them:
// { entity, current, min, max, res }, little-endian 1/256 dB.
struct Ps5DualSenseAudioFeature {
  uint8_t entity;
  uint8_t cur[2];
  uint8_t min[2];
  uint8_t max[2];
  uint8_t res[2];
};
static constexpr Ps5DualSenseAudioFeature ps5_dualsense_audio_features[] = {
  {0x02, {0x47, 0xE6}, {0x80, 0x9C}, {0x00, 0xFF}, {0x00, 0x01}},
  {0x05, {0xCC, 0xFE}, {0xC0, 0xE8}, {0x00, 0x18}, {0xC0, 0x00}},
};
constexpr uint8_t kPs5DualSenseAudioFeatureCount =
    sizeof(ps5_dualsense_audio_features) / sizeof(ps5_dualsense_audio_features[0]);

static uint8_t ps5_ds_audio_alt[3] = {};
static uint8_t ps5_ds_audio_current[kPs5DualSenseAudioFeatureCount][2] = {};
static uint8_t ps5_ds_audio_pending = 0xFF;
alignas(4) static uint8_t ps5_ds_audio_buffer[8] = {};

static bool ps5_ds_proxy_pending = false;
static uint8_t ps5_ds_proxy_rhport = 0;
static uint32_t ps5_ds_proxy_since_ms = 0;
static tusb_control_request_t ps5_ds_proxy_request = {};
alignas(4) static uint8_t ps5_ds_proxy_buffer[64] = {};
constexpr uint32_t kPs5DualSenseProxyTimeoutMs = 1000;

static void ps5DualSenseResetAudio() {
  memset(ps5_ds_audio_alt, 0, sizeof(ps5_ds_audio_alt));
  for (uint8_t i = 0; i < kPs5DualSenseAudioFeatureCount; ++i) {
    memcpy(ps5_ds_audio_current[i], ps5_dualsense_audio_features[i].cur, 2);
  }
  ps5_ds_audio_pending = 0xFF;
}

static bool ps5DualSenseDriverActive() {
  return ps5_dualsense_identity_active &&
         get_effective_output_mode() == OUTPUT_PS5;
}

static void ps5DualSenseDriverInit() { ps5DualSenseResetAudio(); }

static void ps5DualSenseDriverReset(uint8_t) {
  if (ps5_ds_proxy_pending) {
    ps_auth_dongle_s5_proxy_cancel();
  }
  ps5_ds_proxy_pending = false;
  ps5DualSenseResetAudio();
}

// Claims the audio interfaces, every alternate setting and endpoint, so
// SET_CONFIGURATION and SET_INTERFACE succeed, and the HID interface so
// feature reads can wait for the S5.
static uint16_t ps5DualSenseDriverOpen(uint8_t rhport,
                                       const tusb_desc_interface_t* itf,
                                       uint16_t max_len) {
  if (!ps5DualSenseDriverActive()) return 0;
  if (itf->bInterfaceClass == TUSB_CLASS_HID) {
    return itf->bInterfaceNumber == PS5_DUALSENSE_HID_INTERFACE
        ? hidd_open(rhport, itf, max_len) : 0;
  }
  if (itf->bInterfaceClass != TUSB_CLASS_AUDIO) return 0;
  const uint8_t* p = reinterpret_cast<const uint8_t*>(itf);
  uint16_t len = tu_desc_len(p);
  while (len < max_len) {
    const uint8_t* next = p + tu_desc_len(p);
    const uint8_t type = tu_desc_type(next);
    if (type == TUSB_DESC_INTERFACE_ASSOCIATION) break;
    if (type == TUSB_DESC_INTERFACE &&
        reinterpret_cast<const tusb_desc_interface_t*>(next)->bInterfaceNumber !=
            itf->bInterfaceNumber) {
      break;
    }
    p = next;
    len = (uint16_t)(len + tu_desc_len(p));
  }
  return len;
}

// The console reads and writes volume during enumeration and auth, so the
// audio interfaces must answer rather than stall.
static bool ps5DualSenseAudioControl(uint8_t rhport, uint8_t stage,
                                     const tusb_control_request_t* request) {
  if (stage != CONTROL_STAGE_SETUP) {
    if (stage == CONTROL_STAGE_ACK && ps5_ds_audio_pending != 0xFF) {
      memcpy(ps5_ds_audio_current[ps5_ds_audio_pending], ps5_ds_audio_buffer, 2);
      ps5_ds_audio_pending = 0xFF;
    }
    return true;
  }
  const uint8_t itf = tu_u16_low(request->wIndex);
  if (request->bmRequestType_bit.type == TUSB_REQ_TYPE_STANDARD) {
    switch (request->bRequest) {
      case TUSB_REQ_SET_INTERFACE:
        if (itf < 3) ps5_ds_audio_alt[itf] = (uint8_t)tu_u16_low(request->wValue);
        return tud_control_status(rhport, request);
      case TUSB_REQ_GET_INTERFACE:
        ps5_ds_audio_buffer[0] = (itf < 3) ? ps5_ds_audio_alt[itf] : 0;
        return tud_control_xfer(rhport, request, ps5_ds_audio_buffer, 1);
      default:
        return false;
    }
  }
  if (request->bmRequestType_bit.type != TUSB_REQ_TYPE_CLASS) return false;

  int8_t index = -1;
  for (uint8_t i = 0; i < kPs5DualSenseAudioFeatureCount; ++i) {
    if (ps5_dualsense_audio_features[i].entity == tu_u16_high(request->wIndex)) {
      index = (int8_t)i;
    }
  }
  if (request->bmRequestType_bit.direction == TUSB_DIR_IN) {
    const uint8_t* value = nullptr;
    if (index >= 0) {
      switch (request->bRequest) {
        case 0x81: value = ps5_ds_audio_current[index]; break;            // GET_CUR
        case 0x82: value = ps5_dualsense_audio_features[index].min; break; // GET_MIN
        case 0x83: value = ps5_dualsense_audio_features[index].max; break; // GET_MAX
        case 0x84: value = ps5_dualsense_audio_features[index].res; break; // GET_RES
        default: break;
      }
    }
    if (value == nullptr) {
      memset(ps5_ds_audio_buffer, 0, 2);
    } else {
      memcpy(ps5_ds_audio_buffer, value, 2);
    }
    return tud_control_xfer(rhport, request, ps5_ds_audio_buffer,
                            tu_min16(request->wLength, 2));
  }
  // Host to device: accept and remember, so a later GET_CUR echoes it.
  memset(ps5_ds_audio_buffer, 0, sizeof(ps5_ds_audio_buffer));
  ps5_ds_audio_pending =
      (request->bRequest == 0x01 && index >= 0) ? (uint8_t)index : 0xFF;
  return tud_control_xfer(rhport, request, ps5_ds_audio_buffer,
                          tu_min16(request->wLength, sizeof(ps5_ds_audio_buffer)));
}

static bool ps5DualSenseControlTransfer(uint8_t rhport, uint8_t stage,
                                        const tusb_control_request_t* request) {
  if (!ps5DualSenseDriverActive()) return false;
  if (request->bmRequestType_bit.recipient == TUSB_REQ_RCPT_INTERFACE &&
      tu_u16_low(request->wIndex) != PS5_DUALSENSE_HID_INTERFACE) {
    return ps5DualSenseAudioControl(rhport, stage, request);
  }
  const bool isClass = request->bmRequestType_bit.type == TUSB_REQ_TYPE_CLASS;
  // A real DualSense stalls SET_IDLE; TinyUSB's HID class would accept it.
  if (isClass && request->bRequest == HID_REQ_CONTROL_SET_IDLE) return false;

  if (isClass && request->bRequest == HID_REQ_CONTROL_GET_REPORT &&
      tu_u16_high(request->wValue) == HID_REPORT_TYPE_FEATURE) {
    if (stage == CONTROL_STAGE_SETUP) {
      if (ps5_ds_proxy_pending) {
        // The console gave up on the last read and asked again.
        ps_auth_dongle_s5_proxy_cancel();
        ps5_ds_proxy_pending = false;
      }
      const uint16_t len = tu_min16(request->wLength, sizeof(ps5_ds_proxy_buffer));
      if (!ps_auth_dongle_s5_proxy_start(tu_u16_low(request->wValue), len)) {
        return false;  // stall: no S5 ready
      }
      ps5_ds_proxy_pending = true;
      ps5_ds_proxy_rhport = rhport;
      ps5_ds_proxy_request = *request;
      ps5_ds_proxy_since_ms = millis();
    }
    // No data yet: EP0 NAKs until ps5ServiceDualSenseProxy() answers.
    return true;
  }
  return hidd_control_xfer_cb(rhport, stage, request);
}

static const usbd_class_driver_t ps5_dualsense_driver = {
  .name = "PS5 DualSense",
  .init = ps5DualSenseDriverInit,
  .deinit = nullptr,
  .reset = ps5DualSenseDriverReset,
  .open = ps5DualSenseDriverOpen,
  .control_xfer_cb = ps5DualSenseControlTransfer,
  .xfer_cb = hidd_xfer_cb,
  .xfer_isr = nullptr,
  .sof = nullptr,
};

// Main loop: answer a held feature read once the S5 has.
inline void ps5ServiceDualSenseProxy() {
  if (!ps5_ds_proxy_pending) return;
  UsbDeviceLock lock;
  if (!ps5_ds_proxy_pending) return;
  uint16_t len = 0;
  const uint8_t result = ps_auth_dongle_s5_proxy_poll(ps5_ds_proxy_buffer, &len);
  if (result == PS_AUTH_S5_PROXY_PENDING &&
      millis() - ps5_ds_proxy_since_ms < kPs5DualSenseProxyTimeoutMs) {
    return;
  }
  ps5_ds_proxy_pending = false;
  if (result == PS_AUTH_S5_PROXY_READY && len > 0) {
    if (len > ps5_ds_proxy_request.wLength) len = ps5_ds_proxy_request.wLength;
    tud_control_xfer(ps5_ds_proxy_rhport, &ps5_ds_proxy_request,
                     ps5_ds_proxy_buffer, len);
    return;
  }
  if (result == PS_AUTH_S5_PROXY_PENDING) ps_auth_dongle_s5_proxy_cancel();
  usbd_edpt_stall(ps5_ds_proxy_rhport, 0x80);
}

// Rebuilds the configuration for one PS5 identity. Only while detached.
inline void ps5ApplyUsbIdentity(bool dualsense) {
  ps5_dualsense_identity_active = dualsense;
  TinyUSBDevice.clearConfiguration();
  if (dualsense) {
    TinyUSBDevice.setID(PS5_DUALSENSE_VENDOR_ID, PS5_DUALSENSE_PRODUCT_ID);
    TinyUSBDevice.setManufacturerDescriptor("Sony Interactive Entertainment");
    TinyUSBDevice.setProductDescriptor("DualSense Wireless Controller");
    TinyUSBDevice.setDeviceVersion(0x0100);
    TinyUSBDevice.setConfigurationAttribute(0xC0);
    usb_device_hid[0]->setReportDescriptor(
        ps5_dualsense_report_descriptor, sizeof(ps5_dualsense_report_descriptor));
  } else {
    TinyUSBDevice.setID(P5GENERAL_VENDOR_ID, P5GENERAL_PRODUCT_ID);
    TinyUSBDevice.setManufacturerDescriptor("Activtor");
    TinyUSBDevice.setProductDescriptor("P5General");
    TinyUSBDevice.setDeviceVersion(p5general_bcd_device);
    TinyUSBDevice.setConfigurationAttribute(0x80);
    usb_device_hid[0]->setReportDescriptor(
        p5general_report_descriptor, sizeof(p5general_report_descriptor));
  }
  TinyUSBDevice.setDeviceClass(0x00);
  TinyUSBDevice.setDeviceSubClass(0x00);
  TinyUSBDevice.setDeviceProtocol(0x00);
  TinyUSBDevice.setMaxPacketSize0(64);
  TinyUSBDevice.ClearStringSerialIndex();
  TinyUSBDevice.setVersion(p5general_bcd_usb);
  TinyUSBDevice.setConfigurationMaxPower(500);
  TinyUSBDevice.addInterface(*usb_device_hid[0]);
  ps_auth_dongle_ps5_identity_presented(dualsense);
}

// Main loop: present the DualSense while an S5 signs, P5General otherwise.
// Matches GP2040-CE PS5ModeDriver: hold initial console attach for up to 2.5 s
// (extended to 5.5 s while an S5 unlocks and remounts) so the console never
// enumerates P5General first, and hold 500 ms on any later hot-swap.
inline void ps5ServiceUsbIdentity() {
  constexpr uint32_t kPs5BootDecideMs = 2500;
  constexpr uint32_t kPs5BootDecideMaxMs = 5500;
  constexpr uint32_t kPs5IdentitySwitchDisconnectMs = 500;
  static bool initialConnectDone = false;
  static bool bootSawS5Init = false;
  static uint32_t bootDecideStartedMs = 0;
  static bool detached = false;
  static uint32_t detachedAtMs = 0;
  if (get_effective_output_mode() != OUTPUT_PS5 || !usb_device_hid[0]) {
    return;
  }
  const uint32_t nowMs = millis();
  const bool wanted = ps_auth_dongle_ps5_dualsense_identity();
  if (!initialConnectDone) {
    if (bootDecideStartedMs == 0) {
      bootDecideStartedMs = nowMs ? nowMs : 1u;
    }
    const uint8_t s5Phase = ps_auth_dongle_s5_phase();
    if (s5Phase >= 1 && s5Phase < 8) {
      bootSawS5Init = true;
    }
    const bool p5GeneralReady =
        !wanted && s5Phase == 0 &&
        ps_auth_dongle_has_provider_for_mode(OUTPUT_PS5);
    const uint32_t decideLimitMs =
        (bootSawS5Init && s5Phase != 9) ? kPs5BootDecideMaxMs : kPs5BootDecideMs;
    if (!wanted && !p5GeneralReady &&
        (uint32_t)(nowMs - bootDecideStartedMs) < decideLimitMs) {
      return;
    }
    UsbDeviceLock lock;
    if (wanted != ps5_dualsense_identity_active) {
      ps5ApplyUsbIdentity(wanted);
    }
    tud_connect();
    initialConnectDone = true;
    return;
  }
  if (detached) {
    if ((uint32_t)(nowMs - detachedAtMs) < kPs5IdentitySwitchDisconnectMs) return;
    UsbDeviceLock lock;
    tud_connect();
    detached = false;
    return;
  }
  if (wanted == ps5_dualsense_identity_active) return;
  UsbDeviceLock lock;
  tud_disconnect();
  ps5ApplyUsbIdentity(wanted);
  detached = true;
  detachedAtMs = nowMs;
}
#endif  // ADAPT_OUTPUT_USB_DEVICE

#endif  // ENABLE_OUTPUT_PS5
