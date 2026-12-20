#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp32_spi_protocol.h"

struct ReflexBtEsp32Status {
  bool controller_started;
  bool vhci_send_available;
  bool command_pending;
  bool ready;
  bool pairing_enabled;
  bool ds3_pairing_armed;
  bool scanning;
  bool connected;
  bool input_suspended;
  bool input_suspend_transitioning;
  bool output_transitioning;
  bool reconnect_pending;
  uint8_t phase;
  uint8_t last_event_code;
  uint8_t last_status;
  uint16_t last_opcode;
  uint32_t sent_command_count;
  uint32_t event_count;
  uint32_t acl_count;
  uint32_t command_complete_count;
  uint32_t command_status_count;
  bool bd_addr_valid;
  uint8_t bd_addr[6];
  uint32_t scan_count;
  uint32_t candidate_count;
  uint32_t open_count;
  uint32_t close_count;
  uint32_t input_count;
  uint8_t last_report_id;
  uint16_t last_report_length;
  // ESP32_SPI_WIRE_TOUCH_* flags from the newest Sony input report. Reject
  // and length-error bits remain sticky until the Bluetooth host restarts.
  uint8_t touch_diagnostics;
  uint8_t active_addr[6];
};

void reflex_bt_esp32_init();
void reflex_bt_esp32_task();
void reflex_bt_esp32_set_pairing_enabled(bool enabled);
void reflex_bt_esp32_arm_ds3_pairing();
bool reflex_bt_esp32_pairing_enabled();
bool reflex_bt_esp32_set_input_suspended(bool suspended);
bool reflex_bt_esp32_set_idle_discovery_suspended(bool suspended);
bool reflex_bt_esp32_input_suspended();
void reflex_bt_esp32_forget_bonds();
#if defined(ADAPT_BLUERETRO_BRIDGE)
void reflex_bt_esp32_set_output_enabled(bool enabled);
void reflex_bt_esp32_set_output_persona(uint8_t persona);
void reflex_bt_esp32_set_output_window(uint8_t packet_count);
bool reflex_bt_esp32_forget_output_bond(uint8_t token, bool all_bonds);
bool reflex_bt_esp32_request_wifi_forget(
    uint8_t token, bool* execute);
bool reflex_bt_esp32_take_wifi_forget_execute(uint8_t* token);
void reflex_bt_esp32_complete_wifi_forget(uint8_t token, bool success);
bool reflex_bt_esp32_output_enabled();
bool reflex_bt_esp32_queue_sony_association(
    const Esp32SpiSonyAssociationPacket& association);
void reflex_bt_esp32_copy_persistence_result(
    Esp32SpiPersistenceResult& result);
void reflex_bt_esp32_mark_persistence_published(
    uint8_t operation, uint8_t sequence, uint8_t status);
void reflex_bt_esp32_set_output_frame(const Esp32SpiBtOutputFrame& frame);
void reflex_bt_esp32_copy_output_status(Esp32SpiBtOutputStatus& status);
void reflex_bt_esp32_copy_output_diagnostics(
    Esp32SpiBtOutputDiagnostics& diagnostics);
void reflex_bt_esp32_copy_output_radio_diagnostics(
    Esp32SpiBtOutputRadioDiagnostics& diagnostics);
#else
inline void reflex_bt_esp32_set_output_enabled(bool) {}
inline void reflex_bt_esp32_set_output_persona(uint8_t) {}
inline void reflex_bt_esp32_set_output_window(uint8_t) {}
inline bool reflex_bt_esp32_forget_output_bond(uint8_t, bool) { return false; }
inline bool reflex_bt_esp32_request_wifi_forget(
    uint8_t, bool* execute) {
  if (execute != nullptr) *execute = false;
  return false;
}
inline bool reflex_bt_esp32_take_wifi_forget_execute(uint8_t* token) {
  if (token != nullptr) *token = 0;
  return false;
}
inline void reflex_bt_esp32_complete_wifi_forget(uint8_t, bool) {}
inline bool reflex_bt_esp32_output_enabled() { return false; }
inline bool reflex_bt_esp32_queue_sony_association(
    const Esp32SpiSonyAssociationPacket&) { return false; }
inline void reflex_bt_esp32_copy_persistence_result(
    Esp32SpiPersistenceResult& result) {
  result = {};
}
inline void reflex_bt_esp32_mark_persistence_published(
    uint8_t, uint8_t, uint8_t) {}
inline void reflex_bt_esp32_set_output_frame(const Esp32SpiBtOutputFrame&) {}
inline void reflex_bt_esp32_copy_output_status(Esp32SpiBtOutputStatus& status) {
  status = {};
}
inline void reflex_bt_esp32_copy_output_diagnostics(
    Esp32SpiBtOutputDiagnostics& diagnostics) {
  diagnostics = {};
}
inline void reflex_bt_esp32_copy_output_radio_diagnostics(
    Esp32SpiBtOutputRadioDiagnostics& diagnostics) {
  diagnostics = {};
}
#endif
void reflex_bt_esp32_set_feedback(uint8_t source_slot,
                                  const Esp32SpiControlPacket& feedback);
uint8_t reflex_bt_esp32_bond_snapshot(uint8_t index, uint8_t addr[6]);
bool reflex_bt_esp32_forget_bond(uint8_t index);
bool reflex_bt_esp32_take_bond_snapshot_refresh();
bool reflex_bt_esp32_reconnect_bond(uint8_t index);
#if defined(ADAPT_BLUERETRO_BRIDGE)
void reflex_bt_esp32_set_sleep_minutes(uint8_t minutes);
void reflex_bt_esp32_disconnect_pad(uint8_t source_slot,
                                   const uint8_t address[6], uint16_t token);
#endif
ReflexBtEsp32Status reflex_bt_esp32_status();
void reflex_bt_esp32_copy_pads(Esp32SpiBridgePadPacket* pads,
                               uint8_t max_players);
