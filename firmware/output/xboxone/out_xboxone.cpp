/*
 * SPDX-License-Identifier: MIT
 * SPDX-FileCopyrightText: Portions Copyright (c) 2024 OpenStickCommunity
 *
 * Xbox One/XGIP output for Reflex Adapt. This intentionally preserves the
 * donor XGIP sequencing used by GP2040-CE instead of re-inventing auth.
 */

#include "../../product_config.h"

#include "out_xboxone.h"

// Adafruit TinyUSB exposes these optional raw descriptor hooks from its
// generated descriptor callback. Xbox consoles are sensitive to byte-exact
// PDP descriptors, so bypass descriptor synthesis for this output mode.
extern uint8_t const* (*tud_descriptor_device_hook)(void);
extern uint8_t const* (*tud_descriptor_configuration_hook)(uint8_t index);
extern uint16_t const* (*tud_descriptor_string_hook)(uint8_t index, uint16_t langid);

#if defined(ADAPT_OUTPUT_USB_DEVICE) && defined(ENABLE_EXPERIMENTAL_XBOXONE_OUTPUT)

#include <Arduino.h>
#include <string.h>

extern uint8_t TinyUSB_Port_GetSerialNumber(uint8_t serial_id[16]);

#include "../../core/button_map_mode.h"
#include "../../core/controller_frame_state.h"
#include "../../core/controller_settings_state.h"
#if defined(ADAPT_CAP_DIRECTIONAL_HOTKEYS)
#include "../output_directional_hotkeys.h"
#endif
#include "../../core/rumble_test_runtime.h"
#include "../../core/usb_poll_alignment.h"
#include "../../core/device_runtime_state.h"
#include "../../input/usb_bt_composite/usb_bt_output_routing.h"
#include "../auth/xbone_auth_passthrough.h"
#include "../output_capabilities.h"
#include "../output_runtime_state.h"
#include "../xinput/xinput_dpad_and_stick_modes.h"
#include "xgip_protocol.h"
#include "xboxone_report_codec.h"
#include "out_xboxone_windows.h"

namespace {

constexpr uint8_t kEndpointSize = 64;
constexpr uint32_t kAnnounceDelayMs = 500;
constexpr uint32_t kKeepaliveMs = 15000;
constexpr uint32_t kReportQueueIntervalMs = 35;
constexpr uint32_t kAckTimeoutMs = 2000;

enum XboxOneDriverState : uint8_t {
  XBONE_READY_ANNOUNCE = 0,
  XBONE_WAIT_DESCRIPTOR_REQUEST = 1,
  XBONE_SEND_DESCRIPTOR = 2,
  XBONE_SETUP_AUTH = 3,
  XBONE_AUTH_DONE = 4,
  XBONE_NOT_READY = 5,
};

struct __attribute__((packed)) XboxOneGamepadReport {
  GipHeader header;
  uint8_t sync : 1;
  uint8_t guide : 1;
  uint8_t start : 1;
  uint8_t back : 1;
  uint8_t a : 1;
  uint8_t b : 1;
  uint8_t x : 1;
  uint8_t y : 1;
  uint8_t dpadUp : 1;
  uint8_t dpadDown : 1;
  uint8_t dpadLeft : 1;
  uint8_t dpadRight : 1;
  uint8_t leftShoulder : 1;
  uint8_t rightShoulder : 1;
  uint8_t leftThumbClick : 1;
  uint8_t rightThumbClick : 1;
  uint16_t leftTrigger;
  uint16_t rightTrigger;
  int16_t leftStickX;
  int16_t leftStickY;
  int16_t rightStickX;
  int16_t rightStickY;
  uint8_t reserved[18];
};

struct QueuedReport {
  uint8_t data[kEndpointSize];
  uint16_t len;
};

struct __attribute__((packed)) OsCompatibleIdDescriptorSingle {
  uint32_t totalLength;
  uint16_t version;
  uint16_t index;
  uint8_t totalSections;
  uint8_t reserved[7];
  uint8_t firstInterfaceNumber;
  uint8_t reserved2;
  uint8_t compatibleId[8];
  uint8_t subCompatibleId[8];
  uint8_t reserved3[6];
};

// Early 0x0101 builds let Windows cache osvc=0 before XGIP10 was available.
// Keep 0x0102 so Windows performs a fresh Microsoft OS descriptor query.
constexpr uint8_t kDeviceDescriptor[] = {
  0x12, 0x01, 0x00, 0x02, 0xFF, 0xFF, 0xFF, 0x40,
  0x6F, 0x0E, 0xA4, 0x02, 0x02, 0x01, 0x01, 0x02,
  0x03, 0x01,
};

constexpr uint8_t kDeviceQualifierDescriptor[] = {
  0x0A, 0x06, 0x00, 0x02, 0xFF, 0xFF, 0xFF, 0x40,
  0x01, 0x00,
};

constexpr uint8_t kConfigDescriptor[] = {
  0x09, 0x02, 0x20, 0x00, 0x01, 0x01, 0x00, 0xA0, 0xFA,
  0x09, 0x04, 0x00, 0x00, 0x02, 0xFF, 0x47, 0xD0, 0x00,
  0x07, 0x05, 0x81, 0x03, 0x40, 0x00, 0x01,
  0x07, 0x05, 0x02, 0x03, 0x40, 0x00, 0x01,
};

uint8_t const* xboxoneDeviceDescriptorHook() {
  return xboxone_windows_multi_enabled()
      ? xboxone_windows_multi_device_descriptor() : kDeviceDescriptor;
}

uint8_t const* xboxoneConfigurationDescriptorHook(uint8_t index) {
  (void)index;
  return xboxone_windows_multi_enabled()
      ? xboxone_windows_multi_configuration_descriptor() : kConfigDescriptor;
}

constexpr uint16_t kLanguageStringDescriptor[] = {0x0304, 0x0409};
constexpr uint8_t kMicrosoftOsStringDescriptor[] = {
  0x12, 0x03,
  'M', 0x00, 'S', 0x00, 'F', 0x00, 'T', 0x00,
  '1', 0x00, '0', 0x00, '0', 0x00, 0x20, 0x00,
};
constexpr char kManufacturerString[] = "Performance Designed Products";
constexpr char kProductString[] = "PDP Wired Controller for Xbox One - Stealth Series | Phantom Black";
char xboxOneSerialString[17] = {};
constexpr uint8_t kSecurityMethodString[] =
  "Xbox Security Method 3, Version 1.00, \xA9 2005 Microsoft Corporation. All rights reserved.";
CFG_TUSB_MEM_ALIGN uint16_t stringDescriptorBuffer[128] = {};

const char* getXboxOneSerialString() {
  if (xboxOneSerialString[0] == '\0') {
    uint8_t uniqueId[16] = {};
    const uint8_t length = TinyUSB_Port_GetSerialNumber(uniqueId);
    constexpr char kHex[] = "0123456789ABCDEF";
    for (uint8_t i = 0; i < 8; ++i) {
      const uint8_t value = i < length ? uniqueId[i] : 0;
      xboxOneSerialString[i * 2] = kHex[value >> 4];
      xboxOneSerialString[i * 2 + 1] = kHex[value & 0x0F];
    }
  }
  return xboxOneSerialString;
}

uint16_t const* xboxoneStringDescriptorHook(uint8_t index, uint16_t langid) {
  (void)langid;
  // Windows asks for iManufacturer while Xbox One/Series does not. The 0xEE
  // Microsoft OS string and its vendor request are shared by both hosts, so
  // neither may bypass the console donor exchange.
  if (index == 1 && !xboxone_windows_multi_enabled()) {
    xbone_auth_passthrough_reset();
    xbone_auth_passthrough_mark_authenticated();
  }
  if (index == 0) {
    return kLanguageStringDescriptor;
  }
  if (index == 0xEE) {
    return reinterpret_cast<uint16_t const*>(kMicrosoftOsStringDescriptor);
  }

  const char* source = nullptr;
  if (index == 1) {
    source = xboxone_usb_manufacturer();
  } else if (index == 2) {
    source = xboxone_usb_product();
  } else if (index == 3) {
    source = xboxone_usb_serial();
  } else if (index == 4) {
    source = reinterpret_cast<const char*>(kSecurityMethodString);
  } else {
    return nullptr;
  }

  size_t chars = 0;
  while (source[chars] != 0 && chars < 126) {
    stringDescriptorBuffer[chars + 1] = static_cast<uint8_t>(source[chars]);
    ++chars;
  }
  stringDescriptorBuffer[0] = (TUSB_DESC_STRING << 8) | (2 * chars + 2);
  return stringDescriptorBuffer;
}

constexpr uint8_t kAnnouncePacket[] = {
  0x00, 0x2a, 0x00, 0xff, 0xff, 0xff, 0x00, 0x00,
  0xdf, 0x33, 0x14, 0x00, 0x01, 0x00, 0x01, 0x00,
  0x17, 0x01, 0x02, 0x00, 0x01, 0x00, 0x01, 0x00,
  0x01, 0x00, 0x01, 0x00
};

constexpr uint8_t kXboxOneDescriptor[] = {
  0x10, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xCA, 0x00,
  0x8B, 0x00, 0x16, 0x00, 0x1F, 0x00, 0x20, 0x00,
  0x27, 0x00, 0x2D, 0x00, 0x4A, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x01,
  0x00, 0x00, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00,
  0x06, 0x01, 0x02, 0x03, 0x04, 0x06, 0x07, 0x05,
  0x01, 0x04, 0x05, 0x06, 0x0A, 0x01, 0x1A, 0x00,
  0x57, 0x69, 0x6E, 0x64, 0x6F, 0x77, 0x73, 0x2E,
  0x58, 0x62, 0x6F, 0x78, 0x2E, 0x49, 0x6E, 0x70,
  0x75, 0x74, 0x2E, 0x47, 0x61, 0x6D, 0x65, 0x70,
  0x61, 0x64, 0x04, 0x56, 0xFF, 0x76, 0x97, 0xFD,
  0x9B, 0x81, 0x45, 0xAD, 0x45, 0xB6, 0x45, 0xBB,
  0xA5, 0x26, 0xD6, 0x2C, 0x40, 0x2E, 0x08, 0xDF,
  0x07, 0xE1, 0x45, 0xA5, 0xAB, 0xA3, 0x12, 0x7A,
  0xF1, 0x97, 0xB5, 0xE7, 0x1F, 0xF3, 0xB8, 0x86,
  0x73, 0xE9, 0x40, 0xA9, 0xF8, 0x2F, 0x21, 0x26,
  0x3A, 0xCF, 0xB7, 0xFE, 0xD2, 0xDD, 0xEC, 0x87,
  0xD3, 0x94, 0x42, 0xBD, 0x96, 0x1A, 0x71, 0x2E,
  0x3D, 0xC7, 0x7D, 0x02, 0x17, 0x00, 0x20, 0x20,
  0x00, 0x01, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x17, 0x00, 0x09, 0x3C, 0x00,
  0x01, 0x00, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00
};

constexpr uint8_t kAuthReady[] = {0x01, 0x00};
constexpr uint8_t kGuideOn[] = {0x01, 0x5b};
constexpr uint8_t kGuideOff[] = {0x00, 0x5b};
constexpr uint8_t kIdlePayload[] = {
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xff, 0xff,
  0x00, 0x00, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
};

constexpr OsCompatibleIdDescriptorSingle kDevCompatId = {
  sizeof(OsCompatibleIdDescriptorSingle),
  0x0100,
  0x0004,
  1,
  {0},
  0,
  0x01,
  {'X','G','I','P','1','0',0,0},
  {0},
  {0}
};

Adafruit_USBD_XboxOne* xboxOneDevice = nullptr;
XboxOneDriverState driverState = XBONE_NOT_READY;
XboxOneOutputStatus status = {};
XGIPProtocol incoming;
XGIPProtocol outgoing;
QueuedReport reportQueue[8] = {};
uint8_t queueHead = 0;
uint8_t queueTail = 0;
uint32_t lastQueueSendMs = 0;
uint32_t announceStartMs = 0;
uint32_t keepaliveMs = 0;
uint32_t ackWaitStartMs = 0;
bool waitingAck = false;
bool consoleAuthBackpressured = false;
bool consoleAckBackpressured = false;
bool epOutNeedsArm = false;
bool dongleAuthPacketActive = false;
uint32_t authDonorMountCount = 0;
bool authDonorReady = false;
// The console set the adapter up again while an earlier sign-in still holds, as
// it may after sleeping.
bool resumedSession = false;

uint8_t keepaliveSequence = 1;
uint8_t inputSequence = 1;
uint8_t virtualKeySequence = 1;
bool guidePressed = false;
uint8_t lastReport[sizeof(XboxOneGamepadReport)] = {};
uint8_t epIn = 0;
uint8_t epOut = 0;
CFG_TUSB_MEM_ALIGN uint8_t epOutBuffer[kEndpointSize] = {};
CFG_TUSB_MEM_ALIGN uint8_t controlBuffer[255] = {};
uint8_t itfNum = 0;
bool interfaceBeginAttempted = false;
bool interfaceBeginOk = false;
uint32_t descriptorQueryCount = 0;
uint32_t descriptorBuildCount = 0;
uint32_t descriptorFailureCount = 0;
uint32_t setupRequestCount = 0;

bool queueEmpty() {
  return queueHead == queueTail;
}

bool queueFull() {
  return static_cast<uint8_t>((queueHead + 1) % 8) == queueTail;
}

bool sendXboxOneUsb(const uint8_t* report, uint16_t len) {
  if (report == nullptr || len == 0 || epIn == 0 || !tud_ready() ||
      usbd_edpt_busy(0, epIn)) {
    return false;
  }
  if (!usbd_edpt_claim(0, epIn)) {
    return false;
  }
  const bool ok = usbd_edpt_xfer(0, epIn, const_cast<uint8_t*>(report), len);
  usbd_edpt_release(0, epIn);
  if (ok) {
    status.out_count++;
  }
  return ok;
}

bool queueXboxOneReport(const uint8_t* report, uint16_t len) {
  if (report == nullptr || len == 0 || len > sizeof(reportQueue[0].data)) {
    status.queue_drop_count++;
    return false;
  }
  if (queueFull()) {
    status.queue_drop_count++;
    return false;
  }
  memcpy(reportQueue[queueHead].data, report, len);
  reportQueue[queueHead].len = len;
  queueHead = static_cast<uint8_t>((queueHead + 1) % 8);
  status.queue_count++;
  return true;
}

// generatePacket() sets the length, so it has to run before the length is read.
bool sendPacket(XGIPProtocol& packet) {
  const uint8_t* bytes = packet.generatePacket();
  return sendXboxOneUsb(bytes, packet.getPacketLength());
}

bool queuePacket(XGIPProtocol& packet) {
  const uint8_t* bytes = packet.generatePacket();
  return queueXboxOneReport(bytes, packet.getPacketLength());
}

void clearQueue() {
  queueHead = queueTail = 0;
  memset(reportQueue, 0, sizeof(reportQueue));
}

void restartAuthHandshakeForDonorEpoch(uint32_t now) {
  driverState = XBONE_READY_ANNOUNCE;
  incoming.reset();
  outgoing.reset();
  clearQueue();
  lastQueueSendMs = 0;
  announceStartMs = now;
  ackWaitStartMs = 0;
  waitingAck = false;
  consoleAuthBackpressured = false;
  consoleAckBackpressured = false;
  dongleAuthPacketActive = false;
  status.auth_donor_restart_count++;
}

void serviceAuthDonorEpoch(uint32_t now) {
  const XboxOneAuthSidecarStatus donor = xbone_auth_passthrough_status();
  const bool donorReady = donor.mounted && donor.dongle_ready;
  const bool epochChanged = donor.mount_count != authDonorMountCount;
  const bool donorDropped = authDonorReady && !donorReady;

  authDonorMountCount = donor.mount_count;
  authDonorReady = donorReady;
  if (xbone_auth_passthrough_authenticated() ||
      (!epochChanged && !donorDropped)) {
    return;
  }

  if (driverState == XBONE_READY_ANNOUNCE) {
    announceStartMs = now;
    return;
  }
  restartAuthHandshakeForDonorEpoch(now);
}

void processReportQueue(uint32_t now) {
  if (queueEmpty()) {
    return;
  }
  if (lastQueueSendMs != 0 && (now - lastQueueSendMs) < kReportQueueIntervalMs) {
    return;
  }
  if (sendXboxOneUsb(reportQueue[queueTail].data, reportQueue[queueTail].len)) {
    memcpy(lastReport, reportQueue[queueTail].data,
           min((size_t)reportQueue[queueTail].len, sizeof(lastReport)));
    queueTail = static_cast<uint8_t>((queueTail + 1) % 8);
    lastQueueSendMs = now;
  }
}
bool armXboxOneOutEndpoint() {
  if (epOut == 0) {
    return false;
  }
  if (usbd_edpt_busy(0, epOut)) {
    epOutNeedsArm = false;
    return true;
  }
  if (usbd_edpt_xfer(0, epOut, epOutBuffer, sizeof(epOutBuffer))) {
    epOutNeedsArm = false;
    return true;
  }
  epOutNeedsArm = true;
  return false;
}

bool retryBackpressuredConsoleAuth() {
  if (!consoleAuthBackpressured) {
    return true;
  }
  status.auth_console_retry_count++;
  if (!xbone_auth_passthrough_submit_console_packet(
          incoming.getCommand(), incoming.getSequence(), incoming.getData(),
          incoming.getDataLength())) {
    return false;
  }
  status.auth_console_count++;
  incoming.reset();

  consoleAuthBackpressured = false;
  return true;
}


bool processConsoleIncomingPacket() {
  if (incoming.ackRequired()) {
    if (queueFull()) {
      return false;
    }
    const uint8_t* ack = incoming.generateAckPacket();
    const uint16_t ackLength = incoming.getPacketLength();
    xbone_auth_trace_record(XBONE_TRACE_TO_CONSOLE_RAW, ack, ackLength,
                            GIP_ACK_RESPONSE, incoming.getSequence(),
                            nullptr, 0);
    if (!queueXboxOneReport(ack, ackLength)) {
      return false;
    }
  }

  const uint8_t command = incoming.getCommand();
  if (command == GIP_ACK_RESPONSE) {
    waitingAck = false;
  } else if (command == GIP_DEVICE_DESCRIPTOR) {
    outgoing.reset();
    outgoing.setAttributes(GIP_DEVICE_DESCRIPTOR, incoming.getSequence(), 1, 1, 0);
    outgoing.setData(kXboxOneDescriptor, sizeof(kXboxOneDescriptor));
    driverState = XBONE_SEND_DESCRIPTOR;
  } else if (command == GIP_CMD_LED_ON) {
    if (driverState == XBONE_WAIT_DESCRIPTOR_REQUEST) {
      outgoing.reset();
      outgoing.setAttributes(GIP_DEVICE_DESCRIPTOR, incoming.getSequence(), 1, 1, 0);
      outgoing.setData(kXboxOneDescriptor, sizeof(kXboxOneDescriptor));
      driverState = XBONE_SEND_DESCRIPTOR;
    }
  } else if (command == GIP_CMD_RUMBLE) {
    XboxOneRumbleFeedback feedback = {};
    if (xboxone_decode_rumble_payload(
            incoming.getData(), incoming.getDataLength(), &feedback)) {
      // The shared controller-feedback path currently carries the standard
      // large/small motors. Keep impulse-trigger values decoded for future
      // four-motor routing without misrepresenting them as main-motor power.
      rumbleRuntimeSetHostFeedback(
          0, xboxone_rumble_level_to_u8(feedback.left_motor),
          xboxone_rumble_level_to_u8(feedback.right_motor), false);
      const uint32_t durationMs = xboxone_rumble_duration_ms(feedback);
      rumbleRuntimeSetHostFeedbackDurations(0, durationMs, durationMs);
    }
  } else if (command == GIP_AUTH || command == GIP_FINAL_AUTH) {
    // A real console authentication command overrides the provisional PC
    // fingerprint. Never bypass a console merely because it read a string.
    if (incoming.getDataLength() == sizeof(kAuthReady) &&
        memcmp(incoming.getData(), kAuthReady, sizeof(kAuthReady)) == 0) {
      xbone_auth_passthrough_mark_authenticated();
      driverState = XBONE_AUTH_DONE;
    } else if (resumedSession || xbone_auth_passthrough_authenticated()) {
      // The console wants a sign-in for its new session (after standby wake,
      // either with or without a USB bus reset).
      resumedSession = false;
      xbone_auth_passthrough_restart_session();
      driverState = XBONE_SETUP_AUTH;
    } else if (!xbone_auth_passthrough_authenticated() &&
               driverState != XBONE_SETUP_AUTH) {
      driverState = XBONE_SETUP_AUTH;
    }
    if (!incoming.getChunked() || incoming.endOfChunk()) {
      if (xbone_auth_passthrough_submit_console_packet(
              command, incoming.getSequence(), incoming.getData(),
              incoming.getDataLength())) {
        status.auth_console_count++;
        incoming.reset();
      } else {
        consoleAuthBackpressured = true;
        status.auth_console_backpressure_count++;
        return false;
      }
    }
  }
  return true;
}
void setAckWait(uint32_t now) {
  waitingAck = true;
  ackWaitStartMs = now;
}

void initGamepadHeader(XboxOneGamepadReport& report, uint8_t sequence) {
  memset(&report, 0, sizeof(report));
  report.header.command = GIP_INPUT_REPORT;
  report.header.sequence = sequence;
  report.header.length = sizeof(report) - sizeof(GipHeader);
}

int16_t convertAxis16(int16_t value, analog_stick_precision precision) {
  switch (precision) {
    case ANALOG_STICK_PRECISION_8: {
      const int16_t clamped = constrain(value, (int16_t)-128, (int16_t)127);
      if (clamped <= -128) return INT16_MIN;
      if (clamped >= 127) return INT16_MAX;
      return static_cast<int16_t>(clamped * 256);
    }
    case ANALOG_STICK_PRECISION_12:
      return static_cast<int16_t>(constrain(value, (int16_t)-2048, (int16_t)2047) * 16);
    case ANALOG_STICK_PRECISION_16:
    default:
      return value;
  }
}

void mapXboxOneReport(uint8_t port, XboxOneGamepadReport& report) {
  initGamepadHeader(report, inputSequence);

  const controller_state_t& frame = controllerFrameConst(port);
  const bool positionMapActive = effectivePositionButtonMap(
    deviceMode,
    get_effective_output_mode(),
    is_nso_special_active(),
    button_map_mode);
  const uint32_t faceButtons = output_apply_n64_c_buttons_to_face_buttons(
    applyNintendoPositionButtonMap(frame.digital_buttons, positionMapActive),
    frame);
  report.a = (faceButtons & INPUT_A) != 0;
  report.b = (faceButtons & INPUT_B) != 0;
  report.x = (faceButtons & INPUT_X) != 0;
  report.y = (faceButtons & INPUT_Y) != 0;
  report.leftShoulder = frame.L1;
  report.rightShoulder = frame.R1;
  report.leftThumbClick = frame.L3;
  report.rightThumbClick = frame.R3;
  report.start = frame.START;
  report.back = output_n64_c_backing_select(frame);
  report.leftTrigger = frame.HAS_ANALOG_TRIGGERS
      ? xboxone_scale_trigger_8_to_10(frame.ANALOG_L2)
      : (frame.L2 ? 0x03FF : 0);
  report.rightTrigger = frame.HAS_ANALOG_TRIGGERS
      ? xboxone_scale_trigger_8_to_10(frame.ANALOG_R2)
      : (output_n64_c_backing_r2(frame) ? 0x03FF : 0);
  int16_t lx = convertAxis16(frame.LX, frame.sticks_precision_bits);
  int16_t ly = convertAxis16(frame.LY, frame.sticks_precision_bits);
  int16_t rx = convertAxis16(frame.RX, frame.sticks_precision_bits);
  int16_t ry = convertAxis16(frame.RY, frame.sticks_precision_bits);
  struct { uint8_t dpad_up, dpad_down, dpad_left, dpad_right; } dpad{};
  apply_xinput_dpad_and_stick_modes(port, frame, dpad, lx, ly, rx, ry);
  report.dpadUp = dpad.dpad_up;
  report.dpadDown = dpad.dpad_down;
  report.dpadLeft = dpad.dpad_left;
  report.dpadRight = dpad.dpad_right;
  report.leftStickX = lx;
  report.leftStickY = static_cast<int16_t>(~ly);
  report.rightStickX = rx;
  report.rightStickY = static_cast<int16_t>(~ry);
#if defined(ADAPT_CAP_DIRECTIONAL_HOTKEYS)
  applyDirectionalXboxOneHotkeys(report, directionalHotkeyOutputButtons(port));
#endif
}

bool sendVirtualKeycode(bool pressed) {
  uint8_t payload[2] = {};
  memcpy(payload, pressed ? kGuideOn : kGuideOff, sizeof(payload));
  outgoing.reset();
  uint8_t sequence = ++virtualKeySequence;
  if (sequence == 0) {
    sequence = virtualKeySequence = 1;
  }
  outgoing.setAttributes(GIP_VIRTUAL_KEYCODE, sequence, 1, 0, 0);
  outgoing.setData(payload, sizeof(payload));
  return sendPacket(outgoing);
}

void sendKeepalive(uint32_t now) {
  static const uint8_t keepalivePayload[] = {0x80, 0x00, 0x00, 0x00};
  if ((now - keepaliveMs) <= kKeepaliveMs) {
    return;
  }
  outgoing.reset();
  outgoing.setAttributes(GIP_KEEPALIVE, keepaliveSequence, 1, 0, 0);
  outgoing.setData(keepalivePayload, sizeof(keepalivePayload));
  if (sendPacket(outgoing)) {
    keepaliveMs = now;
    keepaliveSequence++;
    if (keepaliveSequence == 0) {
      keepaliveSequence = 1;
    }
  }
}

void updateDriverState(uint32_t now) {
  serviceAuthDonorEpoch(now);

  if (consoleAckBackpressured) {
    if (incoming.ackRequired() && queueFull()) {
      return;
    }
    consoleAckBackpressured = false;
    if (!processConsoleIncomingPacket()) {
      return;
    }
  }

  if (!retryBackpressuredConsoleAuth()) {
    return;
  }
  if (epOutNeedsArm && !armXboxOneOutEndpoint()) {
    return;
  }

  processReportQueue(now);
  if (waitingAck) {
    if ((now - ackWaitStartMs) < kAckTimeoutMs) {
      return;
    }
    waitingAck = false;
  }

  switch (driverState) {
    case XBONE_READY_ANNOUNCE:
      // Xbox authentication starts immediately after the announce/descriptor
      // exchange. Do not let the console begin that one-shot challenge until
      // the wired donor has completed its own GIP setup.
      if (!xbone_auth_passthrough_authenticated() &&
          !xbone_auth_passthrough_ready()) {
        announceStartMs = now;
        break;
      }
      if ((now - announceStartMs) > kAnnounceDelayMs) {
        uint8_t announce[sizeof(kAnnouncePacket)] = {};
        memcpy(announce, kAnnouncePacket, sizeof(announce));
        announce[3] = now & 0xFF;
        announce[4] = (now >> 8) & 0xFF;
        announce[5] = (now >> 16) & 0xFF;
        outgoing.reset();
        outgoing.setAttributes(GIP_ANNOUNCE, 1, 1, 0, 0);
        outgoing.setData(announce, sizeof(announce));
        queuePacket(outgoing);
        driverState = XBONE_WAIT_DESCRIPTOR_REQUEST;
      }
      break;
    case XBONE_SEND_DESCRIPTOR:
      if (queuePacket(outgoing)) {
        if (outgoing.endOfChunk()) {
          driverState = xbone_auth_passthrough_authenticated()
              ? XBONE_AUTH_DONE : XBONE_SETUP_AUTH;
        }
        if (outgoing.getPacketAck()) {
          setAckWait(now);
        }
      }
      break;
    case XBONE_SETUP_AUTH: {
      // Never remove or advance an auth aggregate until the bounded USB IN
      // queue can accept its next chunk.
      if (queueFull()) {
        status.auth_dongle_backpressure_count++;
        break;
      }
      if (!dongleAuthPacketActive) {
        XboxOneAuthPacket packet = {};
        if (!xbone_auth_passthrough_take_dongle_packet(&packet)) {
          break;
        }
        const bool isChunked = packet.length > XGIP_MAX_CHUNK_SIZE;
        outgoing.reset();
        outgoing.setAttributes(packet.command, packet.sequence, 1, isChunked, 1);
        outgoing.setData(packet.data, packet.length);
        dongleAuthPacketActive = true;
        status.auth_dongle_count++;
      }
      const uint8_t* chunk = outgoing.generatePacket();
      const uint16_t chunkLength = outgoing.getPacketLength();
      const bool finished = !outgoing.getChunked() || outgoing.endOfChunk();
      xbone_auth_trace_record(XBONE_TRACE_TO_CONSOLE_RAW, chunk, chunkLength,
                              outgoing.getCommand(), outgoing.getSequence(),
                              nullptr, 0);
      queueXboxOneReport(chunk, chunkLength);
      if (outgoing.getPacketAck()) {
        setAckWait(now);
      }
      if (finished) {
        dongleAuthPacketActive = false;
      }
      break;
    }
    default:
      break;
  }
}

void resetRuntimeState() {
  driverState = XBONE_NOT_READY;
  memset(&status, 0, sizeof(status));
  status.supported = true;
  incoming.reset();
  outgoing.reset();
  clearQueue();
  lastQueueSendMs = 0;
  announceStartMs = millis();
  keepaliveMs = millis();
  ackWaitStartMs = 0;
  waitingAck = false;
  consoleAuthBackpressured = false;
  consoleAckBackpressured = false;
  epOutNeedsArm = false;
  dongleAuthPacketActive = false;
  authDonorMountCount = 0;
  authDonorReady = false;
  resumedSession = false;
  keepaliveSequence = 1;
  inputSequence = 1;
  virtualKeySequence = 1;
  guidePressed = false;
  memset(lastReport, 0, sizeof(lastReport));
  epIn = 0;
  epOut = 0;
  itfNum = 0;
}

}  // namespace

bool xboxone_windows_multi_persona_selected() {
#if defined(ADAPT_CAP_MULTI_SOURCE_CONTROLLER_INPUT) && defined(ENABLE_UNSAFE_WINDOWS_MULTI_GIP)
  return configuredOutputMode == OUTPUT_AUTO &&
         autoDetectState == AUTO_STATE_WINDOWS &&
         get_effective_output_mode() == OUTPUT_XBOXONE;
#else
  return false;
#endif
}

uint16_t xboxone_build_gamepad_report(
    uint8_t port, uint8_t sequence, uint8_t* buffer, uint16_t buffer_size) {
  if (!buffer || buffer_size < sizeof(XboxOneGamepadReport)) return 0;
  XboxOneGamepadReport report = {};
  mapXboxOneReport(port, report);
  report.header.sequence = sequence == 0 ? 1 : sequence;
  memcpy(buffer, &report, sizeof(report));
  return sizeof(report);
}

const uint8_t* xboxone_shared_announce_packet(uint16_t* length) {
  if (length) *length = sizeof(kAnnouncePacket);
  return kAnnouncePacket;
}

const uint8_t* xboxone_shared_device_descriptor(uint16_t* length) {
  if (length) *length = sizeof(kXboxOneDescriptor);
  return kXboxOneDescriptor;
}

const char* xboxone_usb_manufacturer() {
  return xboxone_windows_multi_enabled() ? "MiSTerAddons" : kManufacturerString;
}

const char* xboxone_usb_product() {
  return xboxone_windows_multi_enabled()
      ? "Reflex Adapt Modern2USB GIP" : kProductString;
}

const char* xboxone_usb_serial() {
  return xboxone_windows_multi_enabled()
      ? xboxone_windows_multi_serial() : getXboxOneSerialString();
}

Adafruit_USBD_XboxOne::Adafruit_USBD_XboxOne(uint8_t interval_ms)
  : _interval_ms(interval_ms) {}

bool Adafruit_USBD_XboxOne::begin(void) {
  interfaceBeginAttempted = true;
  interfaceBeginOk = TinyUSBDevice.addInterface(*this);
  if (!interfaceBeginOk) {
    return false;
  }
  TinyUSBDevice.setVersion(0x0200);
  TinyUSBDevice.setDeviceVersion(
      xboxone_windows_multi_enabled()
          ? xboxone_windows_multi_device_version() : 0x0102);
  TinyUSBDevice.setMaxPacketSize0(64);
  xboxOneDevice = this;
  return true;
}

bool Adafruit_USBD_XboxOne::ready(void) {
  if (xboxone_windows_multi_enabled()) return tud_ready();
  return epIn != 0 && tud_ready() && !usbd_edpt_busy(0, epIn);
}

bool Adafruit_USBD_XboxOne::sendReport(uint8_t port) {
  return xboxone_windows_multi_enabled()
      ? xboxone_windows_multi_send_report(port)
      : xboxone_send_report_for_port(port);
}

uint16_t Adafruit_USBD_XboxOne::getInterfaceDescriptor(uint8_t itfnum, uint8_t* buf, uint16_t bufsize) {
  if (xboxone_windows_multi_enabled()) {
    return xboxone_windows_multi_interface_descriptor(
        itfnum, buf, bufsize, &_endpoint_in, &_endpoint_out);
  }
  (void)itfnum;
  const uint16_t headerSize = 9;
  const uint16_t len = sizeof(kConfigDescriptor) - headerSize;
  if (buf == nullptr) {
    descriptorQueryCount++;
    return len;
  }
  descriptorBuildCount++;
  if (bufsize < len) {
    descriptorFailureCount++;
    return 0;
  }

  memcpy(buf, kConfigDescriptor + headerSize, len);
  itfNum = TinyUSBDevice.allocInterface(1);
  const uint8_t allocIn = TinyUSBDevice.allocEndpoint(TUSB_DIR_IN);
  // The native PDP Xbox One identity is not endpoint-agnostic: it exposes
  // interface 0 with interrupt endpoints 0x81 and 0x02. Adafruit's IN and OUT
  // allocators both begin at endpoint 1, so reserve the unused OUT 0x01 before
  // claiming the required OUT 0x02. Console enumeration stopped before
  // SET_CONFIGURATION when this descriptor was rewritten to 0x81/0x01.
  const uint8_t reservedOut = TinyUSBDevice.allocEndpoint(TUSB_DIR_OUT);
  const uint8_t allocOut = TinyUSBDevice.allocEndpoint(TUSB_DIR_OUT);
  if (itfNum != 0 || allocIn != 0x81 || reservedOut != 0x01 || allocOut != 0x02) {
    descriptorFailureCount++;
    epIn = 0;
    epOut = 0;
    return 0;
  }
  epIn = 0x81;
  epOut = 0x02;
  _endpoint_in = epIn;
  _endpoint_out = epOut;

  buf[2] = itfNum;
  buf[11] = epIn;
  buf[18] = epOut;
  return len;
}

bool xboxone_vendor_control_xfer_cb(uint8_t rhport, uint8_t stage, const tusb_control_request_t* request) {
  if (stage != CONTROL_STAGE_SETUP) {
    return true;
  }

  if (request == nullptr) {
    return false;
  }
  status.control_count++;
  status.last_control_type = request->bmRequestType;
  status.last_control_request = request->bRequest;
  status.last_control_value = request->wValue;
  status.last_control_index = request->wIndex;
  status.last_control_length = request->wLength;

  const uint16_t capacity = min(
      static_cast<uint16_t>(sizeof(controlBuffer)), request->wLength);
  memset(controlBuffer, 0, capacity);
  if (request->bmRequestType == 0xC0 &&
      request->bRequest == 0x20 &&
      request->wIndex == 0x0004) {
    // Windows and Xbox consoles both request this XGIP10 descriptor. Serving
    // it is not host proof and must not mutate authentication state.
    if (xboxone_windows_multi_enabled()) {
      const uint16_t responseLength =
          xboxone_windows_multi_write_compat_descriptor(
              controlBuffer, capacity);
      return responseLength != 0 && tud_control_xfer(
          rhport, request, controlBuffer, responseLength);
    } else {
      const uint16_t responseLength = min<uint16_t>(
          sizeof(kDevCompatId), capacity);
      memcpy(controlBuffer, &kDevCompatId, responseLength);
      return tud_control_xfer(
          rhport, request, controlBuffer, responseLength);
    }
  }

  // The Windows lab persona implements only the documented XGIP10 request.
  // Stall unknown vendor requests rather than returning cacheable zero data.
  if (xboxone_windows_multi_enabled()) return false;

  // Xbox hosts can issue additional vendor probes before configuration. The
  // reference driver completes them all. Return bounded zero-filled storage
  // for unknown requests instead of stalling enumeration or leaking stack
  // bytes as the reference implementation's scratch buffer can do.
  return tud_control_xfer(rhport, request, controlBuffer, capacity);
}

bool xboxone_send_report_for_port(uint8_t port) {
  const uint32_t now = millis();
  updateDriverState(now);
#ifdef ENABLE_INPUT_USB_BT
  const bool handover = usbBtHandoverReportActive();
#else
  constexpr bool handover = false;
#endif

  if (!xbone_auth_passthrough_authenticated()) {
    XboxOneGamepadReport idle = {};
    initGamepadHeader(idle, inputSequence);
    memcpy(reinterpret_cast<uint8_t*>(&idle) + sizeof(GipHeader),
           kIdlePayload,
           sizeof(kIdlePayload));
    const bool sent = sendXboxOneUsb(reinterpret_cast<const uint8_t*>(&idle), sizeof(idle));
    return !handover || sent;
  }

  sendKeepalive(now);

  const bool home = controllerFrameConst(port).HOME;
  if (home != guidePressed) {
    if (sendVirtualKeycode(home)) {
      guidePressed = home;
      // The separate Guide packet cannot acknowledge the neutral gamepad.
      return !handover;
    }
    if (handover) return false;
  }

  XboxOneGamepadReport report = {};
  mapXboxOneReport(port, report);
  if (!handover && memcmp(lastReport + sizeof(GipHeader),
             reinterpret_cast<const uint8_t*>(&report) + sizeof(GipHeader),
             sizeof(report) - sizeof(GipHeader)) == 0) {
    return false;
  }

  report.header.sequence = inputSequence + 1;
  if (report.header.sequence == 0) {
    report.header.sequence = 1;
  }

  if (sendXboxOneUsb(reinterpret_cast<const uint8_t*>(&report), sizeof(report))) {
    inputSequence = report.header.sequence;
    memcpy(lastReport, &report, sizeof(report));
    return true;
  }
  return false;
}

XboxOneOutputStatus xboxone_output_status() {
  if (xboxone_windows_multi_enabled()) return xboxone_windows_multi_status();
  status.mounted = epIn != 0;
  status.ready = epIn != 0 && tud_ready();
  status.auth_ready = xbone_auth_passthrough_authenticated();
  status.begin_attempted = interfaceBeginAttempted;
  status.begin_ok = interfaceBeginOk;
  status.usb_inited = tud_inited();
  status.usb_connected = tud_connected();
  status.usb_mounted = tud_mounted();
  status.usb_suspended = tud_suspended();
  status.descriptor_query_count = descriptorQueryCount;
  status.descriptor_build_count = descriptorBuildCount;
  status.descriptor_failure_count = descriptorFailureCount;
  status.setup_request_count = setupRequestCount;
  status.state = driverState;
  status.ep_in = epIn;
  status.ep_out = epOut;
  return status;
}

bool xboxone_output_announced() {
  return driverState != XBONE_READY_ANNOUNCE && driverState != XBONE_NOT_READY;
}

void xboxone_register_descriptor_hooks() {
  tud_descriptor_device_hook = xboxoneDeviceDescriptorHook;
  tud_descriptor_configuration_hook = xboxoneConfigurationDescriptorHook;
  tud_descriptor_string_hook = xboxoneStringDescriptorHook;
}

extern "C" {

void tud_setup_request_observed_cb(const tusb_control_request_t* request) {
  if (get_effective_output_mode() != OUTPUT_XBOXONE || request == nullptr) {
    return;
  }
  ++setupRequestCount;
  status.last_control_type = request->bmRequestType;
  status.last_control_request = request->bRequest;
  status.last_control_value = request->wValue;
  status.last_control_index = request->wIndex;
  status.last_control_length = request->wLength;
}

uint8_t const* tud_descriptor_device_qualifier_cb(void) {
  if (get_effective_output_mode() != OUTPUT_XBOXONE) {
    return nullptr;
  }
  if (xboxone_windows_multi_enabled()) {
    return xboxone_windows_multi_device_qualifier_descriptor();
  }
  return kDeviceQualifierDescriptor;
}

static void xboxone_init(void) {
  if (xboxone_windows_multi_enabled()) xboxone_windows_multi_init();
  else resetRuntimeState();
}

static void xboxone_reset(uint8_t rhport) {
  if (xboxone_windows_multi_enabled()) xboxone_windows_multi_reset(rhport);
  else {
    (void)rhport;
    resetRuntimeState();
  }
}

static uint16_t xboxone_open(uint8_t rhport, tusb_desc_interface_t const* itf_desc, uint16_t max_len) {
  if (xboxone_windows_multi_enabled()) {
    return xboxone_windows_multi_open(rhport, itf_desc, max_len);
  }
  if (!itf_desc ||
      itf_desc->bInterfaceClass != TUSB_CLASS_VENDOR_SPECIFIC ||
      itf_desc->bInterfaceSubClass != 0x47 ||
      itf_desc->bInterfaceProtocol != 0xD0) {
    return 0;
  }

  const uint16_t drvLen = sizeof(tusb_desc_interface_t) +
                          (itf_desc->bNumEndpoints * sizeof(tusb_desc_endpoint_t));
  TU_VERIFY(max_len >= drvLen, 0);

  const uint8_t* ptr = reinterpret_cast<const uint8_t*>(itf_desc);
  ptr = tu_desc_next(ptr);
  uint8_t opened = 0;
  while (opened < itf_desc->bNumEndpoints) {
    const auto* ep = reinterpret_cast<const tusb_desc_endpoint_t*>(ptr);
    if (tu_desc_type(ep) == TUSB_DESC_ENDPOINT) {
      TU_ASSERT(usbd_edpt_open(rhport, ep), 0);
      if (tu_edpt_dir(ep->bEndpointAddress) == TUSB_DIR_IN) {
        epIn = ep->bEndpointAddress;
      } else {
        epOut = ep->bEndpointAddress;
      }
      opened++;
    }
    ptr = tu_desc_next(ptr);
  }

  itfNum = itf_desc->bInterfaceNumber;
  announceStartMs = millis();
  keepaliveMs = millis();
  driverState = XBONE_READY_ANNOUNCE;
  resumedSession = xbone_auth_passthrough_authenticated();
  incoming.reset();
  outgoing.reset();
  if (epOut != 0) {
    usbd_edpt_xfer(rhport, epOut, epOutBuffer, sizeof(epOutBuffer));
  }
  return drvLen;
}

static bool xboxone_xfer_cb(uint8_t rhport, uint8_t ep_addr, xfer_result_t result, uint32_t xferred_bytes) {
  if (xboxone_windows_multi_enabled()) {
    return xboxone_windows_multi_xfer(rhport, ep_addr, result, xferred_bytes);
  }
  if (result != XFER_RESULT_SUCCESS) {
    if (ep_addr == epIn) {
      usbPollAlignmentNoteUpstreamComplete(0, false);
    }
    if (ep_addr == epOut) {
      usbd_edpt_xfer(rhport, epOut, epOutBuffer, sizeof(epOutBuffer));
    }
    return true;
  }

  if (ep_addr == epIn) {
    usbPollAlignmentNoteUpstreamComplete(0, true);
    return true;
  }

  if (ep_addr != epOut) {
    return false;
  }

  status.in_count++;
  bool rearmOut = true;
  status.last_len = static_cast<uint16_t>(xferred_bytes);
  incoming.parse(epOutBuffer, static_cast<uint16_t>(xferred_bytes));
  if (incoming.validate()) {
    status.last_command = incoming.getCommand();
    status.last_sequence = incoming.getSequence();
    xbone_auth_trace_record(XBONE_TRACE_CONSOLE_RAW, epOutBuffer,
                            static_cast<uint16_t>(xferred_bytes),
                            incoming.getCommand(), incoming.getSequence(),
                            nullptr, 0);
    if (!processConsoleIncomingPacket()) {
      if (!consoleAuthBackpressured) {
        consoleAckBackpressured = true;
        status.auth_console_backpressure_count++;
      }
      rearmOut = false;
    }
  }

  if (rearmOut) {
    if (!usbd_edpt_xfer(rhport, epOut, epOutBuffer, sizeof(epOutBuffer))) {
      epOutNeedsArm = true;
    }
  } else {
    // USB OUT remains unarmed (NAK) until retryBackpressuredConsoleAuth wins.
    epOutNeedsArm = true;
  }
  return true;
}

static const usbd_class_driver_t xboxone_driver = {
#if CFG_TUSB_DEBUG >= 2
  .name = "XBONE",
#endif
  .init = xboxone_init,
  .reset = xboxone_reset,
  .open = xboxone_open,
  .control_xfer_cb = xboxone_vendor_control_xfer_cb,
  .xfer_cb = xboxone_xfer_cb,
  .sof = nullptr,
};

const usbd_class_driver_t* xboxone_get_driver() {
  return &xboxone_driver;
}

}  // extern "C"

#else

Adafruit_USBD_XboxOne::Adafruit_USBD_XboxOne(uint8_t interval_ms) : _interval_ms(interval_ms) {}
bool Adafruit_USBD_XboxOne::begin(void) { return false; }
bool Adafruit_USBD_XboxOne::ready(void) { return false; }
bool Adafruit_USBD_XboxOne::sendReport(uint8_t port) { (void)port; return false; }
uint16_t Adafruit_USBD_XboxOne::getInterfaceDescriptor(
    uint8_t itfnum, uint8_t* buf, uint16_t bufsize) {
  (void)itfnum;
  (void)buf;
  (void)bufsize;
  return 0;
}
const usbd_class_driver_t* xboxone_get_driver() { return nullptr; }
bool xboxone_vendor_control_xfer_cb(uint8_t rhport, uint8_t stage, const tusb_control_request_t* request) {
  (void)rhport; (void)stage; (void)request; return false;
}
bool xboxone_send_report_for_port(uint8_t port) { (void)port; return false; }
XboxOneOutputStatus xboxone_output_status() {
  XboxOneOutputStatus status = {};
  return status;
}
bool xboxone_output_announced() { return false; }
void xboxone_register_descriptor_hooks() {}

#endif
