#pragma once

#include "../base/RZInputModule.h"

class Print;

enum Esp32SpiLinkBenchmarkStartResult : uint8_t {
  ESP32_SPI_LINK_BENCHMARK_STARTED = 0,
  ESP32_SPI_LINK_BENCHMARK_INVALID_SAMPLES,
  ESP32_SPI_LINK_BENCHMARK_ALREADY_RUNNING,
  ESP32_SPI_LINK_BENCHMARK_NOT_READY,
  ESP32_SPI_LINK_BENCHMARK_OUTPUT_INACTIVE,
  ESP32_SPI_LINK_BENCHMARK_OUTPUT_CONNECTED,
  ESP32_SPI_LINK_BENCHMARK_DIAGNOSTICS_UNAVAILABLE,
  ESP32_SPI_LINK_BENCHMARK_FIRMWARE_UPDATE_ACTIVE,
  ESP32_SPI_LINK_BENCHMARK_CONTROL_BUSY,
  ESP32_SPI_LINK_BENCHMARK_RADIO_BUSY,
};

enum Esp32SpiPs4SignerPollResult : uint8_t {
  ESP32_SPI_PS4_SIGNER_UNAVAILABLE = 0,
  ESP32_SPI_PS4_SIGNER_PENDING,
  ESP32_SPI_PS4_SIGNER_READY,
  ESP32_SPI_PS4_SIGNER_FAILED,
};

struct Esp32SpiRuntimeStatus {
  bool ready;
  bool seen;
  bool bluetooth_ready;
  bool pairing;
  bool scanning;
  bool bt_output_active;
  bool bt_output_connected;
  bool bt_output_status_valid;
  bool bt_output_ready;
  bool bt_output_advertising;
  bool bt_output_encrypted;
  bool bt_output_bonded;
  bool bt_output_notify_enabled;
  bool bt_output_diagnostics_valid;
  bool bt_output_radio_valid;
  uint8_t bt_output_radio_sample_sequence;
  uint8_t bt_output_radio_flags;
  uint8_t bt_output_rssi_status;
  uint8_t bt_output_channel_map_status;
  int8_t bt_output_rssi_dbm;
  uint8_t bt_output_channel_map[5];
  uint16_t bt_output_radio_query_duration_ms;
  uint32_t bt_output_radio_sample_age_ms;
  bool bt_output_params_valid;
  bool bt_output_notify_pending;
  bool bt_output_notify_submitting;
  bool bt_output_notify_in_flight;
  bool bt_output_backpressure_seen;
  uint8_t bt_output_last_disconnect_status;
  uint8_t bt_output_last_disconnect_reason;
  uint8_t bt_output_last_frame_sequence;
  uint8_t bt_output_last_queued_sequence;
  uint8_t bt_output_last_sent_sequence;
  uint16_t bt_output_initial_interval;
  uint16_t bt_output_initial_latency;
  uint16_t bt_output_initial_supervision_timeout;
  uint16_t bt_output_current_interval;
  uint16_t bt_output_current_latency;
  uint16_t bt_output_current_supervision_timeout;
  uint32_t bt_output_connection_count;
  uint32_t bt_output_disconnect_count;
  uint32_t bt_output_active_connection_ms;
  uint32_t bt_output_last_connection_ms;
  uint32_t bt_output_frame_updates;
  uint32_t bt_output_notify_attempts;
  uint32_t bt_output_notify_enqueued;
  uint32_t bt_output_notify_sent;
  uint32_t bt_output_notify_backpressure;
  uint32_t bt_output_notify_coalesced;
  uint32_t bt_output_last_frame_age_ms;
  uint32_t bt_output_last_sent_age_ms;
  uint32_t bt_output_pending_age_ms;
  uint32_t bt_output_hci_acl_submitted;
  uint32_t bt_output_hci_acl_completed;
  uint32_t bt_output_hci_completion_events;
  uint32_t bt_output_hci_acl_outstanding;
  uint32_t bt_output_hci_acl_max_outstanding;
  uint32_t bt_output_last_hci_completion_age_ms;
  uint8_t bt_output_hci_acl_capacity;
  uint8_t bt_output_notification_window_requested;
  uint8_t bt_output_notification_window_effective;
  uint8_t bt_output_notification_in_flight;
  bool portal_supported;
  bool rp_update_supported;
  bool portal_active;
  bool portal_update_active;
  bool portal_blocked;
  bool wifi_configured;
  bool wifi_connected;
  // The ESP32 is not looking for pads: Web Config or Wi-Fi setup has the radio.
  bool bt_input_suspended;
  bool portal_provisioning;
  bool touch_transport_safe;
  bool touch_layout_seen;
  bool touch_active;
  bool touch_rejected;
  bool touch_length_error;
  bool ds3_pairing_armed;
  uint8_t bt_output_rumble_left;
  uint8_t bt_output_rumble_right;
  uint8_t bt_output_peer_addr[6];
  uint8_t connected_mask;
  uint8_t player_count;
  uint8_t bond_count;
  uint8_t selected_bond_index;
  uint8_t selected_bond_addr[6];
  uint8_t portal_display_token[6];
  bool local_bd_addr_valid;
  uint8_t local_bd_addr[6];
  uint8_t sony_association_sequence;
  uint8_t sony_association_status;
  uint8_t sony_association_attempts;
  uint8_t bt_output_forget_token;
  uint8_t bt_output_forget_status;
  uint8_t bt_output_forget_attempts;
  uint8_t wifi_forget_token;
  uint8_t wifi_forget_status;
  uint8_t wifi_forget_attempts;
  bool persistence_snapshot_seen;
  uint8_t remote_persistence_operation;
  uint8_t remote_persistence_sequence;
  uint8_t controller_type[4];
  uint8_t joycon_side[4];  // ESP32_SPI_PAD_JOYCON_LEFT, _RIGHT or 0
  uint8_t battery_percent[4];
  uint8_t identity_addr[4][6];
  uint8_t protocol_version;
  uint32_t packet_age_ms;
  uint32_t valid_packets;
  uint32_t invalid_packets;
  // From the extended wire trailer of ESP32 images that send heartbeat
  // replies; false with earlier ESP32 images.
  bool esp32_rollback_notice;
  bool esp32_update_trial;
  bool esp32_link_proven;
  uint32_t esp32_hung_resets;
};

#ifdef ENABLE_INPUT_ESP32_SPI
class RZInputEsp32Spi : public RZInputModule {
  public:
    RZInputEsp32Spi();

    const char* getUsbId() override;
    void configureBcdDeviceVersion() override;
    const char* getDescription() override;
    void setup() override;
    void setup2() override;
    bool poll() override;
    void afterOutputFrameSent(bool polled, bool updated) override;
};

void esp32SpiRequestForgetBonds();
bool esp32SpiForgetAllBondsBlocking(uint32_t timeout_ms);
bool esp32SpiForgetAllBondsDurableBlocking(uint32_t timeout_ms);
void esp32SpiRequestForgetBond(uint8_t index);
void esp32SpiRequestReconnectBond(uint8_t index);
void esp32SpiSelectBond(uint8_t index);
#if defined(ADAPT_FEATURE_NATIVE_PS3_OUTPUT) && defined(ADAPT_CAP_MULTI_SOURCE_CONTROLLER_INPUT)
void esp32SpiRequestDisconnectPad(uint8_t source_slot, const uint8_t address[6]);
#endif
void esp32SpiSetLogicalPlayerForSource(uint8_t source_slot, uint8_t logical_player);
void esp32SpiSetBtOutputEnabled(bool enabled, uint8_t persona);
void esp32SpiSetBtOutputWindow(uint8_t packet_count);
void esp32SpiRequestForgetBtOutputBond();
bool esp32SpiForgetBtOutputBondBlocking(
    uint32_t timeout_ms, bool all_bonds = false);
void esp32SpiSetPortalEnabled(bool enabled);
void esp32SpiStartWifiSetup();
void esp32SpiRequestForgetWifi();
bool esp32SpiForgetWifiBlocking(uint32_t timeout_ms);
bool esp32SpiPortalRadioBusy(const Esp32SpiRuntimeStatus& status);
bool esp32SpiWifiSetupBusy(const Esp32SpiRuntimeStatus& status);
void esp32SpiSetBtOutputFrame(
    bool connected, uint32_t digital_buttons,
    int16_t lx, int16_t ly, int16_t rx, int16_t ry,
    uint8_t analog_l2, uint8_t analog_r2);
Esp32SpiRuntimeStatus esp32SpiRuntimeStatus();
void esp32SpiWriteStatus(Print& out);
Esp32SpiLinkBenchmarkStartResult esp32SpiStartLinkBenchmark(
    uint32_t sample_count);
bool esp32SpiStopLinkBenchmark();
void esp32SpiWriteLinkBenchmarkStatus(Print& out);
void esp32SpiFirmwareUpdateTask();
bool esp32SpiPs4SignerBegin(
    const uint8_t rsa_n[256], const uint8_t rsa_e[256],
    const uint8_t rsa_p[128], const uint8_t rsa_q[128],
    const uint8_t nonce[256]);
Esp32SpiPs4SignerPollResult esp32SpiPs4SignerPoll(
    uint8_t signature[256], uint32_t* duration_us = nullptr);
void esp32SpiPs4SignerCancel();
// An automatic ESP32 firmware rollback the user has not acknowledged yet.
bool esp32SpiEsp32RollbackNoticePending();
// Hides the notice here and tells the ESP32 to clear its durable record.
void esp32SpiAcknowledgeEsp32RollbackNotice();
#endif
