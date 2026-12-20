/*
 * SPDX-License-Identifier: MIT
 * SPDX-FileCopyrightText: Copyright (c) 2024 OpenStickCommunity (gp2040-ce.info)
 * SPDX-FileCopyrightText: Copyright (c) 2026 amccomb
 *
 * Ported into Reflex Adapt from the GP2040-CE XInput host implementation.
 */

#include "../../product_config.h"

#include "usb_xinput_host.h"
#include "usb_xbox_wireless_adapter.h"

bool usb_xinput_host_is_xbox_wireless_adapter(uint16_t vid, uint16_t pid) {
  if (vid != 0x045E) return false;
  return pid == 0x02E6 || pid == 0x02FE ||
         pid == 0x02F9 || pid == 0x091E;
}

#if (defined(ENABLE_USB_XINPUT_HOST) || defined(ENABLE_USB_XINPUT_AUTH_HOST)) && \
    (defined(ENABLE_INPUT_USB) || defined(ENABLE_USB_AUTH_SIDECAR))

#include <string.h>
#include <hardware/timer.h>
#include <host/usbh.h>
#include <host/usbh_pvt.h>

#include "../../output/auth/xbone_auth_passthrough.h"
#include "xboxone_host_init_packets.h"
#ifdef ENABLE_USB_XINPUT_HOST
#include "../../output/xboxone/xgip_protocol.h"
#include "../../output/xboxone/xboxone_report_codec.h"
#endif
#ifdef ENABLE_INPUT_USB
#include "input_usb/input_usb.h"
#endif
#include "input_usb/usb_host_input_retry.h"
#include "input_usb/xusb_wireless_report.h"
#ifdef ENABLE_XUSB_RECEIVER_COMPARE
#include <Arduino.h>
#include "input_usb/xusb_receiver_compare.h"
#endif

namespace {

constexpr uint8_t kGipRumbleCommand = 0x09;

bool receiverLoaderOwnsUsbBus() {
#ifdef ENABLE_XBOX_WIRELESS_ADAPTER_FIRMWARE_LAB
  return usb_xbox_wireless_adapter_bus_exclusive();
#else
  return false;
#endif
}

enum Switch2OutPurpose : uint8_t {
  SWITCH2_OUT_NONE = 0,
  SWITCH2_OUT_WAKE,
  SWITCH2_OUT_FEEDBACK_INIT,
  SWITCH2_OUT_RUMBLE,
};

struct UsbXInputHostInterface {
  uint8_t itf_num;
  uint8_t ep_in;
  uint8_t ep_out;
  uint8_t type;
  uint8_t subtype;
  uint16_t ep_in_size;
  uint16_t ep_out_size;
  uint8_t ep_in_buf[CFG_TUH_REFLEX_XINPUT_EPIN_BUFSIZE];
  uint8_t ep_out_buf[CFG_TUH_REFLEX_XINPUT_EPOUT_BUFSIZE];
  tusb_control_request_t magic_request;
  tuh_xfer_t magic_xfer;
  uint8_t magic_buf[20];
  uint8_t magic_attempts;
  bool magic_pending;
  bool magic_done;
  uint32_t magic_retry_after_us;
  bool configured;
  bool auth_receive_paused;
  bool adapter_loader_receive_paused;
  bool xboxone_audio_disable_pending;
  bool xboxone_audio_disable_inflight;
  uint32_t xboxone_audio_disable_after_us;
  bool wireless_presence_pending;
#ifdef ENABLE_XUSB_PERIODIC_PRESENCE
  uint32_t wireless_presence_last_us;
#endif
  uint8_t switch2_wake_command;
  uint8_t switch2_wake_attempts;
  bool switch2_wake_pending;
  bool switch2_wake_done;
  bool switch2_wake_failed;
  uint32_t switch2_next_wake_us;
  uint8_t switch2_feedback_init_step;
  uint8_t switch2_rumble_sequence;
  Switch2OutPurpose switch2_out_purpose;
  uint8_t switch2_rumble_left_inflight;
  uint8_t switch2_rumble_right_inflight;
};

struct UsbXInputHostDevice {
  uint8_t inst_count;
  UsbXInputHostInterface instances[CFG_TUH_REFLEX_XINPUT];
};

#ifdef ENABLE_USB_XINPUT_HOST
struct XgipQueuedReport {
  uint8_t data[64];
  uint16_t len;
};

struct XgipInputInitState {
  XGIPProtocol incoming;
  XgipQueuedReport queue[12];
  uint8_t queue_head;
  uint8_t queue_tail;
  uint8_t rumble_sequence;
  uint8_t init_sequence;
  bool descriptor_requested;
  bool ready;
};
constexpr uint8_t kXgipInitQueueSize = 12;
#endif

UsbXInputHostDevice devices[CFG_TUH_DEVICE_MAX] = {};
UsbXInputHostStatus status = {};
#ifdef ENABLE_USB_XINPUT_HOST
XgipInputInitState xgipStates[CFG_TUH_DEVICE_MAX][CFG_TUH_REFLEX_XINPUT];
#endif

UsbXInputHostDevice* getDevice(uint8_t devAddr) {
  if (devAddr == 0 || devAddr > CFG_TUH_DEVICE_MAX) {
    return nullptr;
  }
  return &devices[devAddr - 1];
}

UsbXInputHostInterface* getInstance(uint8_t devAddr, uint8_t instance) {
  UsbXInputHostDevice* dev = getDevice(devAddr);
  if (!dev || instance >= CFG_TUH_REFLEX_XINPUT) {
    return nullptr;
  }
  return &dev->instances[instance];
}

uint8_t instanceByItf(uint8_t devAddr, uint8_t itfNum) {
  UsbXInputHostDevice* dev = getDevice(devAddr);
  if (!dev) {
    return 0xFF;
  }
  for (uint8_t i = 0; i < CFG_TUH_REFLEX_XINPUT; ++i) {
    if (dev->instances[i].itf_num == itfNum) {
      return i;
    }
  }
  return 0xFF;
}

uint8_t instanceByEp(uint8_t devAddr, uint8_t epAddr) {
  UsbXInputHostDevice* dev = getDevice(devAddr);
  if (!dev) {
    return 0xFF;
  }
  for (uint8_t i = 0; i < CFG_TUH_REFLEX_XINPUT; ++i) {
    UsbXInputHostInterface& itf = dev->instances[i];
    if (itf.ep_in == epAddr || itf.ep_out == epAddr) {
      return i;
    }
  }
  return 0xFF;
}

void captureVidPid(uint8_t devAddr) {
  uint16_t vid = 0;
  uint16_t pid = 0;
  if (tuh_vid_pid_get(devAddr, &vid, &pid)) {
    status.vid = vid;
    status.pid = pid;
  }
}

UsbXInputHostProbe* beginProbe(uint8_t devAddr,
                               const tusb_desc_interface_t* descItf) {
  const uint8_t index = status.probe_history_next;
  status.probe_history_next =
      static_cast<uint8_t>((index + 1u) % USB_XINPUT_HOST_PROBE_HISTORY);
  if (status.probe_history_count < USB_XINPUT_HOST_PROBE_HISTORY) {
    status.probe_history_count++;
  }
  UsbXInputHostProbe& probe = status.probe_history[index];
  memset(&probe, 0, sizeof(probe));
  probe.dev_addr = devAddr;
  if (descItf != nullptr) {
    probe.itf_num = descItf->bInterfaceNumber;
    probe.cls = descItf->bInterfaceClass;
    probe.subclass = descItf->bInterfaceSubClass;
    probe.protocol = descItf->bInterfaceProtocol;
    probe.endpoints = descItf->bNumEndpoints;
  }
  tuh_vid_pid_get(devAddr, &probe.vid, &probe.pid);
  return &probe;
}

void failProbe(UsbXInputHostProbe* probe, uint8_t error) {
  if (probe != nullptr) {
    probe->result = error;
  }
  status.open_fail_count++;
  status.last_open_error = error;
}

bool isXboxOneInterface(const tusb_desc_interface_t* descItf) {
  return descItf &&
         descItf->bInterfaceClass == TUSB_CLASS_VENDOR_SPECIFIC &&
         descItf->bInterfaceSubClass == 0x47 &&
         descItf->bInterfaceProtocol == 0xD0 &&
         descItf->bNumEndpoints >= 2;
}

constexpr uint32_t kSwitch2WakeDelayUs = 20000;
constexpr uint8_t kSwitch2WakeCommandCount = 5;

const uint8_t kSwitch2Wake0[] = {
    0x03, 0x91, 0x00, 0x0D, 0x00, 0x08, 0x00, 0x00,
    0x01, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
const uint8_t kSwitch2Wake1[] = {
    0x07, 0x91, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00};
const uint8_t kSwitch2Wake2[] = {
    0x16, 0x91, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00};
const uint8_t kSwitch2Wake3[] = {
    0x03, 0x91, 0x00, 0x0A, 0x00, 0x04, 0x00, 0x00,
    0x09, 0x00, 0x00, 0x00};
const uint8_t kSwitch2Wake4[] = {
    0x09, 0x91, 0x00, 0x07, 0x00, 0x08, 0x00, 0x00,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};

// A wake command that keeps failing restarts the whole sequence a second
// later instead of leaving the pad mounted and silent until it is
// replugged; hub recovery skips it because it is enumerated
// (usb_host_input_retry.h).
void scheduleSwitch2WakeRetry(UsbXInputHostInterface& itf,
                              uint32_t nowUs) {
  const usb_host_input_retry::Switch2WakeRetry retry =
      usb_host_input_retry::switch2WakeRetryAfterFailure(
          itf.switch2_wake_attempts);
  if (retry.restart_sequence) {
    itf.switch2_wake_attempts = 0;
    itf.switch2_wake_command = 0;
  }
  itf.switch2_next_wake_us = nowUs + retry.delay_us;
}

// Current SDL Switch 2 initialization needed before HD-rumble output. Keep
// this separate from the proven five-packet input wake sequence so feedback
// setup cannot regress controller enumeration or report selection. The first
// command is repeated intentionally: SDL sends it immediately before enabling
// the feature mask, while the input wake path sent it earlier in a different
// order. The tail exposes GL/GR, reselects Reflex's hardware-verified 0x09
// report layout, and restarts output after rumble has been enabled. SDL uses
// its own 0x05 input layout here; changing Reflex to that layout would move
// every button/stick field and regress the already-verified decoder.
const uint8_t kSwitch2FeedbackInitPre[] = {
    0x07, 0x91, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00};
const uint8_t kSwitch2FeedbackInit0[] = {
    0x0C, 0x91, 0x00, 0x02, 0x00, 0x04, 0x00, 0x00,
    0x27, 0x00, 0x00, 0x00};
const uint8_t kSwitch2FeedbackInit1[] = {
    0x11, 0x91, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00};
const uint8_t kSwitch2FeedbackInit2[] = {
    0x0A, 0x91, 0x00, 0x08, 0x00, 0x14, 0x00, 0x00,
    0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0x35, 0x00, 0x46, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00};
const uint8_t kSwitch2FeedbackInit3[] = {
    0x0C, 0x91, 0x00, 0x04, 0x00, 0x04, 0x00, 0x00,
    0x27, 0x00, 0x00, 0x00};
const uint8_t kSwitch2FeedbackInit4[] = {
    0x01, 0x91, 0x00, 0x0C, 0x00, 0x00, 0x00, 0x00};
const uint8_t kSwitch2FeedbackInit5[] = {
    0x01, 0x91, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00};
const uint8_t kSwitch2FeedbackInitGrip[] = {
    0x08, 0x91, 0x00, 0x02, 0x00, 0x04, 0x00, 0x00,
    0x01, 0x00, 0x00, 0x00};
const uint8_t kSwitch2FeedbackInitReportFormat[] = {
    0x03, 0x91, 0x00, 0x0A, 0x00, 0x04, 0x00, 0x00,
    0x09, 0x00, 0x00, 0x00};
const uint8_t kSwitch2FeedbackInitStartOutput[] = {
    0x03, 0x91, 0x00, 0x0D, 0x00, 0x08, 0x00, 0x00,
    0x01, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
constexpr uint8_t kSwitch2FeedbackInitCount = 10;

bool switch2FeedbackInitCommand(uint8_t index, const uint8_t** data,
                                uint16_t* len) {
  if (data == nullptr || len == nullptr) return false;
  switch (index) {
    case 0:
      *data = kSwitch2FeedbackInitPre;
      *len = sizeof(kSwitch2FeedbackInitPre);
      return true;
    case 1:
      *data = kSwitch2FeedbackInit0;
      *len = sizeof(kSwitch2FeedbackInit0);
      return true;
    case 2:
      *data = kSwitch2FeedbackInit1;
      *len = sizeof(kSwitch2FeedbackInit1);
      return true;
    case 3:
      *data = kSwitch2FeedbackInit2;
      *len = sizeof(kSwitch2FeedbackInit2);
      return true;
    case 4:
      *data = kSwitch2FeedbackInit3;
      *len = sizeof(kSwitch2FeedbackInit3);
      return true;
    case 5:
      *data = kSwitch2FeedbackInit4;
      *len = sizeof(kSwitch2FeedbackInit4);
      return true;
    case 6:
      *data = kSwitch2FeedbackInit5;
      *len = sizeof(kSwitch2FeedbackInit5);
      return true;
    case 7:
      *data = kSwitch2FeedbackInitGrip;
      *len = sizeof(kSwitch2FeedbackInitGrip);
      return true;
    case 8:
      *data = kSwitch2FeedbackInitReportFormat;
      *len = sizeof(kSwitch2FeedbackInitReportFormat);
      return true;
    case 9:
      *data = kSwitch2FeedbackInitStartOutput;
      *len = sizeof(kSwitch2FeedbackInitStartOutput);
      return true;
    default:
      return false;
  }
}

void encodeSwitch2HdRumble(uint16_t highFreq, uint16_t highAmp,
                           uint16_t lowFreq, uint16_t lowAmp,
                           uint8_t rumble[5]) {
  rumble[0] = static_cast<uint8_t>(highFreq);
  rumble[1] = static_cast<uint8_t>(
      ((highAmp >> 4) & 0xFCu) | ((highFreq >> 8) & 0x03u));
  rumble[2] = static_cast<uint8_t>((highAmp >> 12) | (lowFreq << 4));
  rumble[3] = static_cast<uint8_t>(
      (lowAmp & 0xC0u) | ((lowFreq >> 4) & 0x3Fu));
  rumble[4] = static_cast<uint8_t>(lowAmp >> 8);
}

bool switch2WakeCommand(uint8_t index, const uint8_t** data, uint16_t* len) {
  if (data == nullptr || len == nullptr) {
    return false;
  }
  switch (index) {
    case 0:
      *data = kSwitch2Wake0;
      *len = sizeof(kSwitch2Wake0);
      return true;
    case 1:
      *data = kSwitch2Wake1;
      *len = sizeof(kSwitch2Wake1);
      return true;
    case 2:
      *data = kSwitch2Wake2;
      *len = sizeof(kSwitch2Wake2);
      return true;
    case 3:
      *data = kSwitch2Wake3;
      *len = sizeof(kSwitch2Wake3);
      return true;
    case 4:
      *data = kSwitch2Wake4;
      *len = sizeof(kSwitch2Wake4);
      return true;
    default:
      return false;
  }
}

bool isSwitch2Interface(uint8_t devAddr,
                        const tusb_desc_interface_t* descItf) {
  uint16_t vid = 0;
  uint16_t pid = 0;
  return descItf != nullptr &&
         tuh_vid_pid_get(devAddr, &vid, &pid) &&
         vid == 0x057E && pid == 0x2069 &&
         descItf->bInterfaceNumber == 1 &&
         descItf->bInterfaceClass == TUSB_CLASS_VENDOR_SPECIFIC &&
         descItf->bInterfaceSubClass == 0x00 &&
         descItf->bInterfaceProtocol == 0x00 &&
         descItf->bNumEndpoints >= 2;
}

bool isXboxClassicInterface(const tusb_desc_interface_t* descItf) {
  return descItf &&
         descItf->bInterfaceClass == 0x58 &&
         descItf->bInterfaceSubClass == 0x42 &&
         descItf->bInterfaceProtocol == 0x00 &&
         descItf->bNumEndpoints >= 2;
}

#ifdef ENABLE_USB_XINPUT_HOST
XgipInputInitState* getXgipState(uint8_t devAddr, uint8_t instance) {
  if (devAddr == 0 || devAddr > CFG_TUH_DEVICE_MAX ||
      instance >= CFG_TUH_REFLEX_XINPUT) {
    return nullptr;
  }
  return &xgipStates[devAddr - 1][instance];
}

void resetXgipState(uint8_t devAddr, uint8_t instance) {
  XgipInputInitState* state = getXgipState(devAddr, instance);
  if (!state) {
    return;
  }
  state->incoming.reset();
  memset(state->queue, 0, sizeof(state->queue));
  state->queue_head = 0;
  state->queue_tail = 0;
  state->rumble_sequence = 0;
  state->init_sequence = 0;
  state->descriptor_requested = false;
  state->ready = false;
}

bool xgipQueueEmpty(const XgipInputInitState& state) {
  return state.queue_head == state.queue_tail;
}

bool queueXgipReport(XgipInputInitState& state, const uint8_t* report,
                     uint16_t len) {
  const uint8_t next = static_cast<uint8_t>(
      (state.queue_head + 1) % kXgipInitQueueSize);
  if (report == nullptr || len == 0 || len > sizeof(state.queue[0].data) ||
      next == state.queue_tail) {
    status.xgip_init_queue_drop_count++;
    return false;
  }
  memcpy(state.queue[state.queue_head].data, report, len);
  state.queue[state.queue_head].len = len;
  state.queue_head = next;
  status.xgip_init_queue_count++;
  return true;
}

bool queueSimpleXgip(XgipInputInitState& state, uint8_t command,
                     uint8_t sequence, bool internal, const uint8_t* payload,
                     uint8_t payload_len) {
  uint8_t report[64] = {};
  if (payload_len > sizeof(report) - 4) {
    return false;
  }
  report[0] = command;
  report[1] = internal ? 0x20 : 0x00;
  report[2] = sequence;
  report[3] = payload_len;
  if (payload_len != 0 && payload != nullptr) {
    memcpy(report + 4, payload, payload_len);
  }
  return queueXgipReport(state, report,
                         static_cast<uint16_t>(4u + payload_len));
}

bool queueXboxOneStartupPackets(XgipInputInitState& state, uint8_t devAddr) {
  uint16_t vid = 0;
  uint16_t pid = 0;
  if (!tuh_vid_pid_get(devAddr, &vid, &pid)) {
    return false;
  }
  const uint8_t packetCount = xboxone_host_init::packetCount(vid, pid);
  for (uint8_t ordinal = 0; ordinal < packetCount; ++ordinal) {
    uint8_t report[64] = {};
    uint8_t len = 0;
    if (!xboxone_host_init::packetAt(
            vid, pid, ordinal, state.init_sequence++, report, sizeof(report),
            &len) ||
        !queueXgipReport(state, report, len)) {
      return false;
    }
  }
  return true;
}

void processXgipInputPacket(uint8_t devAddr, uint8_t instance,
                            const uint8_t* report, uint16_t len) {
  XgipInputInitState* state = getXgipState(devAddr, instance);
  if (!state || report == nullptr || len < sizeof(GipHeader)) {
    return;
  }

  state->incoming.parse(report, len);
  if (!state->incoming.validate()) {
    return;
  }
  if (state->incoming.ackRequired()) {
    queueXgipReport(*state, state->incoming.generateAckPacket(),
                    state->incoming.getPacketLength());
    status.xgip_ack_count++;
  }

  if (state->incoming.getCommand() == GIP_ANNOUNCE &&
      !state->descriptor_requested) {
    queueSimpleXgip(*state, GIP_DEVICE_DESCRIPTOR, 1, true, nullptr, 0);
    state->descriptor_requested = true;
    return;
  }

  const bool completeDescriptor =
      state->incoming.getCommand() == GIP_DEVICE_DESCRIPTOR &&
      (!state->incoming.getChunked() || state->incoming.endOfChunk());
  if (!completeDescriptor || state->ready) {
    return;
  }

  static const uint8_t powerOn[] = {
      0x06, 0x62, 0x45, 0xB8, 0x77, 0x26, 0x2C, 0x55,
      0x53, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1F};
  static const uint8_t powerOnSingle[] = {0x00};
  static const uint8_t ledOn[] = {0x00, 0x01, 0x14};
  queueSimpleXgip(*state, GIP_POWER_MODE_DEVICE_CONFIG, 2, true,
                  powerOn, sizeof(powerOn));
  queueSimpleXgip(*state, GIP_POWER_MODE_DEVICE_CONFIG, 3, true,
                  powerOnSingle, sizeof(powerOnSingle));
  queueSimpleXgip(*state, GIP_CMD_LED_ON, 1, false, ledOn, sizeof(ledOn));
  state->ready = true;
}
#endif

bool isXbox360Interface(const tusb_desc_interface_t* descItf) {
  return descItf &&
         descItf->bInterfaceClass == TUSB_CLASS_VENDOR_SPECIFIC &&
         descItf->bInterfaceSubClass == 0x5D &&
         descItf->bInterfaceProtocol == 0x01 &&
         descItf->bNumEndpoints >= 2;
}

bool isXbox360WirelessDataInterface(
    const tusb_desc_interface_t* descItf) {
  // Xbox 360 receivers expose one 0x81 controller-data interface and one
  // 0x82 headset interface per wireless slot. Claim only the data halves.
  return descItf &&
         descItf->bInterfaceClass == TUSB_CLASS_VENDOR_SPECIFIC &&
         descItf->bInterfaceSubClass == 0x5D &&
         descItf->bInterfaceProtocol == 0x81 &&
         descItf->bNumEndpoints >= 2;
}

bool queueReceive(uint8_t devAddr, uint8_t instance) {
  UsbXInputHostInterface* itf = getInstance(devAddr, instance);
  if (!itf || itf->ep_in == 0 || itf->ep_in_size == 0) {
    return false;
  }

  if (!usbh_edpt_claim(devAddr, itf->ep_in)) {
    status.receive_requeue_fail_count++;
    return false;
  }
  if (!usbh_edpt_xfer(devAddr, itf->ep_in, itf->ep_in_buf, itf->ep_in_size)) {
    usbh_edpt_release(devAddr, itf->ep_in);
    status.receive_requeue_fail_count++;
    return false;
  }
  status.receive_submit_count++;
  return true;
}

void magicComplete(tuh_xfer_t* xfer) {
  if (xfer == nullptr || xfer->user_data == 0) {
    status.magic_fail_count++;
    return;
  }
  auto* itf = reinterpret_cast<UsbXInputHostInterface*>(xfer->user_data);
  itf->magic_pending = false;
  status.last_magic_result = static_cast<uint8_t>(xfer->result);
  if (xfer->result == XFER_RESULT_SUCCESS) {
    itf->magic_done = true;
    status.magic_success_count++;
  } else {
    status.magic_fail_count++;
    itf->magic_retry_after_us = time_us_32() + 10000;
  }
}

bool usbHostEnumerationActive() {
  if (tuh_connected(0)) {
    return true;
  }
  for (uint8_t devAddr = 1; devAddr <= CFG_TUH_DEVICE_MAX; ++devAddr) {
    if (tuh_connected(devAddr) && !tuh_ready(devAddr)) {
      return true;
    }
  }
  return false;
}

void xboxOneAudioDisableComplete(tuh_xfer_t* xfer) {
  if (xfer == nullptr || xfer->user_data == 0) {
    return;
  }
  auto* itf =
      reinterpret_cast<UsbXInputHostInterface*>(xfer->user_data);
  itf->xboxone_audio_disable_pending = false;
  itf->xboxone_audio_disable_inflight = false;
}

}  // namespace

bool usb_xinput_host_init(void) {
  memset(devices, 0, sizeof(devices));
  memset(&status, 0, sizeof(status));
#ifdef ENABLE_XUSB_RECEIVER_COMPARE
  for (uint8_t addr = 1; addr <= CFG_TUH_DEVICE_MAX; ++addr)
    for (uint8_t i = 0; i < CFG_TUH_REFLEX_XINPUT; ++i)
      xusb_compare::channel(addr, i).reset(0);
#endif
  usb_xbox_wireless_adapter_init();
#ifdef ENABLE_USB_XINPUT_HOST
  for (uint8_t devAddr = 1; devAddr <= CFG_TUH_DEVICE_MAX; ++devAddr) {
    for (uint8_t instance = 0; instance < CFG_TUH_REFLEX_XINPUT; ++instance) {
      resetXgipState(devAddr, instance);
    }
  }
#endif
  status.supported = true;
  return true;
}

bool usb_xinput_host_open(uint8_t rhport, uint8_t dev_addr, tusb_desc_interface_t const* desc_itf, uint16_t max_len) {
  (void)rhport;
  status.probe_count++;
  UsbXInputHostProbe* probe = beginProbe(dev_addr, desc_itf);
  if (desc_itf != nullptr) {
    status.last_probe_class = desc_itf->bInterfaceClass;
    status.last_probe_subclass = desc_itf->bInterfaceSubClass;
    status.last_probe_protocol = desc_itf->bInterfaceProtocol;
    status.last_probe_endpoints = desc_itf->bNumEndpoints;
  }
  captureVidPid(dev_addr);
  const bool xbox360 = isXbox360Interface(desc_itf);
  const bool xbox360Wireless =
      isXbox360WirelessDataInterface(desc_itf);
  const bool xboxOne = isXboxOneInterface(desc_itf);
  const bool xboxClassic = isXboxClassicInterface(desc_itf);
  const bool switch2 = isSwitch2Interface(dev_addr, desc_itf);
  const bool xboxWirelessAdapter =
      usb_xinput_host_is_xbox_wireless_adapter(probe->vid, probe->pid);
  const uint8_t matchType = xbox360
      ? USB_XINPUT_HOST_XBOX360
      : (xbox360Wireless ? USB_XINPUT_HOST_XBOX360_WIRELESS
         : (xboxOne ? USB_XINPUT_HOST_XBOXONE
                 : (xboxClassic ? USB_XINPUT_HOST_XBOX_CLASSIC
                                : (switch2 ? USB_XINPUT_HOST_SWITCH2
                                   : (xboxWirelessAdapter
                                          ? USB_XINPUT_HOST_XBOX_WIRELESS_ADAPTER
                                          : USB_XINPUT_HOST_UNKNOWN)))));
  probe->match_type = matchType;
  if (!xbox360 && !xbox360Wireless && !xboxOne && !xboxClassic &&
      !switch2 && !xboxWirelessAdapter) {
    probe->result = 1;
    return false;
  }
  status.matched_probe_count++;

  if (xboxWirelessAdapter) {
    // Xbox One/Series Wireless Adapters are MT76 radios, not XInput USB
    // receivers. Production only identifies them. The explicit lab profile
    // may claim the interface and load a local hash-verified radio image.
    status.xbox_wireless_adapter_seen = true;
    status.xbox_wireless_adapter_vid = probe->vid;
    status.xbox_wireless_adapter_pid = probe->pid;
    status.xbox_wireless_adapter_probe_count++;
    status.xbox_wireless_adapter_endpoint_count = 0;
    memset(status.xbox_wireless_adapter_endpoint_addr, 0,
           sizeof(status.xbox_wireless_adapter_endpoint_addr));
    memset(status.xbox_wireless_adapter_endpoint_attr, 0,
           sizeof(status.xbox_wireless_adapter_endpoint_attr));
    memset(status.xbox_wireless_adapter_endpoint_size, 0,
           sizeof(status.xbox_wireless_adapter_endpoint_size));
    memset(status.xbox_wireless_adapter_endpoint_interval, 0,
           sizeof(status.xbox_wireless_adapter_endpoint_interval));
    const uint8_t* ptr = reinterpret_cast<const uint8_t*>(desc_itf) +
                         desc_itf->bLength;
    const uint8_t* end = reinterpret_cast<const uint8_t*>(desc_itf) +
                         max_len;
    while (ptr + 2 <= end && ptr[0] >= 2 && ptr + ptr[0] <= end) {
      if (ptr[1] == TUSB_DESC_INTERFACE) break;
      if (ptr[1] == TUSB_DESC_ENDPOINT &&
          ptr[0] >= sizeof(tusb_desc_endpoint_t) &&
          status.xbox_wireless_adapter_endpoint_count <
              sizeof(status.xbox_wireless_adapter_endpoint_addr)) {
        const auto* endpoint =
            reinterpret_cast<const tusb_desc_endpoint_t*>(ptr);
        const uint8_t ordinal =
            status.xbox_wireless_adapter_endpoint_count++;
        status.xbox_wireless_adapter_endpoint_addr[ordinal] =
            endpoint->bEndpointAddress;
        status.xbox_wireless_adapter_endpoint_attr[ordinal] =
            endpoint->bmAttributes.xfer;
        status.xbox_wireless_adapter_endpoint_size[ordinal] =
            tu_edpt_packet_size(endpoint);
        status.xbox_wireless_adapter_endpoint_interval[ordinal] =
            endpoint->bInterval;
      }
      ptr += ptr[0];
    }
#if defined(ENABLE_XBOX_WIRELESS_ADAPTER_FIRMWARE_LAB)
    if (usb_xbox_wireless_adapter_open(dev_addr, desc_itf, max_len)) {
      status.open_count++;
      status.dev_addr = dev_addr;
      status.type = USB_XINPUT_HOST_XBOX_WIRELESS_ADAPTER;
      status.itf_num = desc_itf->bInterfaceNumber;
      status.last_open_error = 0;
      probe->result = 6;
      return true;
    }
    failProbe(probe, 10);
#else
    status.last_open_error = 9;
    probe->result = 9;
#endif
    return false;
  }

  UsbXInputHostDevice* dev = getDevice(dev_addr);
  if (!dev) {
    failProbe(probe, 2);
    return false;
  }

  UsbXInputHostInterface* target = nullptr;
  uint8_t instance = 0;
  for (; instance < CFG_TUH_REFLEX_XINPUT; ++instance) {
    if (dev->instances[instance].ep_in == 0 && dev->instances[instance].ep_out == 0) {
      target = &dev->instances[instance];
      break;
    }
  }
  if (!target) {
    failProbe(probe, 3);
    return false;
  }

  const uint8_t* ptr = reinterpret_cast<const uint8_t*>(desc_itf);
  const uint8_t* end = ptr + max_len;
  ptr += desc_itf->bLength;
  uint8_t openedEndpoints = 0;

  while (ptr + 2 <= end && ptr[0] >= 2 && ptr + ptr[0] <= end &&
         openedEndpoints < desc_itf->bNumEndpoints) {
    if (ptr[1] == TUSB_DESC_INTERFACE) {
      break;
    }
    if (xbox360 && ptr[1] == 0x21 && ptr[0] >= 5) {
      // Xbox identity descriptor byte 4 carries the controller subtype.
      target->subtype = ptr[4];
    }
    if (ptr[1] == TUSB_DESC_ENDPOINT && ptr[0] >= sizeof(tusb_desc_endpoint_t)) {
      const auto* ep = reinterpret_cast<const tusb_desc_endpoint_t*>(ptr);
      if (!tuh_edpt_open(dev_addr, ep)) {
        memset(target, 0, sizeof(*target));
        failProbe(probe, 4);
        return false;
      }
      if (tu_edpt_dir(ep->bEndpointAddress) == TUSB_DIR_IN) {
        target->ep_in = ep->bEndpointAddress;
        // queueReceive() uses this as the transfer length into ep_in_buf;
        // never trust a device-reported wMaxPacketSize beyond that buffer.
        target->ep_in_size = tu_min16(tu_edpt_packet_size(ep),
                                      (uint16_t)sizeof(target->ep_in_buf));
      } else {
        target->ep_out = ep->bEndpointAddress;
        target->ep_out_size = tu_edpt_packet_size(ep);
      }
      openedEndpoints++;
    }
    ptr += ptr[0];
  }

  if (target->ep_in == 0 || target->ep_out == 0) {
    memset(target, 0, sizeof(*target));
    failProbe(probe, 5);
    return false;
  }

  target->itf_num = desc_itf->bInterfaceNumber;
  target->type = xbox360
      ? USB_XINPUT_HOST_XBOX360
      : (xbox360Wireless ? USB_XINPUT_HOST_XBOX360_WIRELESS
         : (xboxOne ? USB_XINPUT_HOST_XBOXONE
                 : (xboxClassic ? USB_XINPUT_HOST_XBOX_CLASSIC
                                : USB_XINPUT_HOST_SWITCH2)));
  if (instance >= dev->inst_count) {
    dev->inst_count = instance + 1;
  }

  status.open_count++;
  status.dev_addr = dev_addr;
  status.instance = instance;
  status.type = target->type;
  status.subtype = target->subtype;
  status.itf_num = target->itf_num;
  status.ep_in = target->ep_in;
  status.ep_out = target->ep_out;
  status.ep_in_size = target->ep_in_size;
  status.ep_out_size = target->ep_out_size;
  captureVidPid(dev_addr);
  probe->result = 6;
  status.last_open_error = 0;
  return true;
}

bool usb_xinput_host_set_config(uint8_t dev_addr, uint8_t itf_num) {
  if (usb_xbox_wireless_adapter_owns(dev_addr)) {
    status.mounted = true;
    status.ready = false;
    status.mount_count++;
    status.dev_addr = dev_addr;
    status.type = USB_XINPUT_HOST_XBOX_WIRELESS_ADAPTER;
    status.itf_num = itf_num;
    return usb_xbox_wireless_adapter_set_config(dev_addr, itf_num);
  }

  const uint8_t instance = instanceByItf(dev_addr, itf_num);
  UsbXInputHostInterface* itf = getInstance(dev_addr, instance);
  if (!itf) {
    return false;
  }

  status.mounted = true;
  status.ready = itf->type != USB_XINPUT_HOST_SWITCH2;
  status.mount_count++;
  status.dev_addr = dev_addr;
  status.instance = instance;
  status.type = itf->type;
  status.subtype = itf->subtype;
  status.itf_num = itf->itf_num;
  captureVidPid(dev_addr);

  // Schedule the Xbox audio-interface request after TinyUSB has completed this
  // device's configuration. Submitting a control transfer from set_config can
  // collide with a second controller's deferred hub enumeration because the
  // host stack shares its control-transfer state across devices.
  if (itf->type == USB_XINPUT_HOST_XBOXONE && status.vid == 0x045E) {
    itf->xboxone_audio_disable_pending = true;
    itf->xboxone_audio_disable_inflight = false;
    itf->xboxone_audio_disable_after_us = time_us_32() + 250000;
  }

  itf->configured = true;
  if (itf->type == USB_XINPUT_HOST_SWITCH2) {
    itf->switch2_wake_command = 0;
    itf->switch2_wake_attempts = 0;
    itf->switch2_wake_pending = false;
    itf->switch2_wake_done = false;
    itf->switch2_wake_failed = false;
    itf->switch2_next_wake_us = time_us_32();
    itf->switch2_feedback_init_step = 0;
    itf->switch2_rumble_sequence = 0;
    itf->switch2_out_purpose = SWITCH2_OUT_NONE;
    itf->switch2_rumble_left_inflight = 0;
    itf->switch2_rumble_right_inflight = 0;
    status.switch2_wake_command = 0;
    status.switch2_wake_ready = false;
    status.switch2_feedback_init_step = 0;
  } else if (itf->type == USB_XINPUT_HOST_XBOX360) {
#ifdef ENABLE_INPUT_USB
    inputusb_xusb_mount_cb(dev_addr, instance, itf->subtype);
#endif
  } else if (itf->type == USB_XINPUT_HOST_XBOX360_WIRELESS) {
    // Do not consume a USB input lease until this receiver slot reports a
    // connected controller. The receiver itself stays mounted and listening.
    itf->wireless_presence_pending = true;
#ifdef ENABLE_XUSB_RECEIVER_COMPARE
    xusb_compare::channel(dev_addr, instance).reset(itf->ep_in);
#endif
  } else if (itf->type == USB_XINPUT_HOST_XBOXONE) {
#ifdef ENABLE_USB_XINPUT_HOST
    resetXgipState(dev_addr, instance);
#endif
#ifdef ENABLE_INPUT_USB
    inputusb_xgip_mount_cb(dev_addr, instance, itf->subtype);
#endif
    xbone_auth_passthrough_mount(dev_addr, instance, itf->type, itf->subtype);
#ifdef ENABLE_USB_XINPUT_HOST
    if (!xbone_auth_passthrough_claims(dev_addr, instance)) {
      XgipInputInitState* state = getXgipState(dev_addr, instance);
      if (state != nullptr) {
        queueXboxOneStartupPackets(*state, dev_addr);
      }
    }
#endif
  } else {
#ifdef ENABLE_INPUT_USB
    inputusb_xid_mount_cb(dev_addr, instance);
#endif
  }
  if (itf->type != USB_XINPUT_HOST_SWITCH2) {
    if (receiverLoaderOwnsUsbBus()) {
      itf->adapter_loader_receive_paused = true;
    } else {
      queueReceive(dev_addr, instance);
    }
  }
  usbh_driver_set_config_complete(dev_addr, itf_num);
  return true;
}

bool usb_xinput_host_xfer_cb(uint8_t dev_addr, uint8_t ep_addr, xfer_result_t result, uint32_t xferred_bytes) {
  if (usb_xbox_wireless_adapter_owns(dev_addr)) {
    return usb_xbox_wireless_adapter_xfer_cb(
        dev_addr, ep_addr, result, xferred_bytes);
  }

  const uint8_t instance = instanceByEp(dev_addr, ep_addr);
  UsbXInputHostInterface* itf = getInstance(dev_addr, instance);
  if (!itf) {
    return false;
  }

#ifdef ENABLE_XUSB_RECEIVER_COMPARE
  if (itf->type == USB_XINPUT_HOST_XBOX360_WIRELESS && ep_addr == itf->ep_out) {
    xusb_compare::channel(dev_addr, instance).complete(
        itf->ep_out_buf, result == XFER_RESULT_SUCCESS, xferred_bytes, millis());
  }
#endif
  if (result != XFER_RESULT_SUCCESS) {
    if (ep_addr == itf->ep_in) {
      status.receive_error_count++;
      status.last_receive_result = static_cast<uint8_t>(result);
    }
    if (itf->type == USB_XINPUT_HOST_XBOXONE &&
        ep_addr == itf->ep_out &&
        itf->ep_out_buf[0] == kGipRumbleCommand) {
      status.xgip_rumble_fail_count++;
#ifdef ENABLE_INPUT_USB
      inputusb_xgip_rumble_complete_cb(dev_addr, instance, false);
#endif
    }
    if (itf->type == USB_XINPUT_HOST_SWITCH2 &&
        ep_addr == itf->ep_out) {
      const Switch2OutPurpose purpose = itf->switch2_out_purpose;
      itf->switch2_out_purpose = SWITCH2_OUT_NONE;
      if (purpose == SWITCH2_OUT_WAKE) {
        itf->switch2_wake_pending = false;
        status.switch2_wake_fail_count++;
        scheduleSwitch2WakeRetry(*itf, time_us_32());
      } else if (purpose == SWITCH2_OUT_RUMBLE) {
        status.switch2_rumble_fail_count++;
#ifdef ENABLE_INPUT_USB
        inputusb_switch2_rumble_complete_cb(
            dev_addr, instance, itf->switch2_rumble_left_inflight,
            itf->switch2_rumble_right_inflight, false);
#endif
      } else if (purpose == SWITCH2_OUT_FEEDBACK_INIT) {
        status.switch2_feedback_init_fail_count++;
      }
    }
    if (ep_addr == itf->ep_in) {
      if (receiverLoaderOwnsUsbBus()) {
        itf->adapter_loader_receive_paused = true;
      } else {
        queueReceive(dev_addr, instance);
      }
    }
    return false;
  }

  if (tu_edpt_dir(ep_addr) == TUSB_DIR_IN) {
    status.input_count++;
    status.last_receive_result = static_cast<uint8_t>(result);
    bool rearmInput = true;
    status.last_report_len = (xferred_bytes > 255) ? 255 : static_cast<uint8_t>(xferred_bytes);
    memset(status.last_report_head, 0, sizeof(status.last_report_head));
    const uint32_t copyLen = (xferred_bytes < sizeof(status.last_report_head))
      ? xferred_bytes
      : sizeof(status.last_report_head);
    memcpy(status.last_report_head, itf->ep_in_buf, copyLen);
    if (itf->type == USB_XINPUT_HOST_XBOX360) {
#ifdef ENABLE_INPUT_USB
      inputusb_xusb_report_received_cb(dev_addr, instance, itf->ep_in_buf,
                                       static_cast<uint16_t>(xferred_bytes));
#endif
    } else if (itf->type == USB_XINPUT_HOST_XBOX360_WIRELESS) {
      const auto kind = classifyXusbWirelessReport(itf->ep_in_buf, xferred_bytes);
#ifdef ENABLE_XUSB_RECEIVER_COMPARE
      xusb_compare::channel(dev_addr, instance).receive(kind, itf->ep_in_buf, xferred_bytes, millis());
#endif
      if (kind == XusbWirelessReport::Input) status.wireless_input_count++;
      if (kind == XusbWirelessReport::Disconnect) status.wireless_disconnect_count++;
#ifdef ENABLE_INPUT_USB
      inputusb_xusb_wireless_report_received_cb(
          dev_addr, instance, itf->ep_in_buf,
          static_cast<uint16_t>(xferred_bytes));
#endif
    } else if (itf->type == USB_XINPUT_HOST_XBOXONE) {
      const bool authDonor =
          xbone_auth_passthrough_claims(dev_addr, instance);
#ifdef ENABLE_USB_XINPUT_HOST
      // The auth sidecar owns the complete donor GIP session, including ACK,
      // descriptor, power, and auth traffic. Running the normal input
      // initializer in parallel emits duplicate ACK/setup packets and can
      // make a genuine donor reset and re-enumerate indefinitely.
      if (!authDonor) {
        processXgipInputPacket(dev_addr, instance, itf->ep_in_buf,
                               static_cast<uint16_t>(xferred_bytes));
      }
#endif
#ifdef ENABLE_INPUT_USB
      inputusb_xgip_report_received_cb(dev_addr, instance, itf->ep_in_buf,
                                       static_cast<uint16_t>(xferred_bytes));
#endif
      if (authDonor) {
        rearmInput = xbone_auth_passthrough_report_received(
            dev_addr, instance, itf->ep_in_buf,
            static_cast<uint16_t>(xferred_bytes));
      }
    } else {
#ifdef ENABLE_INPUT_USB
      inputusb_xid_report_received_cb(dev_addr, instance, itf->ep_in_buf,
                                      static_cast<uint16_t>(xferred_bytes));
#endif
    }
    if (rearmInput) {
      if (receiverLoaderOwnsUsbBus()) {
        itf->adapter_loader_receive_paused = true;
      } else {
        queueReceive(dev_addr, instance);
      }
    } else {
      // Keep the donor endpoint NAKed until a queued auth response is consumed.
      itf->auth_receive_paused = true;
    }
  } else {
    status.output_count++;
    if (itf->type == USB_XINPUT_HOST_SWITCH2) {
      const Switch2OutPurpose purpose = itf->switch2_out_purpose;
      itf->switch2_out_purpose = SWITCH2_OUT_NONE;
      if (purpose == SWITCH2_OUT_WAKE) {
        itf->switch2_wake_pending = false;
        itf->switch2_wake_attempts = 0;
        itf->switch2_wake_command++;
        status.switch2_wake_success_count++;
        status.switch2_wake_command = itf->switch2_wake_command;
        if (itf->switch2_wake_command >= kSwitch2WakeCommandCount) {
          itf->switch2_wake_done = true;
          status.switch2_wake_ready = true;
          status.ready = true;
        } else {
          itf->switch2_next_wake_us = time_us_32() + kSwitch2WakeDelayUs;
        }
      } else if (purpose == SWITCH2_OUT_FEEDBACK_INIT) {
        if (itf->switch2_feedback_init_step < kSwitch2FeedbackInitCount) {
          itf->switch2_feedback_init_step++;
          status.switch2_feedback_init_step =
              itf->switch2_feedback_init_step;
          status.switch2_feedback_init_success_count++;
        }
      } else if (purpose == SWITCH2_OUT_RUMBLE) {
        status.switch2_rumble_success_count++;
#ifdef ENABLE_INPUT_USB
        inputusb_switch2_rumble_complete_cb(
            dev_addr, instance, itf->switch2_rumble_left_inflight,
            itf->switch2_rumble_right_inflight, true);
#endif
      }
    } else if (itf->type == USB_XINPUT_HOST_XBOXONE) {
      if (xferred_bytes == 13 &&
          itf->ep_out_buf[0] == kGipRumbleCommand) {
        status.xgip_rumble_success_count++;
#ifdef ENABLE_INPUT_USB
        inputusb_xgip_rumble_complete_cb(dev_addr, instance, true);
#endif
      }
      xbone_auth_passthrough_report_sent(dev_addr, instance, itf->ep_out_buf,
                                         static_cast<uint16_t>(xferred_bytes));
    }
  }
  return true;
}

void usb_xinput_host_close(uint8_t dev_addr) {
  if (usb_xbox_wireless_adapter_owns(dev_addr)) {
    usb_xbox_wireless_adapter_close(dev_addr);
    status.close_count++;
    if (status.dev_addr == dev_addr) {
      status.mounted = false;
      status.ready = false;
      status.dev_addr = 0;
      status.instance = 0;
    }
    return;
  }

  UsbXInputHostDevice* dev = getDevice(dev_addr);
  if (!dev) {
    return;
  }

  for (uint8_t instance = 0; instance < dev->inst_count; ++instance) {
    UsbXInputHostInterface& itf = dev->instances[instance];
    if (itf.ep_in != 0 || itf.ep_out != 0) {
      if (itf.type == USB_XINPUT_HOST_XBOX360) {
#ifdef ENABLE_INPUT_USB
        inputusb_xusb_umount_cb(dev_addr, instance);
#endif
      } else if (itf.type == USB_XINPUT_HOST_XBOX360_WIRELESS) {
#ifdef ENABLE_XUSB_RECEIVER_COMPARE
        xusb_compare::channel(dev_addr, instance).reset(0);
#endif
#ifdef ENABLE_INPUT_USB
        inputusb_xusb_umount_cb(dev_addr, instance);
#endif
      } else if (itf.type == USB_XINPUT_HOST_XBOXONE) {
#ifdef ENABLE_INPUT_USB
        inputusb_xgip_umount_cb(dev_addr, instance);
#endif
        xbone_auth_passthrough_umount(dev_addr, instance);
#ifdef ENABLE_USB_XINPUT_HOST
        resetXgipState(dev_addr, instance);
#endif
      } else if (itf.type != USB_XINPUT_HOST_SWITCH2) {
#ifdef ENABLE_INPUT_USB
        inputusb_xid_umount_cb(dev_addr, instance);
#endif
      }
    }
  }
  memset(dev, 0, sizeof(*dev));
  status.close_count++;
  if (status.dev_addr == dev_addr) {
    status.mounted = false;
    status.ready = false;
    status.dev_addr = 0;
    status.instance = 0;
  }
}

bool usb_xinput_host_mounted(uint8_t dev_addr, uint8_t instance) {
  UsbXInputHostInterface* itf = getInstance(dev_addr, instance);
  return itf && (itf->ep_in != 0 || itf->ep_out != 0);
}

uint8_t usb_xinput_host_type(uint8_t dev_addr, uint8_t instance) {
  UsbXInputHostInterface* itf = getInstance(dev_addr, instance);
  return itf ? itf->type : USB_XINPUT_HOST_UNKNOWN;
}

bool usb_xinput_host_start(uint8_t dev_addr, uint8_t instance) {
  UsbXInputHostInterface* itf = getInstance(dev_addr, instance);
  if (!itf) {
    return false;
  }
  if (itf->type == USB_XINPUT_HOST_SWITCH2) {
    return itf->switch2_wake_done;
  }
  if (itf->type == USB_XINPUT_HOST_XBOX_CLASSIC ||
      itf->type == USB_XINPUT_HOST_XBOX360_WIRELESS) {
    return true;
  }
  if (itf->type == USB_XINPUT_HOST_XBOXONE) {
    if (itf->xboxone_audio_disable_pending) {
      return false;
    }
    if (xbone_auth_passthrough_claims(dev_addr, instance)) {
      return xbone_auth_passthrough_ready();
    }
#ifdef ENABLE_USB_XINPUT_HOST
    XgipInputInitState* state = getXgipState(dev_addr, instance);
    if (!state) {
      return false;
    }
    // PC Xbox One output releases a controller that was provisionally claimed
    // as an authentication donor. Start its normal GIP input session without
    // requiring a physical unplug/replug.
    if (state->init_sequence == 0 &&
        !queueXboxOneStartupPackets(*state, dev_addr)) {
      return false;
    }
    if (!xgipQueueEmpty(*state)) {
      XgipQueuedReport& queued = state->queue[state->queue_tail];
      if (usb_xinput_host_send_report(dev_addr, instance, queued.data,
                                      queued.len)) {
        state->queue_tail = static_cast<uint8_t>(
            (state->queue_tail + 1) % kXgipInitQueueSize);
      }
      return false;
    }
    return state->ready;
#else
    return true;
#endif
  }
  if (itf->magic_done) {
    return true;
  }
#if defined(REFLEX_XUSB_DIAG_SKIP_VENDOR_INIT) || defined(USB2DB15_USER_BUILD)
// Deliberately the retail product, not a capability: this bypass preserves one
// operator-tested receiver startup on USB2DB15 images. A future USB-to-DB15
// product must opt in explicitly rather than inherit it from the bridge role.
#if !defined(PRODUCT_USB2DB15) || \
    (!defined(ENABLE_USB2DB15_HOST_DIAGNOSTICS) && !defined(USB2DB15_USER_BUILD))
#error "Skipping XUSB vendor initialization requires a USB2DB15 bench or user build"
#endif
  // The shipping image keeps the operator-tested startup of the 8BitDo Ultimate
  // 2C receiver, and only for that identity: every other pad gets the request
  // below. The no-vendor bench images skip it for every pad, for A/B tests.
#if defined(REFLEX_XUSB_DIAG_SKIP_VENDOR_INIT)
  constexpr bool skipVendorInit = true;
#else
  uint16_t vid = 0;
  uint16_t pid = 0;
  const bool skipVendorInit = tuh_vid_pid_get(dev_addr, &vid, &pid) &&
                              vid == 0x2DC8 && pid == 0x310A;
#endif
  if (skipVendorInit) {
    if (!tuh_ready(dev_addr) || usbHostEnumerationActive()) {
      return false;
    }
    itf->magic_done = true;
    return true;
  }
#endif
  if (itf->magic_pending) {
    return false;
  }
  if (itf->magic_attempts >= 3) {
    // Linux treats failure of this third-party initialization request as
    // non-fatal. Continue after bounded retries so ordinary wired pads work.
    itf->magic_done = true;
    return true;
  }

  // set_config publishes the XUSB slot before TinyUSB finishes configuring
  // the other interfaces. EP0 is also shared with other device enumeration.
  // Do not spend all three attempts on host-busy rejections before the
  // controller can actually receive its initialization request.
  if (!tuh_ready(dev_addr) || usbHostEnumerationActive()) {
    return false;
  }
  const uint32_t now = time_us_32();
  if (itf->magic_retry_after_us != 0 &&
      static_cast<int32_t>(now - itf->magic_retry_after_us) < 0) {
    return false;
  }

  memset(itf->magic_buf, 0, sizeof(itf->magic_buf));
  itf->magic_request = {};
  itf->magic_request.bmRequestType = 0xC1;  // Device-to-host, vendor, interface.
  itf->magic_request.bRequest = 0x01;
  itf->magic_request.wValue = 0x0100;
  itf->magic_request.wIndex = itf->itf_num;
  itf->magic_request.wLength = sizeof(itf->magic_buf);

  itf->magic_xfer = {};
  itf->magic_xfer.daddr = dev_addr;
  itf->magic_xfer.ep_addr = 0;
  itf->magic_xfer.setup = &itf->magic_request;
  itf->magic_xfer.buffer = itf->magic_buf;
  itf->magic_xfer.complete_cb = magicComplete;
  itf->magic_xfer.user_data = reinterpret_cast<uintptr_t>(itf);
  itf->magic_pending = true;
  if (tuh_control_xfer(&itf->magic_xfer)) {
    itf->magic_attempts++;
    status.magic_submit_count++;
  } else {
    // No request was sent. Another class may own EP0; retry without consuming
    // the device-failure budget, and without hammering the host task loop.
    itf->magic_pending = false;
    itf->magic_retry_after_us = now + 10000;
    status.magic_busy_count++;
  }
  return false;
}

void usb_xinput_host_task(void) {
  usb_xbox_wireless_adapter_task();
  if (receiverLoaderOwnsUsbBus()) {
    return;
  }
  const uint32_t now = time_us_32();
#ifdef ENABLE_XUSB_RECEIVER_COMPARE
  const auto schedule = xusb_compare::mode();
#endif
  for (uint8_t devAddr = 1; devAddr <= CFG_TUH_DEVICE_MAX; ++devAddr) {
    UsbXInputHostDevice* dev = getDevice(devAddr);
    if (dev == nullptr) {
      continue;
    }
    for (uint8_t instance = 0; instance < dev->inst_count; ++instance) {
      UsbXInputHostInterface& itf = dev->instances[instance];
      if (itf.type == USB_XINPUT_HOST_XBOXONE &&
          itf.xboxone_audio_disable_pending) {
        if (!itf.xboxone_audio_disable_inflight && itf.configured &&
            static_cast<int32_t>(
                now - itf.xboxone_audio_disable_after_us) >= 0 &&
            tuh_ready(devAddr) && !usbHostEnumerationActive()) {
          if (tuh_interface_set(
                  devAddr, 1, 0, xboxOneAudioDisableComplete,
                  reinterpret_cast<uintptr_t>(&itf))) {
            itf.xboxone_audio_disable_inflight = true;
          } else {
            // A different class driver may briefly own EP0. Retry from the
            // task instead of failing Xbox startup or blocking enumeration.
            itf.xboxone_audio_disable_after_us = now + 10000;
          }
        }
        // GIP startup remains blocked until the optional audio request either
        // completes or reports failure through its callback.
        continue;
      }

      if (itf.adapter_loader_receive_paused) {
        if (!itf.auth_receive_paused && itf.configured &&
            queueReceive(devAddr, instance)) {
          itf.adapter_loader_receive_paused = false;
        }
        continue;
      }

      if (itf.type == USB_XINPUT_HOST_XBOXONE &&
          itf.auth_receive_paused) {
        if (xbone_auth_passthrough_resume_dongle_receive() &&
            queueReceive(devAddr, instance)) {
          itf.auth_receive_paused = false;
        }
        continue;
      }

      if (itf.type == USB_XINPUT_HOST_XBOX360_WIRELESS && itf.configured) {
        static const uint8_t kPresenceInquiry[12] = {
          0x08, 0x00, 0x0F, 0xC0, 0x00, 0x00,
          0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        };
        bool due = itf.wireless_presence_pending;
        uint16_t size = sizeof(kPresenceInquiry);
#ifdef ENABLE_XUSB_RECEIVER_COMPARE
        auto& channel = xusb_compare::channel(devAddr, instance);
        due |= xusb_compare::repeatDue(schedule, now - itf.wireless_presence_last_us);
        if (schedule == xusb_compare::Shield) size = 4;
        else channel.battery_pending = false;
        if (channel.battery_pending && !due) {
          if (tuh_ready(devAddr) && !usbh_edpt_busy(devAddr, itf.ep_out)) {
            static const uint8_t kBattery[4] = {0, 0, 0, 0x40};
            if (usb_xinput_host_send_report(devAddr, instance, kBattery, sizeof(kBattery)))
              channel.battery_pending = false;
          }
          continue;
        }
        if (due) channel.battery_pending = false;
#elif defined(ENABLE_XUSB_PERIODIC_PRESENCE)
        due |= now - itf.wireless_presence_last_us >= 2000000u;
#endif
        if (!due || !tuh_ready(devAddr) || usbh_edpt_busy(devAddr, itf.ep_out)) continue;
#ifdef ENABLE_XUSB_PERIODIC_PRESENCE
        // Keep the initial retry. Pace later attempts from the actual try,
        // including a rejected submission, without catch-up bursts.
        itf.wireless_presence_last_us = now;
#endif
        if (usb_xinput_host_send_report(devAddr, instance, kPresenceInquiry, size)) {
          itf.wireless_presence_pending = false;
          status.wireless_presence_submit_count++;
        } else {
          status.wireless_presence_fail_count++;
        }
        continue;
      }
      if (itf.type != USB_XINPUT_HOST_SWITCH2 || !itf.configured ||
          itf.switch2_wake_pending || itf.switch2_wake_done ||
          itf.switch2_wake_failed ||
          itf.switch2_out_purpose != SWITCH2_OUT_NONE ||
          static_cast<int32_t>(now - itf.switch2_next_wake_us) < 0 ||
          !tuh_ready(devAddr) || usbh_edpt_busy(devAddr, itf.ep_out)) {
        continue;
      }

      const uint8_t* command = nullptr;
      uint16_t commandLen = 0;
      if (!switch2WakeCommand(itf.switch2_wake_command, &command,
                              &commandLen)) {
        itf.switch2_wake_failed = true;
        status.switch2_wake_fail_count++;
        continue;
      }

      itf.switch2_wake_attempts++;
      itf.switch2_out_purpose = SWITCH2_OUT_WAKE;
      if (usb_xinput_host_send_report(devAddr, instance, command,
                                      commandLen)) {
        itf.switch2_wake_pending = true;
        status.switch2_wake_submit_count++;
      } else {
        itf.switch2_out_purpose = SWITCH2_OUT_NONE;
        status.switch2_wake_fail_count++;
        scheduleSwitch2WakeRetry(itf, now);
      }
    }
  }
}

bool usb_xinput_host_send_xgip_rumble(uint8_t dev_addr, uint8_t instance,
                                      uint8_t left, uint8_t right) {
#ifdef ENABLE_USB_XINPUT_HOST
  status.xgip_rumble_request_count++;
  status.xgip_rumble_left = left;
  status.xgip_rumble_right = right;
  UsbXInputHostInterface* itf = getInstance(dev_addr, instance);
  XgipInputInitState* state = getXgipState(dev_addr, instance);
  if (!itf || !state || itf->type != USB_XINPUT_HOST_XBOXONE) {
    status.xgip_rumble_fail_count++;
    return false;
  }
  const bool authDonor = xbone_auth_passthrough_claims(dev_addr, instance);
  if (!authDonor && (!state->ready || !xgipQueueEmpty(*state))) {
    status.xgip_rumble_fail_count++;
    return false;
  }

  state->rumble_sequence++;
  if (state->rumble_sequence == 0) {
    state->rumble_sequence = 1;
  }
  uint8_t report[13] = {};
  if (xboxone_build_rumble_command(state->rumble_sequence, left, right,
                                   report, sizeof(report)) != sizeof(report)) {
    status.xgip_rumble_fail_count++;
    return false;
  }
  const bool queued = authDonor
      ? xbone_auth_passthrough_submit_rumble(report, sizeof(report))
      : usb_xinput_host_send_report(dev_addr, instance, report,
                                    sizeof(report));
  if (queued) status.xgip_rumble_queue_count++;
  else status.xgip_rumble_fail_count++;
  return queued;
#else
  (void)dev_addr;
  (void)instance;
  (void)left;
  (void)right;
  return false;
#endif
}

bool usb_xinput_host_send_xid_rumble(uint8_t dev_addr, uint8_t instance,
                                     uint8_t left, uint8_t right) {
  UsbXInputHostInterface* itf = getInstance(dev_addr, instance);
  if (!itf || itf->type != USB_XINPUT_HOST_XBOX_CLASSIC) {
    return false;
  }
  const uint8_t report[6] = {0x00, 0x06, 0x00, left, 0x00, right};
  return usb_xinput_host_send_report(dev_addr, instance, report,
                                     sizeof(report));
}

bool usb_xinput_host_send_switch2_rumble(uint8_t dev_addr, uint8_t instance,
                                         uint8_t low_frequency,
                                         uint8_t high_frequency) {
  UsbXInputHostInterface* itf = getInstance(dev_addr, instance);
  if (!itf || itf->type != USB_XINPUT_HOST_SWITCH2 ||
      !itf->switch2_wake_done ||
      itf->switch2_out_purpose != SWITCH2_OUT_NONE) {
    return false;
  }

  if (itf->switch2_feedback_init_step < kSwitch2FeedbackInitCount) {
    const uint8_t* command = nullptr;
    uint16_t commandLen = 0;
    if (!switch2FeedbackInitCommand(itf->switch2_feedback_init_step,
                                    &command, &commandLen)) {
      return false;
    }
    itf->switch2_out_purpose = SWITCH2_OUT_FEEDBACK_INIT;
    if (!usb_xinput_host_send_report(dev_addr, instance, command,
                                     commandLen)) {
      itf->switch2_out_purpose = SWITCH2_OUT_NONE;
      status.switch2_feedback_init_fail_count++;
    }
    return false;
  }

  uint8_t report[64] = {};
  report[0] = 0x02;
  report[1] = static_cast<uint8_t>(
      0x50u | (itf->switch2_rumble_sequence++ & 0x0Fu));
  constexpr uint16_t kHighFrequency = 0x0187;
  constexpr uint16_t kLowFrequency = 0x0112;
  constexpr uint32_t kSafeRumbleMaximum = 29000;
  const uint16_t lowAmplitude = static_cast<uint16_t>(
      (static_cast<uint32_t>(low_frequency) * kSafeRumbleMaximum) / 255u);
  const uint16_t highAmplitude = static_cast<uint16_t>(
      (static_cast<uint32_t>(high_frequency) * kSafeRumbleMaximum) / 255u);
  encodeSwitch2HdRumble(kHighFrequency, highAmplitude, kLowFrequency,
                        lowAmplitude, report + 2);
  memcpy(report + 0x11, report + 0x01, 6);
  itf->switch2_rumble_left_inflight = low_frequency;
  itf->switch2_rumble_right_inflight = high_frequency;
  itf->switch2_out_purpose = SWITCH2_OUT_RUMBLE;
  if (!usb_xinput_host_send_report(dev_addr, instance, report,
                                   sizeof(report))) {
    itf->switch2_out_purpose = SWITCH2_OUT_NONE;
    status.switch2_rumble_fail_count++;
    return false;
  }
  return true;
}

bool usb_xinput_host_send_report(uint8_t dev_addr, uint8_t instance, const uint8_t* report, uint16_t len) {
  UsbXInputHostInterface* itf = getInstance(dev_addr, instance);
  const auto fail = [](uint8_t reason) {
    status.output_fail_count++;
    status.last_output_fail_reason = reason;
    return false;
  };
  // Distinguish unsent reports from a successfully queued report still busy.
  if (!itf) return fail(1);
  if (report == nullptr) return fail(2);
  if (itf->ep_out == 0) return fail(3);
  if (len > itf->ep_out_size || len > sizeof(itf->ep_out_buf)) return fail(4);
  if (!tuh_ready(dev_addr)) return fail(5);
  if (usbh_edpt_busy(dev_addr, itf->ep_out)) return fail(6);

  if (!usbh_edpt_claim(dev_addr, itf->ep_out)) {
    return fail(7);
  }
  memcpy(itf->ep_out_buf, report, len);
  if (!usbh_edpt_xfer(dev_addr, itf->ep_out, itf->ep_out_buf, len)) {
    usbh_edpt_release(dev_addr, itf->ep_out);
    return fail(8);
  }
  status.output_submit_count++;
  status.last_output_fail_reason = 0;
  return true;
}

UsbXInputHostStatus usb_xinput_host_status() {
  UsbXInputHostStatus snapshot = status;
  const XboxWirelessAdapterStatus adapter = usb_xbox_wireless_adapter_status();
  snapshot.xbox_wireless_adapter_loader_enabled = adapter.enabled;
  snapshot.xbox_wireless_adapter_firmware_present = adapter.firmware_present;
  snapshot.xbox_wireless_adapter_firmware_ready = adapter.firmware_ready;
  snapshot.xbox_wireless_adapter_firmware_phase = adapter.phase;
  snapshot.xbox_wireless_adapter_firmware_error = adapter.error;
  snapshot.xbox_wireless_adapter_poll_attempt = adapter.poll_attempt;
  snapshot.xbox_wireless_adapter_firmware_bytes = adapter.firmware_bytes;
  snapshot.xbox_wireless_adapter_firmware_total = adapter.firmware_total;
  snapshot.xbox_wireless_adapter_control_submit_count = adapter.control_submit_count;
  snapshot.xbox_wireless_adapter_control_success_count = adapter.control_success_count;
  snapshot.xbox_wireless_adapter_control_fail_count = adapter.control_fail_count;
  snapshot.xbox_wireless_adapter_bulk_submit_count = adapter.bulk_submit_count;
  snapshot.xbox_wireless_adapter_bulk_success_count = adapter.bulk_success_count;
  snapshot.xbox_wireless_adapter_bulk_fail_count = adapter.bulk_fail_count;
  snapshot.xbox_wireless_adapter_last_bulk_result = adapter.last_bulk_result;
  snapshot.xbox_wireless_adapter_last_bulk_actual = adapter.last_bulk_actual;
  snapshot.xbox_wireless_adapter_last_bulk_expected = adapter.last_bulk_expected;
  snapshot.xbox_wireless_adapter_last_bulk_payload = adapter.last_bulk_payload;
  snapshot.xbox_wireless_adapter_radio_read_submit_count = adapter.radio_read_submit_count;
  snapshot.xbox_wireless_adapter_radio_read_success_count = adapter.radio_read_success_count;
  snapshot.xbox_wireless_adapter_radio_read_fail_count = adapter.radio_read_fail_count;
  snapshot.xbox_wireless_adapter_last_radio_result = adapter.last_radio_result;
  snapshot.xbox_wireless_adapter_last_radio_ep = adapter.last_radio_ep;
  snapshot.xbox_wireless_adapter_last_radio_len = adapter.last_radio_len;
  memcpy(snapshot.xbox_wireless_adapter_last_radio_head,
         adapter.last_radio_head,
         sizeof(snapshot.xbox_wireless_adapter_last_radio_head));
  snapshot.xbox_wireless_adapter_radio_command_success_count =
      adapter.radio_command_success_count;
  snapshot.xbox_wireless_adapter_last_command_len = adapter.last_command_len;
  memcpy(snapshot.xbox_wireless_adapter_last_command_head,
         adapter.last_command_head,
         sizeof(snapshot.xbox_wireless_adapter_last_command_head));
  snapshot.xbox_wireless_adapter_radio_wlan_success_count =
      adapter.radio_wlan_success_count;
  snapshot.xbox_wireless_adapter_last_wlan_len = adapter.last_wlan_len;
  memcpy(snapshot.xbox_wireless_adapter_last_wlan_head,
         adapter.last_wlan_head,
         sizeof(snapshot.xbox_wireless_adapter_last_wlan_head));
  snapshot.xbox_wireless_adapter_radio_event_done_count =
      adapter.radio_event_done_count;
  snapshot.xbox_wireless_adapter_radio_event_packet_count =
      adapter.radio_event_packet_count;
  snapshot.xbox_wireless_adapter_radio_event_button_count =
      adapter.radio_event_button_count;
  snapshot.xbox_wireless_adapter_radio_event_lost_count =
      adapter.radio_event_lost_count;
  snapshot.xbox_wireless_adapter_radio_association_request_count =
      adapter.radio_association_request_count;
  snapshot.xbox_wireless_adapter_radio_data_packet_count =
      adapter.radio_data_packet_count;
  snapshot.xbox_wireless_adapter_radio_last_event_type =
      adapter.radio_last_event_type;
  snapshot.xbox_wireless_adapter_radio_last_wcid = adapter.radio_last_wcid;
  snapshot.xbox_wireless_adapter_radio_last_frame_type =
      adapter.radio_last_frame_type;
  snapshot.xbox_wireless_adapter_radio_last_frame_subtype =
      adapter.radio_last_frame_subtype;
  memcpy(snapshot.xbox_wireless_adapter_radio_last_source,
         adapter.radio_last_source, 6);
  memcpy(snapshot.xbox_wireless_adapter_radio_last_destination,
         adapter.radio_last_destination, 6);
  snapshot.xbox_wireless_adapter_radio_init_phase = adapter.radio_init_phase;
  snapshot.xbox_wireless_adapter_radio_init_error = adapter.radio_init_error;
  snapshot.xbox_wireless_adapter_radio_write_submit_count = adapter.radio_write_submit_count;
  snapshot.xbox_wireless_adapter_radio_write_success_count = adapter.radio_write_success_count;
  snapshot.xbox_wireless_adapter_radio_write_fail_count = adapter.radio_write_fail_count;
  snapshot.xbox_wireless_adapter_radio_efuse_poll_count =
      adapter.radio_efuse_poll_count;
  snapshot.xbox_wireless_adapter_radio_init_context =
      adapter.radio_init_context;
  snapshot.xbox_wireless_adapter_radio_channel_index =
      adapter.radio_channel_index;
  snapshot.xbox_wireless_adapter_radio_channel_power =
      adapter.radio_channel_power;
  memcpy(snapshot.xbox_wireless_adapter_radio_mac, adapter.radio_mac,
         sizeof(snapshot.xbox_wireless_adapter_radio_mac));
  snapshot.xbox_wireless_adapter_radio_mac_corrected =
      adapter.radio_mac_corrected;

  snapshot.xbox_wireless_adapter_poll_count = adapter.poll_count;
  snapshot.xbox_wireless_adapter_last_register = adapter.last_register;
  if (usb_xbox_wireless_adapter_transport_ready()) snapshot.ready = true;
  return snapshot;
}

const usbh_class_driver_t* usb_xinput_host_driver() {
  static const usbh_class_driver_t driver = {
    "XGH",
    usb_xinput_host_init,
    nullptr,
    usb_xinput_host_open,
    usb_xinput_host_set_config,
    usb_xinput_host_xfer_cb,
    usb_xinput_host_close,
  };
  return &driver;
}

#else

bool usb_xinput_host_init(void) { return true; }
void usb_xinput_host_task(void) {}
bool usb_xinput_host_open(uint8_t, uint8_t, tusb_desc_interface_t const*, uint16_t) { return false; }
bool usb_xinput_host_set_config(uint8_t, uint8_t) { return false; }
bool usb_xinput_host_xfer_cb(uint8_t, uint8_t, xfer_result_t, uint32_t) { return false; }
void usb_xinput_host_close(uint8_t) {}
bool usb_xinput_host_mounted(uint8_t, uint8_t) { return false; }
uint8_t usb_xinput_host_type(uint8_t, uint8_t) { return USB_XINPUT_HOST_UNKNOWN; }
bool usb_xinput_host_start(uint8_t, uint8_t) { return false; }
bool usb_xinput_host_send_xgip_rumble(uint8_t, uint8_t, uint8_t, uint8_t) { return false; }
bool usb_xinput_host_send_xid_rumble(uint8_t, uint8_t, uint8_t, uint8_t) { return false; }
bool usb_xinput_host_send_switch2_rumble(uint8_t, uint8_t, uint8_t, uint8_t) { return false; }
bool usb_xinput_host_send_report(uint8_t, uint8_t, const uint8_t*, uint16_t) { return false; }
UsbXInputHostStatus usb_xinput_host_status() {
  UsbXInputHostStatus status = {};
#if defined(ENABLE_USB_XINPUT_HOST) || defined(ENABLE_USB_XINPUT_AUTH_HOST)
  status.supported = true;
#endif
  return status;
}
const usbh_class_driver_t* usb_xinput_host_driver() { return nullptr; }

#endif
