/* SPDX-License-Identifier: MIT */
#include "../../product_config.h"
#include "out_xboxone_windows.h"

#if defined(ADAPT_OUTPUT_USB_DEVICE) && defined(ENABLE_EXPERIMENTAL_XBOXONE_OUTPUT) && \
    defined(ENABLE_UNSAFE_WINDOWS_MULTI_GIP)
#include <Arduino.h>
#include <string.h>
#include "../../core/controller_frame_state.h"
#include "../auth/xbone_auth_passthrough.h"
#include "../../core/rumble_test_runtime.h"
#include "../../core/usb_poll_alignment.h"
#include "xboxone_report_codec.h"
#include "xgip_protocol.h"

namespace {
#ifndef GIP_WINDOWS_LAB_SLOT_COUNT
#define GIP_WINDOWS_LAB_SLOT_COUNT 1
#endif
#ifndef GIP_WINDOWS_LAB_DEVICE_VERSION
#define GIP_WINDOWS_LAB_DEVICE_VERSION 0xF101
#endif
static_assert(GIP_WINDOWS_LAB_SLOT_COUNT >= 1 &&
              GIP_WINDOWS_LAB_SLOT_COUNT <= 4,
              "GIP Windows lab supports one through four functions");
constexpr uint8_t kSlots = GIP_WINDOWS_LAB_SLOT_COUNT;
constexpr uint16_t kDeviceVersion = GIP_WINDOWS_LAB_DEVICE_VERSION;
constexpr uint8_t kEndpointSize = 64;
constexpr uint16_t kConfigurationSize = 9 + kSlots * 23;
constexpr uint16_t kIdentifySize = 202;
constexpr uint16_t kIdentifyEncodedSize = 0x01CA;
constexpr uint32_t kHandshakePacketSpacingMs = 35;
constexpr uint32_t kDescriptorAckTimeoutMs = 2000;
constexpr uint8_t kDeviceDescriptor[] = {
  0x12,0x01,0x00,0x02,0x00,0x00,0x00,0x40,0xD0,0x16,0xF6,0x14,
  static_cast<uint8_t>(kDeviceVersion & 0xFF),
  static_cast<uint8_t>(kDeviceVersion >> 8),0x01,0x02,0x03,0x01
};
constexpr uint8_t kConfigurationDescriptor[kConfigurationSize] = {
  0x09,0x02,
  static_cast<uint8_t>(kConfigurationSize & 0xFF),
  static_cast<uint8_t>(kConfigurationSize >> 8),
  kSlots,0x01,0x00,0xA0,0xFA,
  0x09,0x04,0x00,0x00,0x02,0xFF,0x47,0xD0,0x00, 0x07,0x05,0x81,0x03,0x40,0x00,0x01, 0x07,0x05,0x01,0x03,0x40,0x00,0x01,
#if GIP_WINDOWS_LAB_SLOT_COUNT >= 2
  0x09,0x04,0x01,0x00,0x02,0xFF,0x47,0xD0,0x00, 0x07,0x05,0x82,0x03,0x40,0x00,0x01, 0x07,0x05,0x02,0x03,0x40,0x00,0x01,
#endif
#if GIP_WINDOWS_LAB_SLOT_COUNT >= 3
  0x09,0x04,0x02,0x00,0x02,0xFF,0x47,0xD0,0x00, 0x07,0x05,0x83,0x03,0x40,0x00,0x01, 0x07,0x05,0x03,0x03,0x40,0x00,0x01,
#endif
#if GIP_WINDOWS_LAB_SLOT_COUNT >= 4
  0x09,0x04,0x03,0x00,0x02,0xFF,0x47,0xD0,0x00, 0x07,0x05,0x84,0x03,0x40,0x00,0x01, 0x07,0x05,0x04,0x03,0x40,0x00,0x01
#endif
};

enum SlotState : uint8_t {
  SLOT_EMPTY,
  SLOT_ANNOUNCE,
  SLOT_WAIT_IDENTIFY,
  SLOT_IDENTIFY_0,
  SLOT_IDENTIFY_1,
  SLOT_IDENTIFY_2,
  SLOT_IDENTIFY_3,
  SLOT_IDENTIFY_END,
  SLOT_STATUS_ON,
  SLOT_READY,
  SLOT_STATUS_OFF,
};

struct WindowsGipSlot {
  uint8_t state, ep_in, ep_out;
  uint8_t input_sequence, virtual_sequence, status_sequence, descriptor_sequence;
  uint8_t ack_command, ack_sequence, ack_length;
  uint8_t last_command, last_sequence, last_length;
  bool ack_pending, guide_pressed, descriptor_waiting_ack;
  uint32_t last_send_ms, descriptor_ack_start_ms;
  uint32_t service_count, out_count, out_fail_count, in_count;
  uint32_t ack_response_count, descriptor_request_count;
  uint32_t descriptor_chunk_count, descriptor_ack_timeout_count;
  uint32_t power_count, led_count, rumble_count, other_command_count;
  uint32_t command_mask;
  CFG_TUSB_MEM_ALIGN uint8_t in_buffer[kEndpointSize];
  CFG_TUSB_MEM_ALIGN uint8_t out_buffer[kEndpointSize];
};

bool multi_enabled;
WindowsGipSlot slots[kSlots] = {};

void reset_slot(WindowsGipSlot& slot, bool keep_endpoints) {
  const uint8_t ep_in = slot.ep_in, ep_out = slot.ep_out;
  const uint32_t service_count = slot.service_count;
  const uint32_t out_count = slot.out_count;
  const uint32_t out_fail_count = slot.out_fail_count;
  const uint32_t in_count = slot.in_count;
  const uint32_t ack_response_count = slot.ack_response_count;
  const uint32_t descriptor_request_count = slot.descriptor_request_count;
  const uint32_t descriptor_chunk_count = slot.descriptor_chunk_count;
  const uint32_t descriptor_ack_timeout_count =
      slot.descriptor_ack_timeout_count;
  const uint32_t power_count = slot.power_count;
  const uint32_t led_count = slot.led_count;
  const uint32_t rumble_count = slot.rumble_count;
  const uint32_t other_command_count = slot.other_command_count;
  const uint32_t command_mask = slot.command_mask;
  memset(&slot, 0, sizeof(slot));
  if (keep_endpoints) {
    slot.ep_in = ep_in;
    slot.ep_out = ep_out;
    slot.service_count = service_count;
    slot.out_count = out_count;
    slot.out_fail_count = out_fail_count;
    slot.in_count = in_count;
    slot.ack_response_count = ack_response_count;
    slot.descriptor_request_count = descriptor_request_count;
    slot.descriptor_chunk_count = descriptor_chunk_count;
    slot.descriptor_ack_timeout_count = descriptor_ack_timeout_count;
    slot.power_count = power_count;
    slot.led_count = led_count;
    slot.rumble_count = rumble_count;
    slot.other_command_count = other_command_count;
    slot.command_mask = command_mask;
  }
  slot.input_sequence = slot.virtual_sequence = slot.status_sequence = 1;
}

bool endpoint_send(WindowsGipSlot& slot, uint8_t* data, uint8_t length) {
  if (!length || !slot.ep_in || !tud_ready() ||
      usbd_edpt_busy(0, slot.ep_in) || !usbd_edpt_claim(0, slot.ep_in)) {
    ++slot.out_fail_count;
    return false;
  }
  if (length > sizeof(slot.in_buffer)) {
    usbd_edpt_release(0, slot.ep_in);
    ++slot.out_fail_count;
    return false;
  }
  if (data[0] != GIP_INPUT_REPORT) {
    xbone_auth_trace_record(
        XBONE_TRACE_TO_CONSOLE_RAW, data, length, data[0], data[2],
        length > sizeof(GipHeader) ? data + sizeof(GipHeader) : nullptr,
        length > sizeof(GipHeader) ? length - sizeof(GipHeader) : 0);
  }
  memcpy(slot.in_buffer, data, length);
  const bool sent = usbd_edpt_xfer(0, slot.ep_in, slot.in_buffer, length);
  usbd_edpt_release(0, slot.ep_in);
  if (sent) {
    ++slot.out_count;
    slot.last_send_ms = millis();
  } else {
    ++slot.out_fail_count;
  }
  return sent;
}

bool send_packet(WindowsGipSlot& slot, uint8_t command, uint8_t sequence,
                 uint8_t flags, const uint8_t* payload, uint8_t length) {
  uint8_t packet[kEndpointSize] = {};
  packet[0] = command;
  packet[1] = flags;
  packet[2] = sequence;
  packet[3] = length;
  if (length) memcpy(packet + sizeof(GipHeader), payload, length);
  return endpoint_send(slot, packet, sizeof(GipHeader) + length);
}

bool send_status(WindowsGipSlot& slot, bool connected) {
  const uint8_t payload[4] = {
    static_cast<uint8_t>(connected ? 0x80 : 0), 0, 0, 0
  };
  uint8_t sequence = ++slot.status_sequence;
  if (!sequence) sequence = slot.status_sequence = 1;
  return send_packet(slot, GIP_KEEPALIVE, sequence, 0x20, payload,
                     sizeof(payload));
}

bool send_ack(WindowsGipSlot& slot) {
  uint8_t payload[9] = {
    0, slot.ack_command, 0x20, slot.ack_length, 0, 0, 0, 0, 0
  };
  return send_packet(slot, GIP_ACK_RESPONSE, slot.ack_sequence, 0x20,
                     payload, sizeof(payload));
}

bool send_identify(WindowsGipSlot& slot) {
  uint16_t total = 0;
  const uint8_t* descriptor = xboxone_shared_device_descriptor(&total);
  if (!descriptor || total != kIdentifySize) {
    slot.state = SLOT_EMPTY;
    return false;
  }

  uint8_t packet[kEndpointSize] = {};
  const uint8_t part = static_cast<uint8_t>(slot.state - SLOT_IDENTIFY_0);
  if (part == 4) {
    packet[0] = GIP_DEVICE_DESCRIPTOR;
    packet[1] = 0xA0;
    packet[2] = slot.descriptor_sequence;
    packet[4] = kIdentifyEncodedSize & 0xFF;
    packet[5] = kIdentifyEncodedSize >> 8;
    if (!endpoint_send(slot, packet, 6)) return false;
    ++slot.descriptor_chunk_count;
    slot.state = SLOT_STATUS_ON;
    return true;
  }

  static constexpr uint16_t offsets[4] = {0, 58, 116, 174};
  static constexpr uint16_t wire_offsets[4] = {
    kIdentifyEncodedSize, 58, 116, 0x01AE
  };
  static constexpr uint8_t lengths[4] = {58, 58, 58, 28};
  static constexpr uint8_t flags[4] = {0xF0, 0xA0, 0xA0, 0xB0};
  packet[0] = GIP_DEVICE_DESCRIPTOR;
  packet[1] = flags[part];
  packet[2] = slot.descriptor_sequence;
  packet[3] = static_cast<uint8_t>(
      lengths[part] | ((part == 1 || part == 2) ? 0x80 : 0));
  const uint16_t wire_offset = wire_offsets[part];
  if (wire_offset < 0x100) {
    packet[4] = 0;
    packet[5] = static_cast<uint8_t>(wire_offset);
  } else {
    packet[4] = wire_offset & 0xFF;
    packet[5] = wire_offset >> 8;
  }
  memcpy(packet + 6, descriptor + offsets[part], lengths[part]);
  if (!endpoint_send(slot, packet, 6 + lengths[part])) return false;
  ++slot.descriptor_chunk_count;
  if (part == 0 || part == 3) {
    slot.descriptor_waiting_ack = true;
    slot.descriptor_ack_start_ms = millis();
  }
  ++slot.state;
  return true;
}

void process_host_packet(uint8_t index, const uint8_t* data, uint16_t length) {
  if (!data || length < sizeof(GipHeader)) return;
  WindowsGipSlot& slot = slots[index];
  const GipHeader& header = *reinterpret_cast<const GipHeader*>(data);
  ++slot.in_count;
  slot.last_command = header.command;
  slot.last_sequence = header.sequence;
  slot.last_length = header.length;
  const uint8_t payload_length = static_cast<uint8_t>(
      min<uint16_t>(header.length, length - sizeof(GipHeader)));
  const uint8_t* payload = data + sizeof(GipHeader);
  xbone_auth_trace_record(XBONE_TRACE_CONSOLE_RAW, data, length,
                          header.command, header.sequence, payload,
                          payload_length);

  if (header.command < 32) {
    slot.command_mask |= static_cast<uint32_t>(1u) << header.command;
  }
  switch (header.command) {
    case GIP_ACK_RESPONSE:
      ++slot.ack_response_count;
      slot.descriptor_waiting_ack = false;
      break;
    case GIP_DEVICE_DESCRIPTOR:
      ++slot.descriptor_request_count;
      break;
    case GIP_POWER_MODE_DEVICE_CONFIG:
      ++slot.power_count;
      break;
    case GIP_CMD_LED_ON:
      ++slot.led_count;
      break;
    case GIP_CMD_RUMBLE:
      ++slot.rumble_count;
      break;
    default:
      ++slot.other_command_count;
      break;
  }

  if (header.needsAck) {
    slot.ack_command = header.command;
    slot.ack_sequence = header.sequence;
    slot.ack_length = header.length;
    slot.ack_pending = true;
  }
  if (header.command == GIP_DEVICE_DESCRIPTOR ||
      (header.command == GIP_CMD_LED_ON &&
       slot.state == SLOT_WAIT_IDENTIFY)) {
    slot.descriptor_sequence = header.sequence;
    slot.state = SLOT_IDENTIFY_0;
  } else if (header.command == GIP_CMD_RUMBLE) {
    XboxOneRumbleFeedback feedback = {};
    if (xboxone_decode_rumble_payload(payload, payload_length, &feedback)) {
      rumbleRuntimeSetHostFeedback(
          index, xboxone_rumble_level_to_u8(feedback.left_motor),
          xboxone_rumble_level_to_u8(feedback.right_motor), false);
      const uint32_t durationMs = xboxone_rumble_duration_ms(feedback);
      rumbleRuntimeSetHostFeedbackDurations(index, durationMs, durationMs);
    }
  }
}

void service_slot(uint8_t index) {
  WindowsGipSlot& slot = slots[index];
  ++slot.service_count;
  const bool connected = controllerFrameConst(index).connected;
  if (connected && slot.state == SLOT_EMPTY) {
    reset_slot(slot, true);
    slot.state = SLOT_ANNOUNCE;
  } else if (!connected && slot.state != SLOT_EMPTY &&
             slot.state != SLOT_STATUS_OFF) {
    slot.state = SLOT_STATUS_OFF;
    slot.guide_pressed = false;
  }

  if (slot.ack_pending) {
    if (!send_ack(slot)) return;
    slot.ack_pending = false;
  }
  const uint32_t now = millis();
  if (slot.descriptor_waiting_ack) {
    if ((now - slot.descriptor_ack_start_ms) < kDescriptorAckTimeoutMs) {
      return;
    }
    slot.descriptor_waiting_ack = false;
    ++slot.descriptor_ack_timeout_count;
  }
  if (slot.last_send_ms != 0 &&
      (now - slot.last_send_ms) < kHandshakePacketSpacingMs) {
    return;
  }
  if (slot.state == SLOT_STATUS_OFF) {
    if (send_status(slot, false)) slot.state = SLOT_EMPTY;
    return;
  }
  if (!connected) return;

  if (slot.state == SLOT_ANNOUNCE) {
    uint16_t length = 0;
    const uint8_t* source = xboxone_shared_announce_packet(&length);
    uint8_t announce[32] = {};
    if (!source || length > sizeof(announce)) return;
    memcpy(announce, source, length);
    announce[3] = now & 0xFF;
    announce[4] = (now >> 8) & 0xFF;
    announce[5] = (now >> 16) & 0xFF;
    if (send_packet(slot, GIP_ANNOUNCE, 1, 0x20, announce, length)) {
      slot.state = SLOT_WAIT_IDENTIFY;
    }
  } else if (slot.state >= SLOT_IDENTIFY_0 &&
             slot.state <= SLOT_IDENTIFY_END) {
    send_identify(slot);
  } else if (slot.state == SLOT_STATUS_ON && send_status(slot, true)) {
    slot.state = SLOT_READY;
  }
}}  // namespace

void xboxone_windows_multi_set_enabled(bool enabled) {
  if (enabled && !multi_enabled) {
    // A controller can mount during the preceding AUTO probe and be held as a
    // provisional console donor. Windows multi-GIP needs no donor, so release
    // that ownership before starting the normal input initializer.
    xbone_auth_passthrough_reset();
  }
  multi_enabled = enabled;
}
bool xboxone_windows_multi_enabled() { return multi_enabled; }
const uint8_t* xboxone_windows_multi_device_descriptor() {
  return kDeviceDescriptor;
}
const uint8_t* xboxone_windows_multi_configuration_descriptor() {
  return kConfigurationDescriptor;
}
const uint8_t* xboxone_windows_multi_device_qualifier_descriptor() {
  // RP2040 is full-speed only. Stall the optional high-speed descriptor
  // instead of contradicting the class-at-interface device descriptor.
  return nullptr;
}
uint8_t xboxone_windows_multi_slot_count() { return kSlots; }
uint16_t xboxone_windows_multi_device_version() { return kDeviceVersion; }
const char* xboxone_windows_multi_serial() {
  if (kSlots == 1) return "GIPLAB1";
  if (kSlots == 2) return "GIPLAB2";
  if (kSlots == 3) return "GIPLAB3";
  return "GIPLAB4";
}
uint16_t xboxone_windows_multi_write_compat_descriptor(
    uint8_t* buffer, uint16_t length) {
  constexpr uint16_t kCompatLength = 16 + kSlots * 24;
  const uint16_t count = min<uint16_t>(length, kCompatLength);
  if (!buffer || !count) return 0;
  memset(buffer, 0, count);
  buffer[0] = static_cast<uint8_t>(kCompatLength);
  if (count > 5) buffer[5] = 1;
  if (count > 6) buffer[6] = 4;
  if (count > 8) buffer[8] = kSlots;
  for (uint8_t i = 0; i < kSlots; ++i) {
    const uint16_t base = 16 + i * 24;
    if (base < count) buffer[base] = i;
    if (base + 1 < count) buffer[base + 1] = 1;
    for (uint8_t j = 0; j < 6 && base + 2 + j < count; ++j) {
      buffer[base + 2 + j] = "XGIP10"[j];
    }
  }
  return count;
}
uint16_t xboxone_windows_multi_interface_descriptor(
    uint8_t, uint8_t* buf, uint16_t bufsize, uint8_t* first_in,
    uint8_t* first_out) {
  const uint16_t length = sizeof(kConfigurationDescriptor) - 9;
  if (!buf) return length;
  if (bufsize < length || TinyUSBDevice.allocInterface(kSlots) != 0) return 0;
  memcpy(buf, kConfigurationDescriptor + 9, length);
  for (uint8_t i = 0; i < kSlots; ++i) {
    if (TinyUSBDevice.allocEndpoint(TUSB_DIR_IN) != 0x81 + i ||
        TinyUSBDevice.allocEndpoint(TUSB_DIR_OUT) != 0x01 + i) {
      return 0;
    }
  }
  if (first_in) *first_in = 0x81;
  if (first_out) *first_out = 0x01;
  return length;
}

void xboxone_windows_multi_init() {
  for (auto& slot : slots) reset_slot(slot, false);
}
void xboxone_windows_multi_reset(uint8_t) {
  xboxone_windows_multi_init();
}

uint16_t xboxone_windows_multi_open(
    uint8_t rhport, const tusb_desc_interface_t* itf, uint16_t max_len) {
  if (!itf || itf->bInterfaceClass != TUSB_CLASS_VENDOR_SPECIFIC ||
      itf->bInterfaceSubClass != 0x47 || itf->bInterfaceProtocol != 0xD0 ||
      itf->bInterfaceNumber >= kSlots || max_len < 23) {
    return 0;
  }
  const auto* in = reinterpret_cast<const tusb_desc_endpoint_t*>(
      tu_desc_next(reinterpret_cast<const uint8_t*>(itf)));
  const auto* out = reinterpret_cast<const tusb_desc_endpoint_t*>(
      tu_desc_next(reinterpret_cast<const uint8_t*>(in)));
  TU_ASSERT(usbd_edpt_open(rhport, in), 0);
  TU_ASSERT(usbd_edpt_open(rhport, out), 0);
  WindowsGipSlot& slot = slots[itf->bInterfaceNumber];
  reset_slot(slot, false);
  slot.ep_in = in->bEndpointAddress;
  slot.ep_out = out->bEndpointAddress;
  usbd_edpt_xfer(rhport, slot.ep_out, slot.out_buffer,
                 sizeof(slot.out_buffer));
  return 23;
}

bool xboxone_windows_multi_xfer(
    uint8_t rhport, uint8_t ep_addr, xfer_result_t result, uint32_t bytes) {
  const uint8_t endpoint = ep_addr & 0x0F;
  if (endpoint == 0 || endpoint > kSlots) return false;
  const uint8_t index = endpoint - 1;
  WindowsGipSlot& slot = slots[index];
  if (ep_addr & TUSB_DIR_IN_MASK) {
    if (slot.ep_in != ep_addr) return false;
    usbPollAlignmentNoteUpstreamComplete(
        index, result == XFER_RESULT_SUCCESS);
    return true;
  }
  if (slot.ep_out != ep_addr) return false;
  if (result == XFER_RESULT_SUCCESS) {
    process_host_packet(index, slot.out_buffer, static_cast<uint16_t>(bytes));
  }
  usbd_edpt_xfer(rhport, slot.ep_out, slot.out_buffer,
                 sizeof(slot.out_buffer));
  return true;
}

bool xboxone_windows_multi_send_report(uint8_t port) {
  if (port >= kSlots) return false;
  WindowsGipSlot& slot = slots[port];
  service_slot(port);
  if (slot.state != SLOT_READY) return false;

  const bool home = controllerFrameConst(port).HOME;
  if (home != slot.guide_pressed) {
    const uint8_t payload[2] = {
      static_cast<uint8_t>(home ? 1 : 0), 0x5B
    };
    uint8_t sequence = ++slot.virtual_sequence;
    if (!sequence) sequence = slot.virtual_sequence = 1;
    if (!send_packet(slot, GIP_VIRTUAL_KEYCODE, sequence, 0x20,
                     payload, sizeof(payload))) {
      return false;
    }
    slot.guide_pressed = home;
    return true;
  }

  uint8_t report[kEndpointSize] = {};
  uint8_t sequence = ++slot.input_sequence;
  if (!sequence) sequence = slot.input_sequence = 1;
  const uint16_t length = xboxone_build_gamepad_report(
      port, sequence, report, sizeof(report));
  return length && endpoint_send(slot, report, static_cast<uint8_t>(length));
}

XboxOneOutputStatus xboxone_windows_multi_slot_status(uint8_t index) {
  XboxOneOutputStatus result = {};
  if (index >= kSlots) return result;
  const WindowsGipSlot& slot = slots[index];
  result.supported = result.auth_ready = true;
  result.mounted = slot.ep_in != 0;
  result.ready = result.mounted && tud_ready();
  result.usb_mounted = tud_mounted();
  result.state = slot.state;
  result.ep_in = slot.ep_in;
  result.ep_out = slot.ep_out;
  result.last_command = slot.last_command;
  result.last_sequence = slot.last_sequence;
  result.last_len = slot.last_length;
  result.out_count = slot.out_count;
  result.in_count = slot.in_count;
  result.queue_count = slot.service_count;
  result.queue_drop_count = slot.out_fail_count;
  result.control_count = slot.ack_response_count;
  result.descriptor_query_count = slot.descriptor_request_count;
  result.descriptor_build_count = slot.descriptor_chunk_count;
  result.descriptor_failure_count = slot.descriptor_ack_timeout_count;
  result.setup_request_count = slot.power_count;
  result.last_control_type = static_cast<uint8_t>(slot.led_count);
  result.last_control_request = static_cast<uint8_t>(slot.rumble_count);
  result.last_control_value = static_cast<uint16_t>(
      min<uint32_t>(slot.other_command_count, UINT16_MAX));
  result.last_control_index = slot.command_mask & 0xFFFFu;
  result.last_control_length = slot.command_mask >> 16;
  return result;
}

XboxOneOutputStatus xboxone_windows_multi_status() {
  return xboxone_windows_multi_slot_status(0);
}
#else
void xboxone_windows_multi_set_enabled(bool) {}
bool xboxone_windows_multi_enabled() { return false; }
const uint8_t* xboxone_windows_multi_device_descriptor() { return nullptr; }
const uint8_t* xboxone_windows_multi_configuration_descriptor() {
  return nullptr;
}
const uint8_t* xboxone_windows_multi_device_qualifier_descriptor() {
  return nullptr;
}
uint8_t xboxone_windows_multi_slot_count() { return 0; }
uint16_t xboxone_windows_multi_device_version() { return 0; }
const char* xboxone_windows_multi_serial() { return ""; }
uint16_t xboxone_windows_multi_write_compat_descriptor(
    uint8_t*, uint16_t) { return 0; }
uint16_t xboxone_windows_multi_interface_descriptor(
    uint8_t, uint8_t*, uint16_t, uint8_t*, uint8_t*) {
  return 0;
}
void xboxone_windows_multi_init() {}
void xboxone_windows_multi_reset(uint8_t) {}
uint16_t xboxone_windows_multi_open(
    uint8_t, const tusb_desc_interface_t*, uint16_t) {
  return 0;
}
bool xboxone_windows_multi_xfer(
    uint8_t, uint8_t, xfer_result_t, uint32_t) {
  return false;
}
bool xboxone_windows_multi_send_report(uint8_t) { return false; }
XboxOneOutputStatus xboxone_windows_multi_status() { return {}; }
XboxOneOutputStatus xboxone_windows_multi_slot_status(uint8_t) {
  return {};
}
#endif