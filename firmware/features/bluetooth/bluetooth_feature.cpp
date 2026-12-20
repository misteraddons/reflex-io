#include "../../product_config.h"

#include "bluetooth_feature.h"

#include <string.h>

#include "../../core/bluetooth_pairing_runtime.h"
#include "../../core/controller_frame_state.h"
#include "../../core/controller_settings_state.h"
#include "../../core/device_runtime_state.h"
#include "../../core/serial_command_parser.h"
#include "../../firmware_platform_config.h"
#ifdef ENABLE_USB_BT_HCI
#include "../../core/bluetooth_bond_storage.h"
#include "../../input/usb_bt/usb_bt_hci_host.h"
#endif
#ifdef ENABLE_INPUT_ESP32_SPI
#include "../../input/esp32_spi/Input_Esp32Spi.h"
#include "../../input/esp32_spi/esp32_spi_protocol.h"
#endif
#if defined(ADAPT_CAP_OUTPUT_TRANSPORT_SELECTION)
#include "../../output/bluetooth/modern2usb_bt_output.h"
#endif
#include "../../menu/menu_bridge.h"
#include "../../menu/menu_ui_state.h"
#include "../../menu/menu_working_state.h"
#include "../../platform/buzzer.h"
#include "../../platform/display_runtime_state.h"

#ifdef ENABLE_BLUETOOTH_PAIRING

namespace {

char toUpperAscii(char value) {
  return (value >= 'a' && value <= 'z') ? (char)(value - ('a' - 'A')) : value;
}

bool bluetoothPairingTransportActive() {
  if (!bluetooth_pairing_supported()) {
    return false;
  }
#if defined(ENABLE_INPUT_ESP32_SPI) && !defined(ENABLE_USB_BT_HCI)
  #ifdef ENABLE_INPUT_USB_BT
  return deviceMode == RZORD_USB || deviceMode == RZORD_ESP32_SPI;
  #else
  return deviceMode == RZORD_ESP32_SPI;
  #endif
#else
  return true;
#endif
}

bool bluetoothOutputOwnsNavigationHold() {
#if defined(ADAPT_CAP_OUTPUT_TRANSPORT_SELECTION) && \
    defined(ENABLE_EXPERIMENTAL_MODERN2USB_BT_OUTPUT) && \
    defined(ENABLE_INPUT_ESP32_SPI)
  const Modern2UsbActiveOutputTransport transport =
      modern2usbBtOutputActiveTransport();
  return transport == MODERN2USB_ACTIVE_OUTPUT_REQUESTING_BLUETOOTH ||
         transport == MODERN2USB_ACTIVE_OUTPUT_BLUETOOTH;
#else
  return false;
#endif
}

bool navigationLongReleasePending = false;

#ifdef ENABLE_INPUT_ESP32_SPI
bool parseBondIndex(char* text, uint8_t* index) {
  text = serialSkipSpaces(text);
  if (text[0] < '0' || text[0] > '7' ||
      !serialTextEqualsExact(text + 1, "")) {
    return false;
  }
  *index = static_cast<uint8_t>(text[0] - '0');
  return true;
}

bool parseBondIndexAndConfirmation(char* text, uint8_t* index,
                                   bool* confirmationMissing) {
  *confirmationMissing = false;
  text = serialSkipSpaces(text);
  if (text[0] < '0' || text[0] > '7') {
    return false;
  }
  if (text[1] != '\0' && text[1] != ' ' && text[1] != '\t') {
    return false;
  }
  char* confirmation = serialSkipSpaces(text + 1);
  if (*confirmation == '\0') {
    *confirmationMissing = true;
    return false;
  }
  if (!serialTextEqualsExact(confirmation, "CONFIRM")) {
    return false;
  }
  *index = static_cast<uint8_t>(text[0] - '0');
  return true;
}
#endif

#if defined(ADAPT_CAP_OUTPUT_TRANSPORT_SELECTION) && \
    defined(ENABLE_EXPERIMENTAL_MODERN2USB_BT_OUTPUT) && \
    defined(ENABLE_INPUT_ESP32_SPI)
constexpr uint16_t kDefaultBtOutputTestHz = 60;
constexpr uint16_t kDefaultBtOutputTestSeconds = 10;

bool parseBtOutputTestUint16(char*& text, uint16_t& value) {
  uint32_t parsed = 0;
  text = serialSkipSpaces(text);
  if (!serialParseUint32Token(text, &parsed) || parsed > 65535u) {
    return false;
  }
  text = serialSkipSpaces(text);
  value = static_cast<uint16_t>(parsed);
  return true;
}

void writeBtOutputTestStatus(Print& out) {
  const Modern2UsbBtOutputTestStatus status = modern2usbBtOutputTestStatus();
  out.print(F("BTOUTTEST ACTIVE="));
  out.print(status.active ? 1 : 0);
  out.print(F(" HZ="));
  out.print(status.requested_hz);
  out.print(F(" SECONDS="));
  out.print(status.duration_seconds);
  out.print(F(" GENERATED="));
  out.print(status.generated_reports);
  out.print(F(" ELAPSED_MS="));
  out.print(status.elapsed_ms);
  out.print(F(" STOP="));
  out.println(modern2usbBtOutputTestStopReasonName(status.stop_reason));
}
#endif

#ifdef ENABLE_USB_BT_HCI
int hexNibble(char value) {
  if (value >= '0' && value <= '9') {
    return value - '0';
  }
  value = toUpperAscii(value);
  if (value >= 'A' && value <= 'F') {
    return value - 'A' + 10;
  }
  return -1;
}

bool parseBtAddressToken(char* text, uint8_t addr[6]) {
  text = serialSkipSpaces(text);
  uint8_t humanOrder[6] = {};
  for (uint8_t index = 0; index < 6; ++index) {
    if (text[0] == '\0' || text[1] == '\0') {
      return false;
    }
    const int high = hexNibble(text[0]);
    const int low = hexNibble(text[1]);
    if (high < 0 || low < 0) {
      return false;
    }
    text += 2;
    humanOrder[index] = static_cast<uint8_t>((high << 4) | low);
    if (index < 5) {
      if (*text != ':' && *text != '-') {
        return false;
      }
      ++text;
    }
  }

  text = serialSkipSpaces(text);
  if (*text != '\0') {
    return false;
  }

  for (uint8_t index = 0; index < 6; ++index) {
    addr[index] = humanOrder[5 - index];
  }
  return true;
}

void printBtAddress(Print& out, const uint8_t addr[6]) {
  for (int i = 5; i >= 0; --i) {
    if (addr[i] < 16) {
      out.print('0');
    }
    out.print(addr[i], HEX);
    if (i > 0) {
      out.print(':');
    }
  }
}

const char* bluetoothControllerTypeLabel(uint8_t controllerType) {
  switch (controllerType) {
    case BLUETOOTH_CONTROLLER_TYPE_DUALSHOCK3: return "DualShock3";
    case BLUETOOTH_CONTROLLER_TYPE_DUALSHOCK4: return "DualShock4";
    case BLUETOOTH_CONTROLLER_TYPE_DUALSENSE: return "DualSense";
    case BLUETOOTH_CONTROLLER_TYPE_SWITCH_PRO: return "SwitchPro";
    case BLUETOOTH_CONTROLLER_TYPE_XBOX: return "Xbox Pad";
    case BLUETOOTH_CONTROLLER_TYPE_WII: return "Wiimote";
    case BLUETOOTH_CONTROLLER_TYPE_WIIU_PRO: return "WiiU Pro";
    case BLUETOOTH_CONTROLLER_TYPE_8BITDO: return "8BitDo";
    case BLUETOOTH_CONTROLLER_TYPE_GENERIC: return "BT Pad";
    case BLUETOOTH_CONTROLLER_TYPE_UNKNOWN:
    default:
      return nullptr;
  }
}

void printBluetoothBondSlots(Print& out) {
  usb_bt_hci_persist_task();
  BluetoothBondListRecord bonds{};
  const bool loaded = bluetoothBondReadList(bonds);
  out.print(F("BTBONDS LOADED="));
  out.print(loaded ? 1 : 0);
  out.print(F(" COUNT="));
  out.println((int)bluetoothBondValidCount(bonds));
  for (uint8_t i = 0; i < BLUETOOTH_BOND_SLOT_COUNT; ++i) {
    const BluetoothBondSlot& slot = bonds.slots[i];
    out.print(F("BTBOND "));
    out.print((int)i);
    out.print(F(" V="));
    out.print((slot.flags & BLUETOOTH_BOND_FLAG_VALID) ? 1 : 0);
    out.print(F(" ORD="));
    out.print((int)slot.order);
    out.print(F(" TYPE="));
    out.print((int)slot.controller_type);
    out.print(F("/"));
    out.print(bluetoothControllerTypeLabel(slot.controller_type));
    out.print(F(" KEY="));
    out.print((int)slot.key_type);
    out.print(F(" TR="));
    out.print((slot.flags & BLUETOOTH_BOND_FLAG_LE) ? F("LE") : F("BR"));
    out.print(F(" AT="));
    out.print((int)(slot.reserved & 0x01));
    out.print(F(" ADDR="));
    printBtAddress(out, slot.addr);
    out.print(F(" COD="));
    out.print(slot.class_of_device[2], HEX);
    out.print(':');
    out.print(slot.class_of_device[1], HEX);
    out.print(':');
    out.println(slot.class_of_device[0], HEX);
  }
}

bool parseBtConnectTarget(char* text, uint8_t addr[6]) {
  text = serialSkipSpaces(text);
  const UsbBtHciStatus btHci = usb_bt_hci_status();
  if (serialTextEqualsExact(text, "LAST")) {
    memcpy(addr, btHci.last_remote_addr, 6);
    return true;
  }

  if (text[0] >= '0' && text[0] <= '5' &&
      serialTextEqualsExact(text + 1, "")) {
    const uint8_t slot = static_cast<uint8_t>(text[0] - '0');
    if (slot >= btHci.inquiry_slot_count ||
        slot >= USB_BT_HCI_INQUIRY_SLOT_COUNT) {
      return false;
    }
    memcpy(addr, btHci.inquiry_slots[slot].addr, 6);
    return true;
  }

  return parseBtAddressToken(text, addr);
}
#endif

#ifdef ENABLE_INPUT_ESP32_SPI
void printEsp32Address(Print& out, const uint8_t addr[6]) {
  bool any = false;
  for (uint8_t i = 0; i < 6; ++i) {
    any |= addr[i] != 0;
  }
  if (!any) {
    out.print('-');
    return;
  }
  for (uint8_t i = 0; i < 6; ++i) {
    if (i != 0) {
      out.print(':');
    }
    if (addr[i] < 0x10) {
      out.print('0');
    }
    out.print(addr[i], HEX);
  }
}

void printEsp32BondStatus(Print& out) {
  const Esp32SpiRuntimeStatus status = esp32SpiRuntimeStatus();
  out.print(F("BTBONDS COUNT="));
  out.print((int)status.bond_count);
  out.print(F(" SELECTED="));
  if (status.bond_count == 0 ||
      status.selected_bond_index >= status.bond_count) {
    out.print('-');
  } else {
    out.print((int)status.selected_bond_index);
  }
  out.print(F(" ADDR="));
  printEsp32Address(out, status.selected_bond_addr);
  out.print(F(" CONNECTED_MASK="));
  out.println((int)status.connected_mask, HEX);
}

void printEsp32BtOutputStatus(Print& out) {
  const Esp32SpiRuntimeStatus status = esp32SpiRuntimeStatus();
  out.print(F("BTOUT ACTIVE="));
  out.print(status.bt_output_active ? 1 : 0);
  out.print(F(" VALID="));
  out.print(status.bt_output_status_valid ? 1 : 0);
  out.print(F(" READY="));
  out.print(status.bt_output_ready ? 1 : 0);
  out.print(F(" ADV="));
  out.print(status.bt_output_advertising ? 1 : 0);
  out.print(F(" CONN="));
  out.print(status.bt_output_connected ? 1 : 0);
  out.print(F(" ENC="));
  out.print(status.bt_output_encrypted ? 1 : 0);
  out.print(F(" BONDED="));
  out.print(status.bt_output_bonded ? 1 : 0);
  out.print(F(" NOTIFY="));
  out.print(status.bt_output_notify_enabled ? 1 : 0);
  out.print(F(" PEER="));
  printEsp32Address(out, status.bt_output_peer_addr);
  out.print(F(" RUMBLE="));
  out.print((int)status.bt_output_rumble_left);
  out.print('/');
  out.print((int)status.bt_output_rumble_right);
  out.print(F(" FORGET="));
  out.print((int)status.bt_output_forget_token);
  out.print('/');
  out.print((int)status.bt_output_forget_status);
  out.print('/');
  out.println((int)status.bt_output_forget_attempts);
  out.print(F("BTOUTDIAG VALID="));
  out.print(status.bt_output_diagnostics_valid ? 1 : 0);
  if (status.bt_output_diagnostics_valid) {
    out.print(F(" BTGATE="));
    out.print(status.bt_output_notify_pending ? 1 : 0);
    out.print('/');
    out.print(status.bt_output_notify_submitting ? 1 : 0);
    out.print('/');
    out.print(status.bt_output_notify_in_flight ? 1 : 0);
    out.print(F(" BTCONN="));
    out.print(status.bt_output_connection_count);
    out.print('/');
    out.print(status.bt_output_disconnect_count);
    out.print(F(" BTDUR="));
    out.print(status.bt_output_active_connection_ms);
    out.print('/');
    out.print(status.bt_output_last_connection_ms);
    out.print(F(" BTPARAM="));
    out.print(status.bt_output_current_interval);
    out.print('/');
    out.print(status.bt_output_current_latency);
    out.print('/');
    out.print(status.bt_output_current_supervision_timeout);
    out.print(F(" BTDISC="));
    out.print(status.bt_output_last_disconnect_status, HEX);
    out.print('/');
    out.print(status.bt_output_last_disconnect_reason, HEX);
    out.print(F(" BTSEQ="));
    out.print((int)status.bt_output_last_frame_sequence);
    out.print('/');
    out.print((int)status.bt_output_last_queued_sequence);
    out.print('/');
    out.print((int)status.bt_output_last_sent_sequence);
    out.print(F(" BTFLOW="));
    out.print(status.bt_output_frame_updates);
    out.print('/');
    out.print(status.bt_output_notify_attempts);
    out.print('/');
    out.print(status.bt_output_notify_enqueued);
    out.print('/');
    out.print(status.bt_output_notify_sent);
    out.print('/');
    out.print(status.bt_output_notify_backpressure);
    out.print('/');
    out.print(status.bt_output_notify_coalesced);
    out.print(F(" BTAGE="));
    out.print(status.bt_output_last_frame_age_ms);
    out.print('/');
    out.print(status.bt_output_last_sent_age_ms);
    out.print('/');
    out.print(status.bt_output_pending_age_ms);
    out.print(F(" BTHCI="));
    out.print(status.bt_output_hci_acl_submitted);
    out.print('/');
    out.print(status.bt_output_hci_acl_completed);
    out.print('/');
    out.print(status.bt_output_hci_completion_events);
    out.print('/');
    out.print(status.bt_output_hci_acl_outstanding);
    out.print('/');
    out.print(status.bt_output_hci_acl_max_outstanding);
    out.print('/');
    out.print(status.bt_output_last_hci_completion_age_ms);
  }
  out.print(F(" BTRADIO="));
  if (status.bt_output_radio_valid) {
    out.print((int)status.bt_output_radio_sample_sequence);
    out.print('/');
    out.print(
        (status.bt_output_radio_flags &
         (ESP32_SPI_BT_OUTPUT_RADIO_RSSI_PENDING |
          ESP32_SPI_BT_OUTPUT_RADIO_CHANNEL_MAP_PENDING)) ? 1 : 0);
    out.print('/');
    out.print(status.bt_output_radio_query_duration_ms);
    out.print(F(" BTRADIOAGE="));
    out.print(status.bt_output_radio_sample_age_ms);
    out.print(F(" BTRSSI="));
    if (status.bt_output_rssi_status < 0x10) out.print('0');
    out.print((int)status.bt_output_rssi_status, HEX);
    out.print('/');
    out.print((int)status.bt_output_rssi_dbm);
    out.print(F(" BTCHMAP="));
    if (status.bt_output_channel_map_status < 0x10) out.print('0');
    out.print((int)status.bt_output_channel_map_status, HEX);
    out.print('/');
    for (int8_t i = 4; i >= 0; --i) {
      if (status.bt_output_channel_map[i] < 0x10) out.print('0');
      out.print(status.bt_output_channel_map[i], HEX);
    }
  } else {
    out.print('0');
  }
  out.println();
}

#if defined(ADAPT_CAP_OUTPUT_TRANSPORT_SELECTION)
void printBtOutputTestFrameStatus(Print& out) {
  const Modern2UsbBtOutputTestFrameStatus status =
      modern2usbBtOutputTestFrameStatus();
  out.print(F("BTOUTFRAME TEST="));
  out.print(status.active ? 1 : 0);
  out.print(F(" CONN="));
  out.print(status.connected ? 1 : 0);
  out.print(F(" BTN=0x"));
  out.print(status.digital_buttons, HEX);
  out.print(F(" LX="));
  out.print(status.lx);
  out.print(F(" LY="));
  out.print(status.ly);
  out.print(F(" RX="));
  out.print(status.rx);
  out.print(F(" RY="));
  out.print(status.ry);
  out.print(F(" L2="));
  out.print((int)status.analog_l2);
  out.print(F(" R2="));
  out.print((int)status.analog_r2);
  out.print(F(" REMAIN_MS="));
  out.print(status.remaining_ms);
  out.print(F(" SEQ="));
  out.println(status.sequence);
}

bool parseBtOutputTestDuration(char*& text, uint32_t* durationMs) {
  text = serialSkipSpaces(text);
  if (*text == '\0') {
    *durationMs = 2000;
    return true;
  }
  long duration = 0;
  if (!serialParseLongToken(text, &duration) ||
      *serialSkipSpaces(text) != '\0' ||
      duration < 100 || duration > 60000) {
    return false;
  }
  *durationMs = static_cast<uint32_t>(duration);
  return true;
}

bool setBtOutputTestFrame(
    Print& out, uint32_t buttons,
    long lx, long ly, long rx, long ry, long l2, long r2,
    uint32_t durationMs) {
  if (lx < -32768 || lx > 32767 || ly < -32768 || ly > 32767 ||
      rx < -32768 || rx > 32767 || ry < -32768 || ry > 32767 ||
      l2 < 0 || l2 > 255 || r2 < 0 || r2 > 255) {
    out.println(F("ERR:BAD_BT_OUTPUT_FRAME_RANGE"));
    return true;
  }
  if (!modern2usbBtOutputSetTestFrame(
          true, buttons,
          static_cast<int16_t>(lx), static_cast<int16_t>(ly),
          static_cast<int16_t>(rx), static_cast<int16_t>(ry),
          static_cast<uint8_t>(l2), static_cast<uint8_t>(r2),
          durationMs)) {
    out.println(F("ERR:BT_OUTPUT_NOT_ACTIVE"));
    return true;
  }
  out.println(F("OK:BT_OUTPUT_TEST_FRAME"));
  printBtOutputTestFrameStatus(out);
  return true;
}

bool handleBtOutputTestCommand(char* text, Print& out) {
  char* remainder = nullptr;
  if (serialTextEqualsExact(text, "OUTPUT FRAME STATUS") ||
      serialTextEqualsExact(text, "OUTPUT TEST STATUS")) {
    printBtOutputTestFrameStatus(out);
    return true;
  }
  if (serialTextEqualsExact(text, "OUTPUT CLEAR") ||
      serialTextEqualsExact(text, "OUTPUT FRAME CLEAR") ||
      serialTextEqualsExact(text, "OUTPUT TEST CLEAR")) {
    modern2usbBtOutputClearTestFrame();
    out.println(F("OK:BT_OUTPUT_TEST_CLEAR"));
    printBtOutputTestFrameStatus(out);
    return true;
  }
  if (serialCommandStartsWith(text, "OUTPUT NEUTRAL", &remainder)) {
    uint32_t durationMs = 0;
    if (!parseBtOutputTestDuration(remainder, &durationMs)) {
      out.println(F("ERR:BAD_BT_OUTPUT_DURATION"));
      return true;
    }
    return setBtOutputTestFrame(
        out, 0, 0, 0, 0, 0, 0, 0, durationMs);
  }
  if (serialCommandStartsWith(text, "OUTPUT TEST", &remainder)) {
    uint32_t durationMs = 0;
    if (!parseBtOutputTestDuration(remainder, &durationMs)) {
      out.println(F("ERR:BAD_BT_OUTPUT_DURATION"));
      return true;
    }
    // A + Start, asymmetric sticks, and distinct triggers form a compact
    // end-to-end signature that cannot be mistaken for a neutral frame.
    return setBtOutputTestFrame(
        out, 0x00000401u, 12000, -12000, -8000, 8000, 64, 192,
        durationMs);
  }
  if (!serialCommandStartsWith(text, "OUTPUT FRAME", &remainder)) {
    return false;
  }

  remainder = serialSkipSpaces(remainder);
  if (*remainder == '-') {
    out.println(F("ERR:BAD_BT_OUTPUT_BUTTONS"));
    return true;
  }
  uint32_t buttons = 0;
  long lx = 0;
  long ly = 0;
  long rx = 0;
  long ry = 0;
  long l2 = 0;
  long r2 = 0;
  if (!serialParseUint32Token(remainder, &buttons) ||
      !serialParseLongToken(remainder, &lx) ||
      !serialParseLongToken(remainder, &ly) ||
      !serialParseLongToken(remainder, &rx) ||
      !serialParseLongToken(remainder, &ry) ||
      !serialParseLongToken(remainder, &l2) ||
      !serialParseLongToken(remainder, &r2)) {
    out.println(F("ERR:BAD_BT_OUTPUT_FRAME"));
    return true;
  }
  uint32_t durationMs = 0;
  if (!parseBtOutputTestDuration(remainder, &durationMs)) {
    out.println(F("ERR:BAD_BT_OUTPUT_DURATION"));
    return true;
  }
  return setBtOutputTestFrame(
      out, buttons, lx, ly, rx, ry, l2, r2, durationMs);
}
#endif

bool validateEsp32BondIndex(uint8_t index, Print& out) {
  const Esp32SpiRuntimeStatus status = esp32SpiRuntimeStatus();
  if (status.bond_count == 0 || index >= status.bond_count) {
    out.println(F("ERR:BT_BOND_NOT_FOUND"));
    return false;
  }
  return true;
}
#endif

bool handleBluetoothSerialCommandBody(char* text, Print& out) {
  if (*text == '\0' || serialTextEqualsExact(text, "STATUS")) {
    bluetooth_pairing_write_status(out);
#ifdef ENABLE_INPUT_ESP32_SPI
    esp32SpiWriteStatus(out);
#endif
    return true;
  }

  if (serialTextEqualsExact(text, "PAIR") ||
      serialTextEqualsExact(text, "START") ||
      serialTextEqualsExact(text, "SCAN")) {
    if (!bluetoothPairingTransportActive()) {
      out.println(F("ERR:BT_INPUT_NOT_ACTIVE"));
      return true;
    }
    bluetooth_pairing_request(BLUETOOTH_PAIRING_SOURCE_SERIAL);
    out.println(F("OK:BT_PAIR_REQUESTED"));
    bluetooth_pairing_write_status(out);
    return true;
  }

  if (serialTextEqualsExact(text, "CANCEL") ||
      serialTextEqualsExact(text, "STOP")) {
    bluetooth_pairing_cancel();
    out.println(F("OK:BT_PAIR_CANCELLED"));
    bluetooth_pairing_write_status(out);
    return true;
  }

#ifdef ENABLE_USB_BT_HCI
  if (serialTextEqualsExact(text, "DISCONNECT") ||
      serialTextEqualsExact(text, "DISC")) {
    if (!usb_bt_hci_request_disconnect()) {
      out.println(F("ERR:BT_DISCONNECT_NOT_CONNECTED"));
      return true;
    }
    out.println(F("OK:BT_DISCONNECT"));
    return true;
  }

  if (serialTextEqualsExact(text, "BONDS") ||
      serialTextEqualsExact(text, "SLOTS")) {
    printBluetoothBondSlots(out);
    return true;
  }

  if (serialTextEqualsExact(text, "FORGET") ||
      serialTextEqualsExact(text, "FORGET ALL") ||
      serialTextEqualsExact(text, "CLEAR") ||
      serialTextEqualsExact(text, "CLEAR ALL") ||
      serialTextEqualsExact(text, "UNPAIR")) {
    out.println(F("ERR:CONFIRM_REQUIRED"));
    return true;
  }

  if (serialTextEqualsExact(text, "FORGET CONFIRM") ||
      serialTextEqualsExact(text, "FORGET ALL CONFIRM") ||
      serialTextEqualsExact(text, "CLEAR CONFIRM") ||
      serialTextEqualsExact(text, "CLEAR ALL CONFIRM") ||
      serialTextEqualsExact(text, "UNPAIR CONFIRM")) {
    if (!usb_bt_hci_forget_bond()) {
      out.println(F("ERR:BT_BOND_CLEAR_FAILED"));
      bluetooth_pairing_write_status(out);
      return true;
    }
    bluetooth_pairing_cancel();
    out.println(F("OK:BT_BOND_CLEARED"));
    bluetooth_pairing_write_status(out);
    return true;
  }

  if (serialTextEqualsExact(text, "HID") ||
      serialTextEqualsExact(text, "L2CAP") ||
      serialTextEqualsExact(text, "CONTROL")) {
    if (!usb_bt_hci_request_hid_control()) {
      out.println(F("ERR:BT_HID_CONTROL_NOT_READY"));
      return true;
    }
    out.println(F("OK:BT_HID_CONTROL"));
    return true;
  }

  if (serialTextEqualsExact(text, "INT") ||
      serialTextEqualsExact(text, "INTR") ||
      serialTextEqualsExact(text, "INTERRUPT")) {
    if (!usb_bt_hci_request_hid_interrupt()) {
      out.println(F("ERR:BT_HID_INTERRUPT_NOT_READY"));
      return true;
    }
    out.println(F("OK:BT_HID_INTERRUPT"));
    return true;
  }

  if (serialTextEqualsExact(text, "LE") ||
      serialTextEqualsExact(text, "BLE") ||
      serialTextEqualsExact(text, "LESCAN") ||
      serialTextEqualsExact(text, "LE SCAN")) {
    if (!usb_bt_hci_request_le_scan(true)) {
      out.println(F("ERR:BT_LE_SCAN_NOT_READY"));
      return true;
    }
    out.println(F("OK:BT_LE_SCAN"));
    return true;
  }

  if (serialTextEqualsExact(text, "LESTOP") ||
      serialTextEqualsExact(text, "LE STOP") ||
      serialTextEqualsExact(text, "BLESTOP") ||
      serialTextEqualsExact(text, "BLE STOP")) {
    if (!usb_bt_hci_request_le_scan(false)) {
      out.println(F("ERR:BT_LE_STOP_NOT_READY"));
      return true;
    }
    out.println(F("OK:BT_LE_STOP"));
    return true;
  }

  if (serialTextEqualsExact(text, "LECONNECT") ||
      serialTextEqualsExact(text, "LE CONNECT") ||
      serialTextEqualsExact(text, "BLECONNECT") ||
      serialTextEqualsExact(text, "BLE CONNECT")) {
    if (!usb_bt_hci_request_le_connect_last_controller()) {
      out.println(F("ERR:BT_LE_CONNECT_NO_CONTROLLER_OR_BUSY"));
      return true;
    }
    out.println(F("OK:BT_LE_CONNECT"));
    return true;
  }

  char* remainder = nullptr;
  if (serialCommandStartsWith(text, "CONNECT", &remainder)) {
    uint8_t addr[6] = {};
    if (!parseBtConnectTarget(remainder, addr)) {
      out.println(F("ERR:BAD_BT_ADDR"));
      return true;
    }
    if (!usb_bt_hci_request_connect(addr)) {
      out.println(F("ERR:BT_CONNECT_BUSY_OR_NOT_READY"));
      return true;
    }
    out.print(F("OK:BT_CONNECT "));
    printBtAddress(out, addr);
    out.println();
    return true;
  }
#elif defined(ENABLE_INPUT_ESP32_SPI)
  if (serialTextEqualsExact(text, "BONDS") ||
      serialTextEqualsExact(text, "SLOTS")) {
    printEsp32BondStatus(out);
    return true;
  }

  char* remainder = nullptr;
  if (serialCommandStartsWith(text, "SELECT", &remainder)) {
    uint8_t bondIndex = 0;
    if (!parseBondIndex(remainder, &bondIndex)) {
      out.println(F("ERR:BAD_BT_BOND_INDEX"));
      return true;
    }
    if (!bluetoothPairingTransportActive()) {
      out.println(F("ERR:BT_INPUT_NOT_ACTIVE"));
      return true;
    }
    if (!validateEsp32BondIndex(bondIndex, out)) {
      return true;
    }
    esp32SpiSelectBond(bondIndex);
    out.print(F("OK:BT_BOND_SELECTED INDEX="));
    out.println((int)bondIndex);
    return true;
  }

  if (serialCommandStartsWith(text, "RECONNECT", &remainder)) {
    if (!bluetoothPairingTransportActive()) {
      out.println(F("ERR:BT_INPUT_NOT_ACTIVE"));
      return true;
    }

    const Esp32SpiRuntimeStatus status = esp32SpiRuntimeStatus();
    uint8_t bondIndex = status.selected_bond_index;
    if (*remainder != '\0') {
      if (!parseBondIndex(remainder, &bondIndex)) {
        out.println(F("ERR:BAD_BT_BOND_INDEX"));
        return true;
      }
    }
    if (!validateEsp32BondIndex(bondIndex, out)) {
      return true;
    }

    esp32SpiRequestReconnectBond(bondIndex);
    out.print(F("OK:BT_RECONNECT_REQUESTED INDEX="));
    out.println((int)bondIndex);
    return true;
  }

  if (serialTextEqualsExact(text, "FORGET") ||
      serialTextEqualsExact(text, "FORGET ALL") ||
      serialTextEqualsExact(text, "CLEAR") ||
      serialTextEqualsExact(text, "CLEAR ALL") ||
      serialTextEqualsExact(text, "UNPAIR")) {
    out.println(F("ERR:CONFIRM_REQUIRED"));
    return true;
  }

  if (serialTextEqualsExact(text, "FORGET ALL CONFIRM") ||
      serialTextEqualsExact(text, "CLEAR ALL CONFIRM") ||
      serialTextEqualsExact(text, "CLEAR CONFIRM") ||
      serialTextEqualsExact(text, "UNPAIR CONFIRM")) {
    if (!bluetoothPairingTransportActive()) {
      out.println(F("ERR:BT_INPUT_NOT_ACTIVE"));
      return true;
    }
    const bool forgotten =
        esp32SpiForgetAllBondsDurableBlocking(5000);
    bluetooth_pairing_cancel();
    out.println(forgotten
        ? F("OK:BT_BONDS_CLEARED")
        : F("ERR:BT_BOND_CLEAR_FAILED"));
    bluetooth_pairing_write_status(out);
    return true;
  }

  if (serialCommandStartsWith(text, "FORGET", &remainder)) {
    uint8_t bondIndex = 0;
    bool confirmationMissing = false;
    if (!parseBondIndexAndConfirmation(
            remainder, &bondIndex, &confirmationMissing)) {
      out.println(confirmationMissing
          ? F("ERR:CONFIRM_REQUIRED")
          : F("ERR:BAD_BT_BOND_INDEX"));
      return true;
    }
    if (!bluetoothPairingTransportActive()) {
      out.println(F("ERR:BT_INPUT_NOT_ACTIVE"));
      return true;
    }
    if (!validateEsp32BondIndex(bondIndex, out)) {
      return true;
    }
    esp32SpiRequestForgetBond(bondIndex);
    out.print(F("OK:BT_BOND_FORGET_REQUESTED INDEX="));
    out.println((int)bondIndex);
    return true;
  }

  if (serialTextEqualsExact(text, "OUTPUT") ||
      serialTextEqualsExact(text, "OUTPUT STATUS")) {
#if defined(ADAPT_CAP_OUTPUT_TRANSPORT_SELECTION) && \
    defined(ENABLE_EXPERIMENTAL_MODERN2USB_BT_OUTPUT)
    out.print(F("BTOUT PREF="));
    out.print(modern2usbBtOutputPreferenceName(modern2usbBtOutputPreference()));
    out.print(F(" ACTIVE="));
    out.print(modern2usbBtOutputActiveName());
    out.print(F(" PERSONA="));
    out.println(modern2usbBtOutputPersonaName(modern2usbBtOutputPersona()));
#endif
    printEsp32BtOutputStatus(out);
#if defined(ADAPT_CAP_OUTPUT_TRANSPORT_SELECTION) && \
    defined(ENABLE_EXPERIMENTAL_MODERN2USB_BT_OUTPUT)
    writeBtOutputTestStatus(out);
#endif
    return true;
  }

#if defined(ADAPT_CAP_OUTPUT_TRANSPORT_SELECTION) && \
    defined(ENABLE_EXPERIMENTAL_MODERN2USB_BT_OUTPUT)
  char* windowArguments = nullptr;
  if (serialCommandStartsWith(text, "OUTPUT WINDOW", &windowArguments)) {
    uint16_t requestedWindow = 0;
    windowArguments = serialSkipSpaces(windowArguments);
    if (*windowArguments == '\0' ||
        !parseBtOutputTestUint16(windowArguments, requestedWindow) ||
        *windowArguments != '\0' || requestedWindow < 1 ||
        requestedWindow > 10) {
      out.println(F("ERR:BT_OUTPUT_WINDOW_RANGE 1-10"));
      return true;
    }
    esp32SpiSetBtOutputWindow(static_cast<uint8_t>(requestedWindow));
    out.print(F("OK:BT_OUTPUT_WINDOW="));
    out.println((int)requestedWindow);
    return true;
  }

  if (serialTextEqualsExact(text, "OUTPUT TEST STATUS")) {
    writeBtOutputTestStatus(out);
    printBtOutputTestFrameStatus(out);
    return true;
  }

  char* testArguments = nullptr;
  if (serialCommandStartsWith(text, "OUTPUT TEST START", &testArguments)) {
    uint16_t requestedHz = kDefaultBtOutputTestHz;
    uint16_t durationSeconds = kDefaultBtOutputTestSeconds;
    testArguments = serialSkipSpaces(testArguments);
    if (*testArguments != '\0' &&
        !parseBtOutputTestUint16(testArguments, requestedHz)) {
      out.println(F("ERR:BAD_BT_OUTPUT_TEST_ARGS"));
      return true;
    }
    if (*testArguments != '\0' &&
        !parseBtOutputTestUint16(testArguments, durationSeconds)) {
      out.println(F("ERR:BAD_BT_OUTPUT_TEST_ARGS"));
      return true;
    }
    if (*testArguments != '\0') {
      out.println(F("ERR:BAD_BT_OUTPUT_TEST_ARGS"));
      return true;
    }

    const Modern2UsbBtOutputTestStartResult result =
        modern2usbBtOutputTestStart(requestedHz, durationSeconds);
    switch (result) {
      case MODERN2USB_BT_OUTPUT_TEST_START_OK:
        out.println(F("OK:BT_OUTPUT_TEST_STARTED"));
        writeBtOutputTestStatus(out);
        return true;
      case MODERN2USB_BT_OUTPUT_TEST_START_INVALID_RATE:
        out.println(F("ERR:BT_OUTPUT_TEST_HZ_RANGE 1-1000"));
        return true;
      case MODERN2USB_BT_OUTPUT_TEST_START_INVALID_DURATION:
        out.println(F("ERR:BT_OUTPUT_TEST_SECONDS_RANGE 1-3600"));
        return true;
      case MODERN2USB_BT_OUTPUT_TEST_START_ALREADY_ACTIVE:
        out.println(F("ERR:BT_OUTPUT_TEST_ACTIVE"));
        writeBtOutputTestStatus(out);
        return true;
      case MODERN2USB_BT_OUTPUT_TEST_START_OUTPUT_INACTIVE:
        out.println(F("ERR:BT_OUTPUT_NOT_ACTIVE"));
        printEsp32BtOutputStatus(out);
        return true;
      case MODERN2USB_BT_OUTPUT_TEST_START_LINK_NOT_READY:
      default:
        out.println(F("ERR:BT_OUTPUT_LINK_NOT_READY"));
        printEsp32BtOutputStatus(out);
        return true;
    }
  }

  if (serialTextEqualsExact(text, "OUTPUT TEST STOP")) {
    out.println(modern2usbBtOutputTestStop()
        ? F("OK:BT_OUTPUT_TEST_STOPPED")
        : F("ERR:BT_OUTPUT_TEST_NOT_ACTIVE"));
    writeBtOutputTestStatus(out);
    return true;
  }
#endif

#if defined(ADAPT_CAP_OUTPUT_TRANSPORT_SELECTION)
  if (handleBtOutputTestCommand(text, out)) {
    return true;
  }
#endif

  if (serialTextEqualsExact(text, "OUTPUT FORGET")) {
    out.println(F("ERR:CONFIRM_REQUIRED"));
    return true;
  }

  if (serialTextEqualsExact(text, "OUTPUT FORGET CONFIRM")) {
    const bool forgotten =
        esp32SpiForgetBtOutputBondBlocking(5000);
    out.println(forgotten
        ? F("OK:BT_OUTPUT_BOND_FORGOTTEN")
        : F("ERR:BT_OUTPUT_BOND_FORGET_FAILED"));
    printEsp32BtOutputStatus(out);
    return true;
  }
#endif

  out.println(F("ERR:BAD_BT_CMD"));
  return true;
}

bool bluetoothHandleSerialCommand(const char* command, Print& out) {
  char* remainder = nullptr;
  if (!serialCommandStartsWith(command, "BT", &remainder) &&
      !serialCommandStartsWith(command, "BTPAIR", &remainder)) {
    return false;
  }
  return handleBluetoothSerialCommandBody(remainder, out);
}

void bluetoothAppendSerialHelp(Print& out) {
#ifdef ENABLE_USB_BT_HCI
  out.print(F(",BT,BT STATUS,BT PAIR,BT CANCEL,BT FORGET [ALL] CONFIRM,BT BONDS,BT LE,BT LESTOP,BT LECONNECT,BT CONNECT <ADDR|LAST|N>"));
#elif defined(ENABLE_INPUT_ESP32_SPI)
  out.print(F(",BT,BT STATUS,BT PAIR,BT CANCEL,BT BONDS,BT SELECT <0-7>,BT RECONNECT [0-7],BT FORGET <0-7> CONFIRM,BT FORGET ALL CONFIRM,BT OUTPUT STATUS,BT OUTPUT FORGET CONFIRM"));
#if defined(ADAPT_CAP_OUTPUT_TRANSPORT_SELECTION)
  out.print(F(",BT OUTPUT TEST [MS],BT OUTPUT FRAME <BUTTONS> <LX> <LY> <RX> <RY> <L2> <R2> [MS],BT OUTPUT NEUTRAL [MS],BT OUTPUT FRAME STATUS,BT OUTPUT CLEAR"));
#if defined(ENABLE_EXPERIMENTAL_MODERN2USB_BT_OUTPUT)
  out.print(F(",BT OUTPUT WINDOW <1-10>,BT OUTPUT TEST START [HZ] [SECONDS],BT OUTPUT TEST STATUS,BT OUTPUT TEST STOP"));
#endif
#endif
#else
  out.print(F(",BT,BT STATUS,BT PAIR,BT CANCEL"));
#endif
}

void bluetoothAppendSerialState(Print& out) {
  bluetooth_pairing_write_status(out);
}

bool bluetoothShouldHideMenuItem(menu_item_enum item, bool* hidden) {
  switch (item) {
    case menu_item_bluetooth_pairing:
    case menu_item_bluetooth_forget:
      *hidden = !bluetoothPairingTransportActive();
      return true;
    default:
      return false;
  }
}

bool bluetoothHandleMenuItem(menu_item_enum item, menu_item_action action) {
  switch (item) {
    case menu_item_bluetooth_pairing:
      switch (action) {
        case item_action_display: {
#ifdef USE_I2C_DISPLAY
          const BluetoothPairingStatus pairStatus = bluetooth_pairing_status();
          if (!pairStatus.supported || !bluetoothPairingTransportActive()) {
            display.print("N/A");
          } else if (pairStatus.pending) {
            display.print("Queued");
          } else if (pairStatus.active) {
            display.print("Pairing");
          } else if (pairStatus.failed_count > 0 && pairStatus.completed_count == 0) {
            display.print("Failed");
          } else {
            display.print("Start");
          }
#endif
          break;
        }
        case item_action_change:
        case item_action_change_prev:
          if (!bluetoothPairingTransportActive()) {
            buzzer.playError();
            break;
          }
          bluetooth_pairing_request(BLUETOOTH_PAIRING_SOURCE_MENU);
          isMenuOpen = false;
          isQuickConfigOpen = false;
          forceMainDisplayRefresh();
          buzzer.playMenuEnter();
          break;
        default:
          break;
      }
      return true;

    case menu_item_bluetooth_forget:
      switch (action) {
        case item_action_display:
#ifdef USE_I2C_DISPLAY
          display.print(bluetooth_pairing_supported() ? "Clear" : "N/A");
#endif
          break;
        case item_action_change:
        case item_action_change_prev:
          if (!bluetoothPairingTransportActive()) {
            buzzer.playError();
            break;
          }
#ifdef ENABLE_USB_BT_HCI
          if (!usb_bt_hci_forget_bond()) {
            buzzer.playError();
            break;
          }
          bluetooth_pairing_cancel();
          isMenuOpen = false;
          isQuickConfigOpen = false;
          bluetoothFeatureShowCleared();
          buzzer.playSave();
#elif defined(ENABLE_INPUT_ESP32_SPI)
          esp32SpiRequestForgetBonds();
          bluetooth_pairing_cancel();
          isMenuOpen = false;
          isQuickConfigOpen = false;
          bluetoothFeatureShowCleared();
          buzzer.playSave();
#else
          buzzer.playError();
#endif
          break;
        default:
          break;
      }
      return true;

    default:
      return false;
  }
}

#ifdef USE_I2C_DISPLAY
bool bluetoothPairingDisplayVisible = false;
uint32_t bluetoothStatusDisplayUntilMs = 0;
uint32_t lastBluetoothDisconnectCount = 0;
uint32_t lastBluetoothConnectFailCount = 0;
uint32_t lastBluetoothReconnectFailCount = 0;
bool lastBluetoothConnected = false;
char lastBluetoothControllerLabel[12] = {};
char renderedBluetoothControllerLabel[12] = {};

enum BluetoothStatusDisplayKind : uint8_t {
  BT_DISPLAY_NONE = 0,
  BT_DISPLAY_PAIRING,
  BT_DISPLAY_CONNECTING,
  BT_DISPLAY_CONNECTED,
  BT_DISPLAY_DISCONNECTED,
  BT_DISPLAY_RECONNECT_FAILED,
  BT_DISPLAY_CLEARED,
  BT_DISPLAY_OUTPUT_PAIRING,
};

BluetoothStatusDisplayKind bluetoothStatusDisplayKind = BT_DISPLAY_NONE;
BluetoothStatusDisplayKind renderedBluetoothStatusDisplayKind = BT_DISPLAY_NONE;

uint8_t centeredColForText(const char* text, uint8_t charWidth) {
  const uint16_t pixelWidth = static_cast<uint16_t>(strlen(text)) * charWidth;
  return (pixelWidth >= 128) ? 0 : static_cast<uint8_t>((128 - pixelWidth) / 2);
}

void renderCenteredTextRow(const char* text, uint8_t row, uint8_t charWidth) {
  display.setRow(row);
  display.setCol(centeredColForText(text, charWidth));
  display.print(text);
}

void setBluetoothTransientDisplay(BluetoothStatusDisplayKind kind, uint32_t durationMs) {
  bluetoothStatusDisplayKind = kind;
  bluetoothStatusDisplayUntilMs = millis() + durationMs;
}

#ifdef ENABLE_USB_BT_HCI
const char* currentBluetoothControllerLabel(const UsbBtHciStatus& btStatus) {
  const char* typeLabel = bluetoothControllerTypeLabel(btStatus.active_controller_type);
  if (typeLabel) {
    return typeLabel;
  }
  typeLabel = bluetoothControllerTypeLabel(btStatus.bond_controller_type);
  if (typeLabel && (btStatus.connected || btStatus.connection_pending)) {
    return typeLabel;
  }
  for (uint8_t i = 0; i < max_devices && i < MAX_USB_OUT; ++i) {
    const controller_state_t& frame = controllerFrameConst(i);
    if (frame.connected && frame.controller_type_name[0] != '\0') {
      return frame.controller_type_name;
    }
  }
  return lastBluetoothControllerLabel[0] ? lastBluetoothControllerLabel : nullptr;
}
#endif

void rememberBluetoothControllerLabel(const char* label) {
  if (!label || label[0] == '\0') {
    return;
  }
  strncpy(lastBluetoothControllerLabel, label, sizeof(lastBluetoothControllerLabel) - 1);
  lastBluetoothControllerLabel[sizeof(lastBluetoothControllerLabel) - 1] = '\0';
}

void renderBluetoothStatusText(BluetoothStatusDisplayKind kind, const char* controllerLabel) {
  display.clear();
  display.setContrast(display_contrast);
  display.setFont(System5x7);
  display.set2X();

  switch (kind) {
    case BT_DISPLAY_PAIRING:
      renderCenteredTextRow("Pairing", 1, 12);
      renderCenteredTextRow("BT...", 3, 12);
      display.set1X();
      renderCenteredTextRow("Put controller in", 6, 6);
      renderCenteredTextRow("pairing mode", 7, 6);
      break;
    case BT_DISPLAY_CONNECTING:
      renderCenteredTextRow(controllerLabel ? controllerLabel : "BT", 1, 12);
      renderCenteredTextRow("Connecting", 3, 12);
      break;
    case BT_DISPLAY_CONNECTED:
      renderCenteredTextRow(controllerLabel ? controllerLabel : "BT", 1, 12);
      renderCenteredTextRow("Connected", 3, 12);
      break;
    case BT_DISPLAY_DISCONNECTED:
      renderCenteredTextRow(controllerLabel ? controllerLabel : "BT", 1, 12);
      display.set1X();
      renderCenteredTextRow("Disconnected", 6, 6);
      display.set2X();
      break;
    case BT_DISPLAY_RECONNECT_FAILED:
      renderCenteredTextRow("Reconnect", 1, 12);
      renderCenteredTextRow("Failed", 3, 12);
      break;
    case BT_DISPLAY_CLEARED:
      renderCenteredTextRow("BT Pairs", 1, 12);
      renderCenteredTextRow("Cleared", 3, 12);
      break;
    case BT_DISPLAY_OUTPUT_PAIRING:
      renderCenteredTextRow("BT Output", 1, 12);
      renderCenteredTextRow("Pairing", 3, 12);
      display.set1X();
      renderCenteredTextRow("Pair from host BT", 6, 6);
      renderCenteredTextRow("settings", 7, 6);
      break;
    case BT_DISPLAY_NONE:
    default:
      break;
  }
}

bool bluetoothRenderOledTransient() {
  const BluetoothPairingStatus pairStatus = bluetooth_pairing_status();
  BluetoothStatusDisplayKind desired = BT_DISPLAY_NONE;
  bool sticky = false;

  if (pairStatus.supported && (pairStatus.pending || pairStatus.active)) {
    desired = BT_DISPLAY_PAIRING;
    sticky = true;
  }

#ifdef ENABLE_USB_BT_HCI
  const UsbBtHciStatus btStatus = usb_bt_hci_status();
  const char* controllerLabel = currentBluetoothControllerLabel(btStatus);
  const bool isSonyBtPad =
    btStatus.active_controller_type == BLUETOOTH_CONTROLLER_TYPE_DUALSHOCK4 ||
    btStatus.active_controller_type == BLUETOOTH_CONTROLLER_TYPE_DUALSENSE ||
    btStatus.bond_controller_type == BLUETOOTH_CONTROLLER_TYPE_DUALSHOCK4 ||
    btStatus.bond_controller_type == BLUETOOTH_CONTROLLER_TYPE_DUALSENSE;
  const bool btConnected =
    btStatus.connected &&
    btStatus.l2cap_interrupt_open &&
    (!isSonyBtPad || btStatus.hid_last_interrupt_ms != 0);
  const bool btLinkBringup = btStatus.connected && !btConnected;
  const bool btConnecting =
    !btConnected &&
    (btStatus.connection_pending ||
     btLinkBringup ||
     (btStatus.connected &&
      (btStatus.l2cap_control_pending ||
       btStatus.l2cap_control_open ||
       btStatus.l2cap_interrupt_pending ||
       btStatus.auth_request_count > 0 ||
       btStatus.encrypt_request_count > 0)));
  const bool btReconnectFailed =
    !btConnected &&
    btStatus.bond_count > 0 &&
    (btStatus.connect_fail_count != lastBluetoothConnectFailCount ||
     btStatus.auto_connect_fail_count != lastBluetoothReconnectFailCount);
  if (desired == BT_DISPLAY_NONE && btStatus.connection_pending) {
    desired = BT_DISPLAY_CONNECTING;
    sticky = true;
  }
  if (btConnected) {
    // Remote-name classification can arrive after the first HID packets. Keep
    // the disconnect label synced to the latest stable controller family.
    rememberBluetoothControllerLabel(controllerLabel);
  }
  if (!lastBluetoothConnected && btConnected) {
    setBluetoothTransientDisplay(BT_DISPLAY_CONNECTED, 1500);
  } else if (lastBluetoothConnected && !btConnected && btStatus.ready) {
    setBluetoothTransientDisplay(BT_DISPLAY_DISCONNECTED, 2000);
  }
  if (btReconnectFailed) {
    setBluetoothTransientDisplay(BT_DISPLAY_RECONNECT_FAILED, 2000);
    if (desired == BT_DISPLAY_NONE) {
      desired = BT_DISPLAY_RECONNECT_FAILED;
    }
  }
  if (desired == BT_DISPLAY_NONE && btConnecting) {
    desired = BT_DISPLAY_CONNECTING;
    sticky = true;
  }
  lastBluetoothConnected = btConnected;
  lastBluetoothDisconnectCount = btStatus.disconnect_count;
  lastBluetoothConnectFailCount = btStatus.connect_fail_count;
  lastBluetoothReconnectFailCount = btStatus.auto_connect_fail_count;
#endif

  if (desired == BT_DISPLAY_NONE &&
      bluetoothStatusDisplayUntilMs != 0 &&
      (int32_t)(millis() - bluetoothStatusDisplayUntilMs) < 0) {
    desired = bluetoothStatusDisplayKind;
  }

  if (desired == BT_DISPLAY_NONE) {
    if (bluetoothPairingDisplayVisible) {
      bluetoothPairingDisplayVisible = false;
      bluetoothStatusDisplayKind = BT_DISPLAY_NONE;
      bluetoothStatusDisplayUntilMs = 0;
      renderedBluetoothStatusDisplayKind = BT_DISPLAY_NONE;
      renderedBluetoothControllerLabel[0] = '\0';
      forceMainDisplayRefresh();
    }
    return false;
  }

  const char* renderLabel =
#ifdef ENABLE_USB_BT_HCI
      controllerLabel ? controllerLabel : "";
#else
      "";
#endif
  const bool contentChanged =
      !bluetoothPairingDisplayVisible ||
      renderedBluetoothStatusDisplayKind != desired ||
      strncmp(renderedBluetoothControllerLabel,
              renderLabel,
              sizeof(renderedBluetoothControllerLabel)) != 0;
  if (!contentChanged) {
    return true;
  }

#ifdef ENABLE_USB_BT_HCI
  renderBluetoothStatusText(desired, controllerLabel);
#else
  renderBluetoothStatusText(desired, nullptr);
#endif

  bluetoothPairingDisplayVisible = true;
  if (sticky) {
    bluetoothStatusDisplayKind = desired;
  }
  renderedBluetoothStatusDisplayKind = desired;
  strncpy(renderedBluetoothControllerLabel, renderLabel, sizeof(renderedBluetoothControllerLabel) - 1);
  renderedBluetoothControllerLabel[sizeof(renderedBluetoothControllerLabel) - 1] = '\0';
  return true;
}
#endif

}  // namespace

void bluetoothFeatureShowCleared() {
#ifdef USE_I2C_DISPLAY
  setBluetoothTransientDisplay(BT_DISPLAY_CLEARED, 2000);
  renderedBluetoothStatusDisplayKind = BT_DISPLAY_NONE;
  renderedBluetoothControllerLabel[0] = '\0';
  forceMainDisplayRefresh();
#endif
}

void bluetoothFeatureShowOutputPairing() {
#ifdef USE_I2C_DISPLAY
  setBluetoothTransientDisplay(BT_DISPLAY_OUTPUT_PAIRING, 2000);
  renderedBluetoothStatusDisplayKind = BT_DISPLAY_NONE;
  renderedBluetoothControllerLabel[0] = '\0';
  forceMainDisplayRefresh();
#endif
}

bool bluetoothFeatureHandleHomeButtonEvent(ButtonEvent modeEvent, bool modeButtonPressed) {
  (void)modeButtonPressed;

  if (!bluetoothPairingTransportActive()) {
    return false;
  }

  const BluetoothPairingStatus pairing = bluetooth_pairing_status();
  if (!(pairing.pending || pairing.active)) {
    return false;
  }

  if (modeEvent == BTN_EVENT_SINGLE ||
      modeEvent == BTN_EVENT_DOUBLE ||
      modeEvent == BTN_EVENT_LONG) {
    bluetooth_pairing_cancel();
    buzzer.playError();
    return true;
  }
  return false;
}

bool bluetoothFeatureHandleHomeNavigationButtonEvent(ButtonEvent navigationEvent) {
  if (navigationEvent == BTN_EVENT_LONG_RELEASE &&
      navigationLongReleasePending) {
    navigationLongReleasePending = false;
    return true;
  }

  const bool outputOwnsHold = bluetoothOutputOwnsNavigationHold();
  const bool inputPairingAvailable = bluetoothPairingTransportActive();
  if (!outputOwnsHold && !inputPairingAvailable) {
    return false;
  }

  const BluetoothPairingStatus pairing = bluetooth_pairing_status();
  switch (navigationEvent) {
    case BTN_EVENT_SINGLE:
    case BTN_EVENT_DOUBLE:
      navigationLongReleasePending = false;
      if (inputPairingAvailable && (pairing.pending || pairing.active)) {
        bluetooth_pairing_cancel();
        buzzer.playError();
        return true;
      }
      // The case says RESET, so an ordinary tap must fall through to reboot.
      return false;

    case BTN_EVENT_LONG:
      navigationLongReleasePending = true;
      if (outputOwnsHold) {
#ifdef ENABLE_INPUT_ESP32_SPI
        const Esp32SpiRuntimeStatus status = esp32SpiRuntimeStatus();
        if (!status.bt_output_connected) {
          // This erases only the peripheral-role host bond and leaves the
          // ESP32 in Bluetooth-output advertising mode.
          esp32SpiRequestForgetBtOutputBond();
          bluetoothFeatureShowOutputPairing();
          buzzer.playSave();
        } else {
          // Never drop a working output host through a blind home-screen hold.
          buzzer.playError();
        }
#endif
      } else if (pairing.pending || pairing.active) {
        bluetooth_pairing_cancel();
        buzzer.playError();
      } else {
        bluetooth_pairing_request(BLUETOOTH_PAIRING_SOURCE_RESET_BUTTON);
        buzzer.playMenuEnter();
      }
      return true;

    case BTN_EVENT_LONG_RELEASE:
      // Consume even if transport state changed after the long-press action.
      return true;

    default:
      return false;
  }
}

const FeatureModule kBluetoothFeatureModule = {
  "bluetooth",
  bluetoothHandleMenuItem,
  bluetoothShouldHideMenuItem,
  bluetoothHandleSerialCommand,
  bluetoothAppendSerialHelp,
  bluetoothAppendSerialState,
#ifdef USE_I2C_DISPLAY
  bluetoothRenderOledTransient,
#else
  nullptr,
#endif
};

#else

void bluetoothFeatureShowCleared() {}
bool bluetoothFeatureHandleHomeButtonEvent(ButtonEvent, bool) { return false; }
bool bluetoothFeatureHandleHomeNavigationButtonEvent(ButtonEvent) { return false; }

#endif
