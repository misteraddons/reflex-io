#include "sdkconfig.h"

#include <inttypes.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>

#include "driver/gpio.h"
#include "driver/spi_slave.h"
#include "driver/uart.h"
#include "driver/uart_vfs.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_rom_sys.h"
#include "esp_rom_uart.h"
#include "esp_intr_alloc.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs_flash.h"

#include "esp32_spi_protocol.h"
#include "reflex_bt_hci_esp32.h"
#include "../../reflex/main/adapt_byte_rules.h"
#include "../../reflex/main/adapt_checksum.h"
#include "../../reflex/main/adapt_link_health.h"
#if defined(ADAPT_BLUERETRO_BRIDGE)
#include "../../reflex/main/adapt_ps4_signer.h"
#include "../../blueretro/main/adapt/reflex_bt_output.h"
#endif

#ifndef ADAPT_ESP32_PORTAL
#define ADAPT_ESP32_PORTAL 0
#endif

#if ADAPT_ESP32_PORTAL
#include "../../../../../core/modern2usb_update_policy.h"
#include "../../reflex/main/adapt_portal.h"
#include "adapt_portal_policy.h"
#endif

#ifndef ADAPT_ESP32_RP2040_UPDATE
#define ADAPT_ESP32_RP2040_UPDATE 0
#endif

#if ADAPT_ESP32_RP2040_UPDATE
#include "../../reflex/main/adapt_rp2040_update.h"
#include "../../reflex/main/adapt_rp2040_swd.h"
#endif

#ifndef ADAPT_ESP32_SELF_UPDATE
#define ADAPT_ESP32_SELF_UPDATE 0
#endif

#if ADAPT_ESP32_SELF_UPDATE
#include "../../reflex/main/adapt_esp32_update.h"
#endif

#ifndef ADAPT_ESP32_SPI_HOST
#define ADAPT_ESP32_SPI_HOST SPI2_HOST
#endif

#ifndef ADAPT_ESP32_SPI_MISO
#define ADAPT_ESP32_SPI_MISO 19
#endif
#ifndef ADAPT_ESP32_SPI_MOSI
#define ADAPT_ESP32_SPI_MOSI 23
#endif
#ifndef ADAPT_ESP32_SPI_SCK
#define ADAPT_ESP32_SPI_SCK 18
#endif
#ifndef ADAPT_ESP32_SPI_CS
#define ADAPT_ESP32_SPI_CS 5
#endif
#ifndef ADAPT_ESP32_SPI_READY
#define ADAPT_ESP32_SPI_READY 4
#endif
#ifndef ADAPT_ESP32_SPI_READY_ACTIVE_LOW
#define ADAPT_ESP32_SPI_READY_ACTIVE_LOW 0
#endif
#ifndef ADAPT_ESP32_PAIR_BUTTON
#define ADAPT_ESP32_PAIR_BUTTON 25
#endif
#ifndef ADAPT_ESP32_STATUS_LED
#define ADAPT_ESP32_STATUS_LED 2
#endif
#ifndef ADAPT_ESP32_RP2040_RUN
#define ADAPT_ESP32_RP2040_RUN -1
#endif
#ifndef ADAPT_ESP32_RP2040_BOOTSEL
#define ADAPT_ESP32_RP2040_BOOTSEL -1
#endif

namespace {

constexpr const char* kTag = "adapt_bridge";
constexpr uint32_t kSpiReadyInactiveDwellUs = 50u;
constexpr uint32_t kRp2040ControlReleaseDwellUs = 1000u;
#if defined(ADAPT_BLUERETRO_BRIDGE)
constexpr UBaseType_t kSpiTaskPriority = 24u;
// The Bluetooth Controller runs at priority 23 and BlueRetro TX at 11. Yield
// to the Controller while output owns HCI, but keep the 1 kHz SPI feed above
// TX so neither side can starve the other.
constexpr UBaseType_t kSpiBtOutputTaskPriority = 22u;
// Packet snapshots are cache maintenance, not transport-critical work. Keep
// them below HTTPD and BlueRetro's host task (both priority 5) so a continuous
// 1 kHz RP2040 clock cannot starve Wi-Fi or controller processing.
constexpr UBaseType_t kSpiWorkerTaskPriority = 4u;
constexpr BaseType_t kSpiTaskCore = 0;
#else
constexpr UBaseType_t kSpiTaskPriority = 5u;
constexpr UBaseType_t kSpiWorkerTaskPriority = 4u;
constexpr BaseType_t kSpiTaskCore = 1;
#endif
static_assert(kSpiTaskPriority < configMAX_PRIORITIES,
              "SPI task priority must fit the FreeRTOS configuration");
static_assert(kSpiWorkerTaskPriority < kSpiTaskPriority,
              "SPI worker must remain below the DMA re-arm task");
#if defined(ADAPT_BLUERETRO_BRIDGE)
static_assert(kSpiWorkerTaskPriority < kSpiBtOutputTaskPriority,
              "Bluetooth-output SPI priority must remain above its worker");
#endif

TaskHandle_t spiSlaveTaskHandle = nullptr;



constexpr uint8_t kConfigHome = 1u << 0;
constexpr uint8_t kConfigSelect = 1u << 1;
constexpr uint8_t kConfigStart = 1u << 2;

constexpr uint8_t kFlagPairingEnabled = 1u << 0;
constexpr uint8_t kFlagAnyController = 1u << 1;
constexpr uint8_t kFlagBtHostReady = 1u << 2;
constexpr uint8_t kFlagScanning = 1u << 3;
constexpr uint32_t kPortalBluetoothSuspendTimeoutMs = 5000u;
constexpr uint32_t kSpiPeerHealthMaxAgeMs = 1000u;
#if defined(ADAPT_BLUERETRO_BRIDGE)
constexpr bool kPortalCanSuspendBluetoothInput = true;
#else
constexpr bool kPortalCanSuspendBluetoothInput = false;
#endif

constexpr int kPairButtonPin = ADAPT_ESP32_PAIR_BUTTON;
constexpr int kStatusLedPin = ADAPT_ESP32_STATUS_LED;

portMUX_TYPE packetMux = portMUX_INITIALIZER_UNLOCKED;
portMUX_TYPE bondSnapshotMux = portMUX_INITIALIZER_UNLOCKED;
Esp32SpiBridgePacket latestPacket = {};
uint8_t latestTouchWireFlags = 0;
uint8_t lastPublishedBytes[sizeof(Esp32SpiBridgePacket) - sizeof(uint16_t)] = {};
DMA_ATTR uint8_t spiTxBuffer[ESP32_SPI_BRIDGE_WIRE_SIZE] = {};
DMA_ATTR uint8_t spiRxBuffer[ESP32_SPI_BRIDGE_WIRE_SIZE] = {};
TaskHandle_t spiWorkerTaskHandle = nullptr;

Esp32SpiBridgePadPacket bridgePads[ESP32_SPI_BRIDGE_MAX_PLAYERS] = {};
uint8_t playerLimit = ESP32_SPI_BRIDGE_MAX_PLAYERS;
uint8_t selectedBondIndex = 0;
uint8_t selectedBondCount = 0;
uint8_t selectedBondAddr[6] = {};
uint32_t lastBondRefreshMs = 0;
bool bondSnapshotDirty = true;
volatile bool spiReady = false;
volatile uint32_t lastSpiTransactionAtMs = 0;
// Round-trip link proof from RP2040 heartbeats; written by the SPI task.
portMUX_TYPE linkHealthMux = portMUX_INITIALIZER_UNLOCKED;
adapt_link::State linkHealth = {};
// Set by the SPI task, served by the main loop (NVS writes block).
volatile bool firmwareNoticeAckRequested = false;

uint32_t tickNowMs() {
  return xTaskGetTickCount() * portTICK_PERIOD_MS;
}

#if ADAPT_ESP32_PORTAL
portMUX_TYPE portalMux = portMUX_INITIALIZER_UNLOCKED;
SemaphoreHandle_t portalRpcMutex = nullptr;
Esp32SpiPortalRequest portalRequest = {};
Esp32SpiPortalResponse receivedPortalResponse = {};
uint8_t portalSequence = 0;
bool portalRequestPending = false;
bool portalResponseReady = false;
volatile int8_t requestedPortalState = -1;
volatile uint8_t requestedWifiForgetToken = 0;
int8_t pendingPortalStartState = -1;
uint32_t portalSuspendStartedMs = 0;
bool portalLanIdleSuspendOwned = false;
bool portalStartBlocked = false;
bool portalBlockedByRadio = false;
bool portalBlockedByController = false;
char pendingWifiSsid[33] = {};
char pendingWifiPassword[65] = {};
bool pendingWifiCredentials = false;
uint32_t pendingWifiCredentialsStartedMs = 0;
#endif

#if ADAPT_ESP32_PORTAL && ADAPT_ESP32_RP2040_UPDATE
// The last ESP32 start was a power-on reset (the unit was plugged in); see
// the recovery rules in adapt_portal_policy.h.
bool espPowerOnBoot = false;
constexpr uint32_t kRecoveryStartRetryMs = 30000u;
bool recoveryStartAttempted = false;
uint32_t lastRecoveryStartAttemptMs = 0;
#endif

void requestBondSnapshot(uint8_t bondIndex) {
  portENTER_CRITICAL(&bondSnapshotMux);
  selectedBondIndex = bondIndex;
  bondSnapshotDirty = true;
  portEXIT_CRITICAL(&bondSnapshotMux);
}

void refreshBondSnapshot(bool force) {
  const uint32_t nowMs = xTaskGetTickCount() * portTICK_PERIOD_MS;
  uint8_t requestedIndex = 0;
  bool dirty = false;
  portENTER_CRITICAL(&bondSnapshotMux);
  dirty = bondSnapshotDirty;
  if (!force && !dirty &&
      (uint32_t)(nowMs - lastBondRefreshMs) < 1000u) {
    portEXIT_CRITICAL(&bondSnapshotMux);
    return;
  }
  bondSnapshotDirty = false;
  requestedIndex = selectedBondIndex;
  portEXIT_CRITICAL(&bondSnapshotMux);

  uint8_t refreshedAddr[6] = {};
  uint8_t refreshedIndex = requestedIndex;
  uint8_t refreshedCount = reflex_bt_esp32_bond_snapshot(
      refreshedIndex, refreshedAddr);
  if (refreshedCount == 0) {
    refreshedIndex = 0;
    memset(refreshedAddr, 0, sizeof(refreshedAddr));
  } else if (refreshedIndex >= refreshedCount) {
    refreshedIndex = 0;
    refreshedCount = reflex_bt_esp32_bond_snapshot(
        refreshedIndex, refreshedAddr);
  }

  portENTER_CRITICAL(&bondSnapshotMux);
  if (selectedBondIndex == requestedIndex) {
    selectedBondIndex = refreshedIndex;
    selectedBondCount = refreshedCount;
    memcpy(selectedBondAddr, refreshedAddr, sizeof(selectedBondAddr));
  } else {
    bondSnapshotDirty = true;
  }
  portEXIT_CRITICAL(&bondSnapshotMux);
  lastBondRefreshMs = nowMs;
}

bool pairButtonPresent() {
  return kPairButtonPin >= 0;
}

bool statusLedPresent() {
  return kStatusLedPin >= 0;
}

uint64_t gpioPinMask(int pin) {
  return pin < 0 ? 0 : (1ULL << static_cast<unsigned>(pin));
}

int readyAssertedLevel() {
#if ADAPT_ESP32_SPI_READY_ACTIVE_LOW
  return 0;
#else
  return 1;
#endif
}

int readyIdleLevel() {
#if ADAPT_ESP32_SPI_READY_ACTIVE_LOW
  return 1;
#else
  return 0;
#endif
}

void IRAM_ATTR setSpiReadyLine(bool asserted) {
  gpio_set_level(static_cast<gpio_num_t>(ADAPT_ESP32_SPI_READY),
                 asserted ? readyAssertedLevel() : readyIdleLevel());
}

void IRAM_ATTR spiPostSetup(spi_slave_transaction_t*) {
  // The ESP-IDF callback runs only after the SPI registers and DMA buffers
  // are loaded, so READY can never lead the actual slave transaction.
  spiReady = true;
  setSpiReadyLine(true);
}

void IRAM_ATTR spiPostTransaction(spi_slave_transaction_t*) {
  // Drop READY in the completion ISR. The RP2040 requires this inactive phase
  // before it will start another transaction.
  setSpiReadyLine(false);
  spiReady = false;
}

void setStatusLed(bool on) {
  if (!statusLedPresent()) {
    return;
  }
  gpio_set_level(static_cast<gpio_num_t>(kStatusLedPin), on ? 1 : 0);
}

uint16_t crc16CcittFalse(const uint8_t* data, size_t length) {
  return adapt_checksum::crc16CcittFalse(data, length);
}

bool validateControlPacket(const Esp32SpiControlPacket& packet) {
  if (packet.magic != ESP32_SPI_CONTROL_MAGIC ||
      packet.version != ESP32_SPI_BRIDGE_VERSION) {
    return false;
  }
  const uint16_t actualCrc =
      crc16CcittFalse(reinterpret_cast<const uint8_t*>(&packet),
                      sizeof(packet) - sizeof(packet.crc16));
  return actualCrc == packet.crc16;
}

bool validateBtOutputFrame(const Esp32SpiBtOutputFrame& frame) {
  if (frame.magic != ESP32_SPI_BT_OUTPUT_FRAME_MAGIC ||
      frame.version != ESP32_SPI_BRIDGE_VERSION) {
    return false;
  }
  const uint16_t actualCrc =
      crc16CcittFalse(reinterpret_cast<const uint8_t*>(&frame),
                      sizeof(frame) - sizeof(frame.crc16));
  return actualCrc == frame.crc16;
}

bool validateSonyAssociationPacket(
    const Esp32SpiSonyAssociationPacket& association) {
  if (association.magic != ESP32_SPI_SONY_ASSOCIATION_MAGIC ||
      association.version != ESP32_SPI_BRIDGE_VERSION ||
      association.sequence == 0 ||
      association.console <= ESP32_SPI_SONY_ASSOCIATION_NONE ||
      association.console >= ESP32_SPI_SONY_ASSOCIATION_COUNT ||
      (association.flags &
       ~ESP32_SPI_SONY_ASSOCIATION_HAS_LINK_KEY) != 0) {
    return false;
  }
  if (!adapt_bytes::usable(association.host_address,
                           sizeof(association.host_address))) {
    return false;
  }
  const bool hasLinkKey =
      (association.flags & ESP32_SPI_SONY_ASSOCIATION_HAS_LINK_KEY) != 0;
  if (association.console == ESP32_SPI_SONY_ASSOCIATION_PS3) {
    if (hasLinkKey || !adapt_bytes::zero(association.link_key,
                                         sizeof(association.link_key))) {
      return false;
    }
  } else if (!hasLinkKey ||
             !adapt_bytes::usable(association.link_key,
                                  sizeof(association.link_key))) {
    return false;
  }

  const uint16_t actualCrc = crc16CcittFalse(
      reinterpret_cast<const uint8_t*>(&association),
      sizeof(association) - sizeof(association.crc16));
  return actualCrc == association.crc16;
}

void applyControlPacket(const Esp32SpiControlPacket& packet) {
  if (!validateControlPacket(packet)) {
    return;
  }

  switch (packet.command) {
    case ESP32_SPI_CONTROL_SET_PAIRING:
      reflex_bt_esp32_set_pairing_enabled(packet.value != 0);
      break;
    case ESP32_SPI_CONTROL_FORGET_BONDS:
      reflex_bt_esp32_forget_bonds();
      break;
    case ESP32_SPI_CONTROL_SET_PLAYER_LIMIT:
      if (packet.value >= 1 && packet.value <= ESP32_SPI_BRIDGE_MAX_PLAYERS) {
        portENTER_CRITICAL(&bondSnapshotMux);
        playerLimit = packet.value;
        portEXIT_CRITICAL(&bondSnapshotMux);
      }
      break;
    case ESP32_SPI_CONTROL_SET_FEEDBACK:
      if (packet.value < ESP32_SPI_BRIDGE_MAX_PLAYERS) {
        reflex_bt_esp32_set_feedback(packet.value, packet);
      }
      break;
    case ESP32_SPI_CONTROL_SELECT_BOND:
      requestBondSnapshot(packet.value < ESP32_SPI_BRIDGE_MAX_BONDS
                              ? packet.value : 0);
      break;
    case ESP32_SPI_CONTROL_FORGET_BOND:
      (void)reflex_bt_esp32_forget_bond(packet.value);
      break;
    case ESP32_SPI_CONTROL_RECONNECT_BOND:
      reflex_bt_esp32_reconnect_bond(packet.value);
      requestBondSnapshot(packet.value);
      break;
#if defined(ADAPT_BLUERETRO_BRIDGE)
    case ESP32_SPI_CONTROL_DISCONNECT_PAD:
      reflex_bt_esp32_disconnect_pad(packet.value,
          esp32SpiDisconnectPadAddress(packet),
          esp32SpiDisconnectPadToken(packet));
      break;
#endif
    case ESP32_SPI_CONTROL_ARM_DS3_PAIRING:
      reflex_bt_esp32_arm_ds3_pairing();
      break;
    case ESP32_SPI_CONTROL_SET_BT_OUTPUT:
      reflex_bt_esp32_set_output_persona(
          (packet.value & ESP32_SPI_BT_OUTPUT_CONTROL_PERSONA_MASK) >>
          ESP32_SPI_BT_OUTPUT_CONTROL_PERSONA_SHIFT);
      reflex_bt_esp32_set_output_enabled(
          (packet.value & ESP32_SPI_BT_OUTPUT_CONTROL_ENABLED) != 0);
      break;
    case ESP32_SPI_CONTROL_FORGET_BT_OUTPUT_BOND:
      (void)reflex_bt_esp32_forget_output_bond(
          packet.reserved,
          (packet.value & ESP32_SPI_BT_OUTPUT_FORGET_ALL_BONDS) != 0);
      break;
    case ESP32_SPI_CONTROL_SET_BT_OUTPUT_WINDOW:
      reflex_bt_esp32_set_output_window(packet.value);
      break;
    case ESP32_SPI_CONTROL_ACK_FIRMWARE_NOTICE:
      firmwareNoticeAckRequested = true;
      break;

#if ADAPT_ESP32_PORTAL
    case ESP32_SPI_CONTROL_SET_PORTAL:
      requestedPortalState = packet.value ? 1 : 0;
      break;
    case ESP32_SPI_CONTROL_START_WIFI_SETUP:
      requestedPortalState = 2;
      break;
    case ESP32_SPI_CONTROL_FORGET_WIFI:
      if (packet.reserved == 0) {
        // Legacy bridge firmware issued an unacknowledged token-zero erase.
        requestedWifiForgetToken = 0;
        requestedPortalState = 3;
      } else {
        bool execute = false;
        (void)reflex_bt_esp32_request_wifi_forget(
            packet.reserved, &execute);
      }
      break;
#endif
    case ESP32_SPI_CONTROL_NONE:
#if defined(ADAPT_BLUERETRO_BRIDGE)
      {
        uint8_t minutes;
        if (esp32SpiHeartbeatSleepMinutes(packet, minutes)) {
          reflex_bt_esp32_set_sleep_minutes(minutes);
        } else if (esp32SpiControlIsHeartbeat(packet) && packet.rumble_left == 0) {
          // A legacy RP2040 can reboot into service while this ESP32 stays up.
          reflex_bt_esp32_set_sleep_minutes(0);
        }
      }
#endif
      break;
    default:
      break;
  }
}

#if ADAPT_ESP32_PORTAL
bool validatePortalResponse(const Esp32SpiPortalResponse& response) {
  if (response.magic != ESP32_SPI_PORTAL_RESPONSE_MAGIC ||
      response.version != ESP32_SPI_BRIDGE_VERSION ||
      response.length > ESP32_SPI_PORTAL_REPORT_SIZE) {
    return false;
  }
  const uint16_t actualCrc =
      crc16CcittFalse(reinterpret_cast<const uint8_t*>(&response),
                      sizeof(response) - sizeof(response.crc16));
  return actualCrc == response.crc16;
}

void applySpiRxPortalResponse() {
  Esp32SpiPortalResponse response = {};
  memcpy(&response, spiRxBuffer + ESP32_SPI_PORTAL_RESPONSE_OFFSET,
         sizeof(response));
  if (!validatePortalResponse(response)) {
    return;
  }

  portENTER_CRITICAL(&portalMux);
  if (portalRequestPending &&
      response.sequence == portalRequest.sequence) {
    receivedPortalResponse = response;
    portalResponseReady = true;
  }
  portEXIT_CRITICAL(&portalMux);
}
#endif

void applySpiRxControl() {
  Esp32SpiControlPacket control = {};
  memcpy(&control, spiRxBuffer, sizeof(control));
  const bool controlValid = validateControlPacket(control);
  const uint32_t observedAtMs = tickNowMs();
  portENTER_CRITICAL(&linkHealthMux);
  adapt_link::observe(linkHealth, control, controlValid, observedAtMs);
  portEXIT_CRITICAL(&linkHealthMux);
#if ADAPT_ESP32_RP2040_UPDATE
  Esp32SpiRpUpdateRequest updateRequest = {};
  memcpy(&updateRequest, spiRxBuffer, sizeof(updateRequest));
  if (updateRequest.magic == ESP32_SPI_RP_UPDATE_REQUEST_MAGIC) {
#if defined(ADAPT_BLUERETRO_BRIDGE)
    adaptPs4SignerHandleNonSignerPacket();
#endif
    adaptRp2040UpdateHandleSpiRequest(updateRequest);
    return;
  }
#endif
#if defined(ADAPT_BLUERETRO_BRIDGE)
  Esp32SpiPs4SignRequest signRequest = {};
  memcpy(&signRequest, spiRxBuffer, sizeof(signRequest));
  if (signRequest.magic == ESP32_SPI_PS4_SIGN_REQUEST_MAGIC) {
    (void)adaptPs4SignerHandleRequest(signRequest);
    return;
  }
  if (adapt_link::signerHoldRequested(control, controlValid)) {
    adaptPs4SignerHandleHeldPacket();
  } else {
    adaptPs4SignerHandleNonSignerPacket();
  }
#endif

  applyControlPacket(control);
#if ADAPT_ESP32_PORTAL
  applySpiRxPortalResponse();
#endif
  Esp32SpiBtOutputFrame frame = {};
  memcpy(&frame, spiRxBuffer + ESP32_SPI_BT_OUTPUT_FRAME_OFFSET,
         sizeof(frame));
  if (validateBtOutputFrame(frame) &&
      reflex_bt_esp32_output_enabled()) {
    reflex_bt_esp32_set_output_frame(frame);
  }
  Esp32SpiSonyAssociationPacket association = {};
  memcpy(&association,
         spiRxBuffer + ESP32_SPI_SONY_ASSOCIATION_OFFSET,
         sizeof(association));
  if (validateSonyAssociationPacket(association)) {
    (void)reflex_bt_esp32_queue_sony_association(association);
  }
}

void rebuildPacket() {
  Esp32SpiBridgePacket packet = {};
  packet.magic = ESP32_SPI_BRIDGE_MAGIC;
  packet.version = ESP32_SPI_BRIDGE_VERSION;
  if (reflex_bt_esp32_take_bond_snapshot_refresh()) {
    requestBondSnapshot(0);
  }
  refreshBondSnapshot(false);
  uint8_t playerLimitSnapshot = 0;
  portENTER_CRITICAL(&bondSnapshotMux);
  playerLimitSnapshot = playerLimit;
  packet.bond_count = selectedBondCount;
  packet.selected_bond_index =
      selectedBondIndex & ESP32_SPI_SELECTED_BOND_INDEX_MASK;
  memcpy(packet.selected_bond_addr, selectedBondAddr,
         sizeof(packet.selected_bond_addr));
  portEXIT_CRITICAL(&bondSnapshotMux);
  packet.player_count = playerLimitSnapshot;
#if ADAPT_ESP32_RP2040_UPDATE
  if (adaptRp2040UpdateAvailable()) {
    packet.selected_bond_index |=
        ESP32_SPI_SELECTED_BOND_RP_UPDATE_SUPPORTED;
  }
#endif

#if ADAPT_ESP32_PORTAL
  packet.selected_bond_index |=
      ESP32_SPI_SELECTED_BOND_PORTAL_SUPPORTED;
  const AdaptPortalStatus portal = adaptPortalStatus();
  bool portalUpdateMaintenance = false;
#if ADAPT_ESP32_RP2040_UPDATE
  portalUpdateMaintenance |= adaptRp2040UpdateMaintenanceActive();
#endif
#if ADAPT_ESP32_SELF_UPDATE
  portalUpdateMaintenance |= adaptEsp32UpdateMaintenanceActive();
#endif
  if (portal.wifi_configured &&
      (!portal.active || !portal.provisioning)) {
    packet.selected_bond_index |=
        ESP32_SPI_SELECTED_BOND_WIFI_CONFIGURED;
  }
  if (portal.active) {
    packet.selected_bond_index |=
        ESP32_SPI_SELECTED_BOND_PORTAL_ACTIVE;
    if (portalUpdateMaintenance) {
      packet.flags |= ESP32_SPI_BRIDGE_FLAG_PORTAL_UPDATE_ACTIVE;
    }
    memcpy(packet.selected_bond_addr, portal.display_token,
           sizeof(packet.selected_bond_addr));
  } else if (portalStartBlocked) {
    packet.selected_bond_index |=
        ESP32_SPI_SELECTED_BOND_PORTAL_BLOCKED;
  }
#endif

  // Take one coherent snapshot of the HID-host state before publishing it to
  // the RP2040. The Bluetooth callback owns the live controller packets.
  reflex_bt_esp32_copy_pads(bridgePads, ESP32_SPI_BRIDGE_MAX_PLAYERS);

  const ReflexBtEsp32Status bt = reflex_bt_esp32_status();
  if (bt.pairing_enabled) {
    packet.flags |= kFlagPairingEnabled;
  }
  if (bt.ready) {
    packet.flags |= kFlagBtHostReady;
  }
  if (bt.scanning) {
    packet.flags |= kFlagScanning;
  }
  if (bt.ds3_pairing_armed &&
      (packet.selected_bond_index &
       ESP32_SPI_SELECTED_BOND_PORTAL_ACTIVE) == 0) {
    packet.flags |= ESP32_SPI_BRIDGE_FLAG_DS3_PAIRING_ARMED;
  }

  if (reflex_bt_esp32_output_enabled()) {
    packet.flags |= ESP32_SPI_BRIDGE_FLAG_BT_OUTPUT_ACTIVE;
    Esp32SpiBtOutputStatus outputStatus{};
    // RBOS and RBOD are independently locked/CRC-protected snapshots. Their
    // sequence fields correlate lifecycle state only; counters may advance
    // between these two copies and must be treated as advisory telemetry.
    reflex_bt_esp32_copy_output_status(outputStatus);
    Esp32SpiBtOutputDiagnostics outputDiagnostics{};
    reflex_bt_esp32_copy_output_diagnostics(outputDiagnostics);
    Esp32SpiBtOutputRadioDiagnostics outputRadioDiagnostics{};
    reflex_bt_esp32_copy_output_radio_diagnostics(outputRadioDiagnostics);
    if (outputStatus.peer_addr[0] || outputStatus.peer_addr[1] ||
        outputStatus.peer_addr[2] || outputStatus.peer_addr[3] ||
        outputStatus.peer_addr[4] || outputStatus.peer_addr[5]) {
      packet.flags |= ESP32_SPI_BRIDGE_FLAG_BT_OUTPUT_CONNECTED;
    }
    outputStatus.crc16 = crc16CcittFalse(
        reinterpret_cast<const uint8_t*>(&outputStatus),
        sizeof(outputStatus) - sizeof(outputStatus.crc16));
    outputDiagnostics.crc16 = crc16CcittFalse(
        reinterpret_cast<const uint8_t*>(&outputDiagnostics),
        sizeof(outputDiagnostics) - sizeof(outputDiagnostics.crc16));
    memset(packet.pads, 0, sizeof(packet.pads));
    memcpy(packet.pads, &outputStatus, sizeof(outputStatus));
    memcpy(reinterpret_cast<uint8_t*>(packet.pads) +
               ESP32_SPI_BT_OUTPUT_DIAGNOSTICS_OFFSET,
           &outputDiagnostics, sizeof(outputDiagnostics));
    memcpy(reinterpret_cast<uint8_t*>(packet.pads) +
               ESP32_SPI_BT_OUTPUT_RADIO_OFFSET,
           &outputRadioDiagnostics, sizeof(outputRadioDiagnostics));
    packet.player_count = 0;
  } else {
    bool anyController = false;
    for (uint8_t i = 0; i < ESP32_SPI_BRIDGE_MAX_PLAYERS; ++i) {
      packet.pads[i] = bridgePads[i];
      if (i >= playerLimitSnapshot) {
        memset(&packet.pads[i], 0, sizeof(packet.pads[i]));
      }
      anyController |= packet.pads[i].connected != 0;
    }
    if (bt.bd_addr_valid) {
      // The bridge packet is fixed at 122 bytes. Publish the six-byte local
      // Classic-Bluetooth address through the otherwise unused per-pad
      // reserved bytes so the RP2040 can program a wired DualShock 3 for
      // first pairing.
      for (uint8_t i = 0; i < 3; ++i) {
        packet.pads[i].reserved2[0] = bt.bd_addr[i * 2];
        packet.pads[i].reserved2[1] = bt.bd_addr[i * 2 + 1];
      }
    }
    Esp32SpiPersistenceResult persistence = {};
    reflex_bt_esp32_copy_persistence_result(persistence);
    packet.pads[3].reserved2[0] = persistence.sequence;
    packet.pads[3].reserved2[1] = persistence.operation_status;
    if (anyController) {
      packet.flags |= kFlagAnyController;
    }
  }

#if ADAPT_ESP32_RP2040_UPDATE
  Esp32SpiRpUpdateResponse updateResponse = {};
  const bool updateResponseActive =
      adaptRp2040UpdateBuildSpiResponse(updateResponse);
  if (updateResponseActive) {
    packet.player_count = 0;
    memset(packet.pads, 0, sizeof(packet.pads));
    memcpy(packet.pads, &updateResponse, sizeof(updateResponse));
  }
#endif

#if ADAPT_ESP32_PORTAL
  portENTER_CRITICAL(&portalMux);
  if (portalRequestPending
#if ADAPT_ESP32_RP2040_UPDATE
      && !updateResponseActive
#endif
  ) {
    packet.flags |= ESP32_SPI_BRIDGE_FLAG_PORTAL_REQUEST;
    memset(packet.pads, 0, sizeof(packet.pads));
    memcpy(packet.pads, &portalRequest, sizeof(portalRequest));
    // The 75-byte portal request leaves pad[3].reserved2 outside its payload.
    // Restore the tokenized persistence result there so a portal-origin
    // Factory Reset can observe its terminal acknowledgement without
    // deadlocking the request that invoked it.
    Esp32SpiPersistenceResult persistence = {};
    reflex_bt_esp32_copy_persistence_result(persistence);
    packet.pads[3].reserved2[0] = persistence.sequence;
    packet.pads[3].reserved2[1] = persistence.operation_status;
  }
  portEXIT_CRITICAL(&portalMux);
#endif

  packet.sequence = latestPacket.sequence;
  if (memcmp(lastPublishedBytes, &packet, sizeof(lastPublishedBytes)) != 0) {
    packet.sequence = latestPacket.sequence + 1;
    memcpy(lastPublishedBytes, &packet, sizeof(lastPublishedBytes));
  }

  packet.crc16 = crc16CcittFalse(
      reinterpret_cast<const uint8_t*>(&packet),
      sizeof(packet) - sizeof(packet.crc16));

#if defined(ADAPT_BLUERETRO_BRIDGE) && ADAPT_ESP32_PORTAL
  // adaptPortalStatus() takes the portal's state mutex and may wait for it.
  // Waiting inside the critical section below corrupts the mutex's wait list,
  // and the interrupt watchdog resets the ESP32. That happened during portal
  // uploads while the HTTP task held the mutex (2026-11-13), so read it first.
  const AdaptPortalStatus portalStatus = adaptPortalStatus();
#endif
  portENTER_CRITICAL(&packetMux);
  latestPacket = packet;
#if defined(ADAPT_BLUERETRO_BRIDGE)
  uint8_t wireStatusFlags = static_cast<uint8_t>(
      ESP32_SPI_WIRE_CAP_TOUCH_SANITIZED | bt.touch_diagnostics);
  wireStatusFlags |= ESP32_SPI_WIRE_CAP_DURABLE_PERSISTENCE;
#if ADAPT_ESP32_PORTAL
  if (portalStatus.wifi_configured && portalStatus.station_connected) {
    wireStatusFlags |= ESP32_SPI_WIRE_WIFI_CONNECTED;
  }
#endif
  if (bt.input_suspended) {
    wireStatusFlags |= ESP32_SPI_WIRE_BT_INPUT_SUSPENDED;
  }
  latestTouchWireFlags = wireStatusFlags;
#else
  latestTouchWireFlags = 0;
#endif
  portEXIT_CRITICAL(&packetMux);
}

#if ADAPT_ESP32_PORTAL
bool portalRpcExchange(
    AdaptPortalRpcOperation operation,
    uint8_t reportId,
    const uint8_t* request,
    size_t requestLength,
    uint8_t* response,
    size_t* responseLength,
    uint32_t timeoutMs) {
  if (requestLength > ESP32_SPI_PORTAL_REPORT_SIZE ||
      responseLength == nullptr || portalRpcMutex == nullptr) {
    return false;
  }
  if (xSemaphoreTake(portalRpcMutex, pdMS_TO_TICKS(timeoutMs)) != pdTRUE) {
    return false;
  }

  Esp32SpiPortalRequest next = {};
  next.magic = ESP32_SPI_PORTAL_REQUEST_MAGIC;
  next.version = ESP32_SPI_BRIDGE_VERSION;
  next.sequence = ++portalSequence;
  if (next.sequence == 0) {
    next.sequence = ++portalSequence;
  }
  next.operation =
      operation == ADAPT_PORTAL_RPC_SET_REPORT
          ? ESP32_SPI_PORTAL_SET_REPORT
          : ESP32_SPI_PORTAL_GET_REPORT;
  next.report_id = reportId;
  next.length = static_cast<uint8_t>(requestLength);
  if (request != nullptr && requestLength != 0) {
    memcpy(next.data, request, requestLength);
  }
  next.crc16 = crc16CcittFalse(
      reinterpret_cast<const uint8_t*>(&next),
      sizeof(next) - sizeof(next.crc16));

  portENTER_CRITICAL(&portalMux);
  portalRequest = next;
  receivedPortalResponse = {};
  portalResponseReady = false;
  portalRequestPending = true;
  portEXIT_CRITICAL(&portalMux);

  const TickType_t started = xTaskGetTickCount();
  TickType_t timeoutTicks = pdMS_TO_TICKS(timeoutMs);
  if (timeoutTicks == 0) {
    timeoutTicks = 1;
  }
  bool ready = false;
  Esp32SpiPortalResponse completed = {};
  while ((xTaskGetTickCount() - started) < timeoutTicks) {
    portENTER_CRITICAL(&portalMux);
    ready = portalResponseReady;
    if (ready) {
      completed = receivedPortalResponse;
    }
    portEXIT_CRITICAL(&portalMux);
    if (ready) {
      break;
    }
    vTaskDelay(1);
  }

  portENTER_CRITICAL(&portalMux);
  portalRequestPending = false;
  portalResponseReady = false;
  portEXIT_CRITICAL(&portalMux);

  const bool success =
      ready && completed.status == ESP32_SPI_PORTAL_STATUS_OK;
  if (success && response != nullptr) {
    const size_t capacity = *responseLength;
    const size_t length =
        completed.length < capacity ? completed.length : capacity;
    memcpy(response, completed.data, length);
    *responseLength = length;
  } else if (success) {
    *responseLength = 0;
  }
  xSemaphoreGive(portalRpcMutex);
  return success;
}

void servicePortalState() {
  Esp32SpiBridgePadPacket currentPads[ESP32_SPI_BRIDGE_MAX_PLAYERS] = {};
  reflex_bt_esp32_copy_pads(
      currentPads, ESP32_SPI_BRIDGE_MAX_PLAYERS);
  bool anyController = false;
  for (const Esp32SpiBridgePadPacket& pad : currentPads) {
    anyController |= pad.connected != 0;
  }
  const ReflexBtEsp32Status bt = reflex_bt_esp32_status();
  const bool portalOwnedInputTransition =
      portalLanIdleSuspendOwned && bt.input_suspend_transitioning;
  const bool outputExclusive =
      bt.output_transitioning || reflex_bt_esp32_output_enabled();
  const bool transitionBusy =
      bt.pairing_enabled || bt.ds3_pairing_armed ||
      (bt.input_suspend_transitioning && !portalOwnedInputTransition) ||
      bt.reconnect_pending || outputExclusive;
  const bool radioBusy =
      anyController || transitionBusy;
  adaptPortalService(radioBusy, transitionBusy, outputExclusive);
#if ADAPT_ESP32_RP2040_UPDATE
  const bool rpUpdateMaintenance =
      adaptRp2040UpdatePortalProtected();
#else
  const bool rpUpdateMaintenance = false;
#endif
#if ADAPT_ESP32_SELF_UPDATE
  const bool espUpdateMaintenance =
      adaptEsp32UpdateMaintenanceActive();
#else
  const bool espUpdateMaintenance = false;
#endif
  const bool updateMaintenance =
      rpUpdateMaintenance || espUpdateMaintenance;
  if (updateMaintenance && bt.pairing_enabled) {
    reflex_bt_esp32_set_pairing_enabled(false);
  }

  const AdaptPortalStatus portal = adaptPortalStatus();
  const bool provisioningConflict = adaptPortalProvisioningConflict(
      portal.active, portal.provisioning, kPortalCanSuspendBluetoothInput,
      radioBusy, transitionBusy);
  const bool stationConflict = adaptPortalStationConflict(
      portal.active, portal.provisioning, transitionBusy);
  const uint32_t nowMs =
      xTaskGetTickCount() * portTICK_PERIOD_MS;
  const bool sessionTimedOut = adaptPortalSessionTimedOut(
      portal.active, portal.last_activity_ms, nowMs);
  if (portal.active && adaptPortalShouldClose(
          updateMaintenance, provisioningConflict, stationConflict,
          sessionTimedOut)) {
    ESP_LOGW(
        kTag,
        "closing portal provision=%u station=%u timeout=%u owner=%u "
        "pair=%u ds3=%u suspend_transition=%u output_transition=%u "
        "reconnect=%u output=%u",
        provisioningConflict ? 1u : 0u, stationConflict ? 1u : 0u,
        sessionTimedOut ? 1u : 0u, portalLanIdleSuspendOwned ? 1u : 0u,
        bt.pairing_enabled ? 1u : 0u, bt.ds3_pairing_armed ? 1u : 0u,
        bt.input_suspend_transitioning ? 1u : 0u,
        bt.output_transitioning ? 1u : 0u,
        bt.reconnect_pending ? 1u : 0u,
        reflex_bt_esp32_output_enabled() ? 1u : 0u);
    adaptPortalStop();
    portalLanIdleSuspendOwned = false;
    if (kPortalCanSuspendBluetoothInput) {
      (void)reflex_bt_esp32_set_input_suspended(false);
    }
    portalStartBlocked = provisioningConflict || stationConflict;
    portalBlockedByRadio = portalStartBlocked;
    portalBlockedByController =
        provisioningConflict && anyController;
  } else if (!portal.active && portalStartBlocked &&
             portalBlockedByRadio) {
    const bool stillBusy =
        portalBlockedByController ? radioBusy : transitionBusy;
    if (!stillBusy) {
      portalStartBlocked = false;
      portalBlockedByRadio = false;
      portalBlockedByController = false;
    }
  }
  if (kPortalCanSuspendBluetoothInput &&
      !portal.provisioning && pendingPortalStartState < 0 &&
      !portalLanIdleSuspendOwned &&
      bt.input_suspended) {
    (void)reflex_bt_esp32_set_input_suspended(false);
  }

  if (requestedPortalState < 0) {
    uint8_t publishedWifiForgetToken = 0;
    if (reflex_bt_esp32_take_wifi_forget_execute(
            &publishedWifiForgetToken)) {
      requestedWifiForgetToken = publishedWifiForgetToken;
      requestedPortalState = 3;
    }
  }
  const int8_t requested = requestedPortalState;
  const uint8_t wifiForgetToken =
      requested == 3 ? requestedWifiForgetToken : 0;
  if (requested >= 0) {
    requestedPortalState = -1;
    if (requested == 3) requestedWifiForgetToken = 0;
  }
  if (requested == 0) {
    pendingPortalStartState = -1;
    portalSuspendStartedMs = 0;
    portalLanIdleSuspendOwned = false;
    if (kPortalCanSuspendBluetoothInput) {
      (void)reflex_bt_esp32_set_input_suspended(false);
    }
    adaptPortalStop();
    portalStartBlocked = false;
    portalBlockedByRadio = false;
    portalBlockedByController = false;
  } else if (requested == 3) {
    pendingPortalStartState = -1;
    portalSuspendStartedMs = 0;
    portalLanIdleSuspendOwned = false;
    if (kPortalCanSuspendBluetoothInput) {
      (void)reflex_bt_esp32_set_input_suspended(false);
    }
    const bool forgotten = adaptPortalForgetWifi();
    portalStartBlocked = !forgotten;
    if (wifiForgetToken != 0) {
      reflex_bt_esp32_complete_wifi_forget(wifiForgetToken, forgotten);
    }
    portalBlockedByRadio = false;
    portalBlockedByController = false;
  } else if (requested == 1 && portal.active && !portal.provisioning) {
    // RP2040 control packets are repeated for reliability. An already-active
    // saved-LAN start is a strict no-op so a duplicate cannot clear the idle
    // suspension lease or launch a portal-owned resume transition.
#if ADAPT_ESP32_RP2040_UPDATE
    // An RP2040 asking for Web Config is answering again, so a recovery
    // session becomes an ordinary one behind its displayed code.
    adaptPortalEndRecovery();
#endif
    pendingPortalStartState = -1;
    portalSuspendStartedMs = 0;
    portalStartBlocked = false;
    portalBlockedByRadio = false;
    portalBlockedByController = false;
  } else if (requested > 0) {
    const bool setupRequested = requested == 2;
    const bool provisioningRequested =
        setupRequested || !portal.wifi_configured;
    const bool blocked = adaptPortalStartIsBlocked(
        provisioningRequested, radioBusy, transitionBusy);
    if (blocked) {
      portalStartBlocked = true;
      portalBlockedByRadio = true;
      portalBlockedByController =
          provisioningRequested && anyController;
      return;
    }
    if (kPortalCanSuspendBluetoothInput && provisioningRequested &&
        bt.ready) {
      portalLanIdleSuspendOwned = false;
      if (!reflex_bt_esp32_set_input_suspended(true)) {
        portalStartBlocked = true;
        portalBlockedByRadio = true;
        portalBlockedByController = false;
        return;
      }
      pendingPortalStartState = requested;
      portalSuspendStartedMs = nowMs;
      portalStartBlocked = false;
      portalBlockedByRadio = false;
      portalBlockedByController = false;
    } else {
      pendingPortalStartState = -1;
      portalSuspendStartedMs = 0;
      portalLanIdleSuspendOwned = false;
      if (kPortalCanSuspendBluetoothInput) {
        (void)reflex_bt_esp32_set_input_suspended(false);
      }
      portalStartBlocked =
          setupRequested
              ? !adaptPortalBeginProvisioning()
              : !adaptPortalStart();
      portalBlockedByRadio = false;
      portalBlockedByController = false;
    }
  }

  if (pendingPortalStartState >= 0) {
    const ReflexBtEsp32Status suspendStatus =
        reflex_bt_esp32_status();
    const bool suspendTimedOut =
        portalSuspendStartedMs != 0 &&
        (uint32_t)(nowMs - portalSuspendStartedMs) >=
            kPortalBluetoothSuspendTimeoutMs;
    const bool suspendConflict =
        suspendStatus.pairing_enabled ||
        suspendStatus.ds3_pairing_armed ||
        suspendStatus.output_transitioning ||
        reflex_bt_esp32_output_enabled();
    if (suspendConflict || suspendTimedOut) {
      pendingPortalStartState = -1;
      portalSuspendStartedMs = 0;
      (void)reflex_bt_esp32_set_input_suspended(false);
      portalStartBlocked = true;
      portalBlockedByRadio = suspendConflict;
      portalBlockedByController = false;
    } else if (suspendStatus.input_suspended &&
               !suspendStatus.input_suspend_transitioning) {
      const int8_t startState = pendingPortalStartState;
      pendingPortalStartState = -1;
      portalSuspendStartedMs = 0;
      portalStartBlocked =
          startState == 2
              ? !adaptPortalBeginProvisioning()
              : !adaptPortalStart();
      if (portalStartBlocked) {
        (void)reflex_bt_esp32_set_input_suspended(false);
      }
      portalBlockedByRadio = false;
      portalBlockedByController = false;
    } else if (!suspendStatus.input_suspend_transitioning &&
               !suspendStatus.input_suspended) {
      // A rejected or failed HCI transition must never start Wi-Fi.
      pendingPortalStartState = -1;
      portalSuspendStartedMs = 0;
      (void)reflex_bt_esp32_set_input_suspended(false);
      portalStartBlocked = true;
      portalBlockedByRadio = false;
      portalBlockedByController = false;
    }
  }

  if (pendingWifiCredentials) {
    const AdaptPortalStatus credentialPortal = adaptPortalStatus();
    if (!credentialPortal.candidate_connecting) {
      const bool submitted = adaptPortalSubmitCredentials(
          pendingWifiSsid, pendingWifiPassword);
      if (submitted) {
        memset(pendingWifiSsid, 0, sizeof(pendingWifiSsid));
        memset(pendingWifiPassword, 0, sizeof(pendingWifiPassword));
        pendingWifiCredentials = false;
        pendingWifiCredentialsStartedMs = 0;
      }
    } else if (pendingWifiCredentialsStartedMs != 0 &&
               (uint32_t)(nowMs - pendingWifiCredentialsStartedMs) >=
                   15000u) {
      // Never retain a password after a blocked/failed setup transition.
      memset(pendingWifiSsid, 0, sizeof(pendingWifiSsid));
      memset(pendingWifiPassword, 0, sizeof(pendingWifiPassword));
      pendingWifiCredentials = false;
      pendingWifiCredentialsStartedMs = 0;
      portalStartBlocked = true;
    }
  }

  if (!kPortalCanSuspendBluetoothInput) return;
  const AdaptPortalStatus settledPortal = adaptPortalStatus();
  const ReflexBtEsp32Status settledBt = reflex_bt_esp32_status();
  const bool lanIdleSuspendEligible = adaptPortalLanIdleSuspendEligible(
      settledPortal.active, settledPortal.provisioning,
      settledPortal.station_connected, pendingPortalStartState >= 0,
      anyController, settledBt.connected, settledBt.pairing_enabled,
      settledBt.ds3_pairing_armed, settledBt.output_transitioning,
      settledBt.reconnect_pending, reflex_bt_esp32_output_enabled());
  if (portalLanIdleSuspendOwned) {
    if (!settledPortal.active) {
      (void)reflex_bt_esp32_set_idle_discovery_suspended(false);
      portalLanIdleSuspendOwned = false;
    } else if (!lanIdleSuspendEligible) {
      // Ownership is a LAN-session lease, not a snapshot of HCI state. The
      // host task can already be acting on the prior request after copying it,
      // so retain the lease while that suspend/resume work drains. Explicit
      // portal stop/conflict paths clear it after closing the session.
      (void)reflex_bt_esp32_set_idle_discovery_suspended(false);
    } else if (!settledBt.input_suspended &&
               !settledBt.input_suspend_transitioning) {
      // The host task may not have consumed the request yet, or it may have
      // rejected a racing discovery candidate. Keep portal ownership across
      // that gap so its own later HCI transition cannot close the session.
      (void)reflex_bt_esp32_set_idle_discovery_suspended(true);
    }
  } else if (lanIdleSuspendEligible &&
             !settledBt.input_suspended &&
             !settledBt.input_suspend_transitioning) {
    portalLanIdleSuspendOwned =
        reflex_bt_esp32_set_idle_discovery_suspended(true);
  }
}

#if ADAPT_ESP32_RP2040_UPDATE
// Opens Web Config without the RP2040 when it has stopped answering, and
// closes that session once it answers again (adapt_portal_policy.h).
void serviceRecoveryPortal() {
  const uint32_t nowMs = tickNowMs();
  const uint64_t uptimeMs =
      static_cast<uint64_t>(esp_timer_get_time()) / 1000u;
  const uint32_t quietMs =
      adaptRecoveryQuietMs(lastSpiTransactionAtMs, nowMs);
  const AdaptPortalStatus portal = adaptPortalStatus();
  const bool allowed = adaptRecoveryAllowed(
      espPowerOnBoot, portal.wifi_configured, quietMs, uptimeMs,
      reflex_update_policy::kRequireSignature);
  adaptPortalSetRecoveryWritable(allowed);
  if (adaptPortalRecoveryOpen()) {
    // PortalProtected covers an upload or verification in progress and gives
    // up after a short lock wait; the status call would block this loop for
    // the whole of a flash write.
    const bool actionRunning =
        adaptRp2040SwdBusy() || adaptRp2040UpdatePortalProtected();
    if (adaptRecoveryShouldClose(
            quietMs, nowMs - portal.last_activity_ms, actionRunning)) {
      ESP_LOGI(kTag, "RP2040 answering again; closing recovery Web Config");
      adaptPortalStop();
    }
    return;
  }
  if (!allowed || portal.active || reflex_bt_esp32_output_enabled() ||
      (recoveryStartAttempted &&
       nowMs - lastRecoveryStartAttemptMs < kRecoveryStartRetryMs)) {
    return;
  }
  recoveryStartAttempted = true;
  lastRecoveryStartAttemptMs = nowMs;
  ESP_LOGW(kTag, "RP2040 quiet for %u ms since power-on; opening recovery",
           static_cast<unsigned>(quietMs));
  if (!adaptPortalStartRecovery()) {
    ESP_LOGW(kTag, "recovery Web Config did not start");
  }
}
#endif
#endif

void markTransmittedPersistenceResult() {
  Esp32SpiBridgePacket packet = {};
  memcpy(&packet, spiTxBuffer, sizeof(packet));
  if (packet.magic != ESP32_SPI_BRIDGE_MAGIC ||
      packet.version != ESP32_SPI_BRIDGE_VERSION ||
      packet.player_count > ESP32_SPI_BRIDGE_MAX_PLAYERS ||
      crc16CcittFalse(
          reinterpret_cast<const uint8_t*>(&packet),
          sizeof(packet) - sizeof(packet.crc16)) != packet.crc16) {
    return;
  }

  uint8_t operation = ESP32_SPI_PERSISTENCE_OPERATION_NONE;
  uint8_t sequence = 0;
  uint8_t status = ESP32_SPI_PERSISTENCE_STATUS_NONE;
  if ((packet.flags & ESP32_SPI_BRIDGE_FLAG_BT_OUTPUT_ACTIVE) != 0) {
    Esp32SpiBtOutputStatus output = {};
    memcpy(&output, packet.pads, sizeof(output));
    if (output.magic != ESP32_SPI_BT_OUTPUT_STATUS_MAGIC ||
        output.version != ESP32_SPI_BRIDGE_VERSION ||
        crc16CcittFalse(
            reinterpret_cast<const uint8_t*>(&output),
            sizeof(output) - sizeof(output.crc16)) != output.crc16 ||
        (output.reserved &
         ESP32_SPI_BT_OUTPUT_STATUS_CAP_PERSISTENCE_RESULT) == 0) {
      return;
    }
    operation =
        esp32SpiBtOutputPersistenceOperation(output.reserved);
    sequence = esp32SpiBtOutputPersistenceToken(output.reserved);
    status = esp32SpiBtOutputPersistenceStatus(output.reserved);
  } else {
    Esp32SpiPersistenceResult result = {};
    result.sequence = packet.pads[3].reserved2[0];
    result.operation_status = packet.pads[3].reserved2[1];
    operation =
        esp32SpiPersistenceOperation(result.operation_status);
    sequence = result.sequence;
    status = esp32SpiPersistenceStatus(result.operation_status);
  }
  reflex_bt_esp32_mark_persistence_published(
      operation, sequence, status);
}

void spiPacketWorkerTask(void*) {
  while (true) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    // Only status-packet rebuilding is coalesced. Control, portal, updater,
    // and Bluetooth-output data stay synchronous with each SPI transaction.
    rebuildPacket();
    // Coalesce notifications which arrived during the rebuild. Without this
    // drain, a slow snapshot can leave the worker permanently runnable above
    // lower-priority application tasks even though only the newest state is
    // useful to the next DMA transaction.
    (void)ulTaskNotifyTake(pdTRUE, 0);
  }
}

void spiSlaveTask(void*) {
  while (true) {
#if ADAPT_ESP32_TEST_HOOKS
    // Test images only (HW-09): queue no transaction while a stall is armed,
    // so READY stays inactive and the RP2040 sees a silent link.
    while (adaptTestSpiStallActive()) {
      vTaskDelay(pdMS_TO_TICKS(5));
    }
#endif
    bool signerResponse = false;
#if defined(ADAPT_BLUERETRO_BRIDGE)
    signerResponse = adaptPs4SignerResponseActive();
    if (signerResponse) {
      Esp32SpiPs4SignResponse response = {};
      adaptPs4SignerCopyResponse(response);
      memset(spiTxBuffer, 0, sizeof(spiTxBuffer));
      memcpy(spiTxBuffer, &response, sizeof(response));
    }
#endif
    if (!signerResponse) {
#if defined(ADAPT_BLUERETRO_BRIDGE)
    uint8_t updateWireStatus = 0;
#if ADAPT_ESP32_SELF_UPDATE
    updateWireStatus = adaptEsp32UpdateWireStatus();
#endif
    const uint32_t trailerAtMs = tickNowMs();
    portENTER_CRITICAL(&linkHealthMux);
    const uint8_t trailerMagic = adapt_link::trailerMagic(
        linkHealth, trailerAtMs, updateWireStatus);
    portEXIT_CRITICAL(&linkHealthMux);
#endif
    portENTER_CRITICAL(&packetMux);
    memset(spiTxBuffer, 0, sizeof(spiTxBuffer));
    memcpy(spiTxBuffer, &latestPacket, sizeof(latestPacket));
#if defined(ADAPT_BLUERETRO_BRIDGE)
    spiTxBuffer[ESP32_SPI_WIRE_TRAILER_OFFSET] = trailerMagic;
    spiTxBuffer[ESP32_SPI_WIRE_TRAILER_OFFSET + 1u] =
        latestTouchWireFlags;
#endif
    portEXIT_CRITICAL(&packetMux);
    }
    memset(spiRxBuffer, 0, sizeof(spiRxBuffer));

    spi_slave_transaction_t transaction = {};
    transaction.length = sizeof(spiTxBuffer) * 8;
    transaction.tx_buffer = spiTxBuffer;
    transaction.rx_buffer = spiRxBuffer;
    // READY is asserted by spiPostSetup only after ESP-IDF has loaded the DMA
    // registers, then cleared by spiPostTransaction at completion.
    esp_err_t result = spi_slave_queue_trans(
        ADAPT_ESP32_SPI_HOST, &transaction, portMAX_DELAY);
    spi_slave_transaction_t* completed = nullptr;
    if (result == ESP_OK) {
      result = spi_slave_get_trans_result(
          ADAPT_ESP32_SPI_HOST, &completed, portMAX_DELAY);
    }

    if (result == ESP_OK && completed == &transaction) {
      if (transaction.trans_len == sizeof(spiTxBuffer) * 8u &&
          !signerResponse) {
        markTransmittedPersistenceResult();
      }
      uint32_t transmittedMagic = 0;
      memcpy(&transmittedMagic, spiTxBuffer, sizeof(transmittedMagic));
      if (!signerResponse &&
          transmittedMagic == ESP32_SPI_BRIDGE_MAGIC) {
        portENTER_CRITICAL(&linkHealthMux);
        adapt_link::noteTransmitted(
            linkHealth,
            spiTxBuffer[offsetof(Esp32SpiBridgePacket, sequence)]);
        portEXIT_CRITICAL(&linkHealthMux);
      }
      applySpiRxControl();
      xTaskNotifyGive(spiWorkerTaskHandle);
      // Keep READY inactive long enough for the RP2040 to observe the required
      // inter-transaction phase even when this high-priority task wakes and
      // re-arms immediately.
      esp_rom_delay_us(kSpiReadyInactiveDwellUs);

      lastSpiTransactionAtMs =
          xTaskGetTickCount() * portTICK_PERIOD_MS;
    } else {
      ESP_LOGW(kTag, "SPI slave transmit failed: %s", esp_err_to_name(result));
      vTaskDelay(pdMS_TO_TICKS(10));
    }
  }
}

void setupOptionalGpios() {
  if (pairButtonPresent()) {
    gpio_config_t config = {};
    config.pin_bit_mask = gpioPinMask(kPairButtonPin);
    config.mode = GPIO_MODE_INPUT;
    config.pull_up_en = GPIO_PULLUP_ENABLE;
    config.pull_down_en = GPIO_PULLDOWN_DISABLE;
    ESP_ERROR_CHECK(gpio_config(&config));
  }

  if (statusLedPresent()) {
    gpio_config_t config = {};
    config.pin_bit_mask = gpioPinMask(kStatusLedPin);
    config.mode = GPIO_MODE_OUTPUT;
    config.pull_up_en = GPIO_PULLUP_DISABLE;
    config.pull_down_en = GPIO_PULLDOWN_DISABLE;
    ESP_ERROR_CHECK(gpio_config(&config));
    setStatusLed(false);
  }
}

void releaseRp2040ControlGpio(int pin) {
  if (pin < 0) {
    return;
  }
  const gpio_num_t gpio = static_cast<gpio_num_t>(pin);
  ESP_ERROR_CHECK(gpio_hold_dis(gpio));
  gpio_config_t config = {};
  config.pin_bit_mask = gpioPinMask(pin);
  config.mode = GPIO_MODE_INPUT;
  config.pull_up_en = GPIO_PULLUP_ENABLE;
  config.pull_down_en = GPIO_PULLDOWN_DISABLE;
  ESP_ERROR_CHECK(gpio_config(&config));
  ESP_ERROR_CHECK(gpio_hold_en(gpio));
}

void releaseRp2040ControlGpios() {
  // Adapt MODERN2USB wires ESP32 GPIO25/26 through 100-ohm resistors to the
  // RP2040 RUN/QSPI_SS nets. BlueRetro does not own those controls. Release
  // BOOTSEL first and let its pull-up settle before RUN rises; releasing both
  // in one gpio_config() operation can let RUN rise first and make RP2040
  // sample QSPI_SS low, entering or hanging in ROM boot during ESP restart.
  releaseRp2040ControlGpio(ADAPT_ESP32_RP2040_BOOTSEL);
  esp_rom_delay_us(kRp2040ControlReleaseDwellUs);
  releaseRp2040ControlGpio(ADAPT_ESP32_RP2040_RUN);
}

void setupSpiSlave() {
  gpio_config_t readyConfig = {};
  readyConfig.pin_bit_mask = 1ULL << static_cast<uint8_t>(ADAPT_ESP32_SPI_READY);
  readyConfig.mode = GPIO_MODE_OUTPUT;
  readyConfig.pull_up_en = ADAPT_ESP32_SPI_READY_ACTIVE_LOW
                               ? GPIO_PULLUP_ENABLE
                               : GPIO_PULLUP_DISABLE;
  readyConfig.pull_down_en = ADAPT_ESP32_SPI_READY_ACTIVE_LOW
                                 ? GPIO_PULLDOWN_DISABLE
                                 : GPIO_PULLDOWN_ENABLE;
  ESP_ERROR_CHECK(gpio_config(&readyConfig));
  setSpiReadyLine(false);

  spi_bus_config_t busConfig = {};
  busConfig.mosi_io_num = ADAPT_ESP32_SPI_MOSI;
  busConfig.miso_io_num = ADAPT_ESP32_SPI_MISO;
  busConfig.sclk_io_num = ADAPT_ESP32_SPI_SCK;
  busConfig.quadwp_io_num = -1;
  busConfig.quadhd_io_num = -1;
  busConfig.max_transfer_sz = ESP32_SPI_BRIDGE_WIRE_SIZE;
  // SPIFFS writes disable the flash cache. Keep the completion ISR active so
  // post_trans can always release READY; otherwise RP2040 sees READY stuck
  // high, times out, and refuses subsequent transactions after an upload.
  busConfig.intr_flags = ESP_INTR_FLAG_IRAM;

  spi_slave_interface_config_t slaveConfig = {};
  slaveConfig.mode = 0;
  slaveConfig.spics_io_num = ADAPT_ESP32_SPI_CS;
  slaveConfig.queue_size = 1;
  slaveConfig.post_setup_cb = spiPostSetup;
  slaveConfig.post_trans_cb = spiPostTransaction;

  ESP_ERROR_CHECK(spi_slave_initialize(
      ADAPT_ESP32_SPI_HOST, &busConfig, &slaveConfig, SPI_DMA_CH_AUTO));

  ESP_LOGI(kTag,
           "SPI slave ready: MISO=%d MOSI=%d SCK=%d CS=%d READY=%d wire=%u payload=%u",
           ADAPT_ESP32_SPI_MISO, ADAPT_ESP32_SPI_MOSI,
           ADAPT_ESP32_SPI_SCK, ADAPT_ESP32_SPI_CS,
           ADAPT_ESP32_SPI_READY,
           static_cast<unsigned>(ESP32_SPI_BRIDGE_WIRE_SIZE),
           static_cast<unsigned>(sizeof(Esp32SpiBridgePacket)));

  const BaseType_t workerCreated = xTaskCreatePinnedToCore(
      spiPacketWorkerTask, "adapt_spi_worker", 4096, nullptr,
      kSpiWorkerTaskPriority, &spiWorkerTaskHandle, kSpiTaskCore);
  ESP_ERROR_CHECK(workerCreated == pdPASS ? ESP_OK : ESP_ERR_NO_MEM);

  const BaseType_t taskCreated = xTaskCreatePinnedToCore(
      // Normal USB/Wi-Fi service runs at priority 24. Bluetooth output lowers
      // this task to 22 so the priority-23 Controller can drain VHCI credits.
      spiSlaveTask, "adapt_spi_slave", 4096, nullptr, kSpiTaskPriority,
      &spiSlaveTaskHandle, kSpiTaskCore);
  ESP_ERROR_CHECK(taskCreated == pdPASS ? ESP_OK : ESP_ERR_NO_MEM);
}
void serviceSpiTaskPriority() {
#if defined(ADAPT_BLUERETRO_BRIDGE)
  if (spiSlaveTaskHandle == nullptr) return;
  const UBaseType_t target = reflex_bt_esp32_output_enabled()
      ? kSpiBtOutputTaskPriority : kSpiTaskPriority;
  if (uxTaskPriorityGet(spiSlaveTaskHandle) != target) {
    vTaskPrioritySet(spiSlaveTaskHandle, target);
  }
#endif
}



void updatePairButton() {
  if (!pairButtonPresent()) {
    return;
  }

  static bool wasPressed = false;
  static bool longPressHandled = false;
  static uint32_t pressedAtMs = 0;

  const bool pressed = gpio_get_level(static_cast<gpio_num_t>(kPairButtonPin)) == 0;
  const uint32_t now = xTaskGetTickCount() * portTICK_PERIOD_MS;

  if (pressed && !wasPressed) {
    pressedAtMs = now;
    longPressHandled = false;
  }

  if (pressed && !longPressHandled && (uint32_t)(now - pressedAtMs) >= 3000) {
    reflex_bt_esp32_forget_bonds();
    reflex_bt_esp32_set_pairing_enabled(true);
    longPressHandled = true;
  }

  if (!pressed && wasPressed && !longPressHandled &&
      (uint32_t)(now - pressedAtMs) >= 30) {
    reflex_bt_esp32_set_pairing_enabled(!reflex_bt_esp32_pairing_enabled());
  }

  wasPressed = pressed;
}

void updateStatusLed() {
  if (!statusLedPresent()) {
    return;
  }

  static uint32_t lastToggleMs = 0;
  static bool ledState = false;

  const ReflexBtEsp32Status bt = reflex_bt_esp32_status();
  if (bt.ready && !bt.pairing_enabled) {
    setStatusLed(true);
    return;
  }

  const uint32_t intervalMs = bt.pairing_enabled ? 150 : 750;
  const uint32_t now = xTaskGetTickCount() * portTICK_PERIOD_MS;
  if ((uint32_t)(now - lastToggleMs) >= intervalMs) {
    lastToggleMs = now;
    ledState = !ledState;
    setStatusLed(ledState);
  }
}

void initNvs() {
  esp_err_t err = nvs_flash_init();
  if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    ESP_ERROR_CHECK(nvs_flash_erase());
    err = nvs_flash_init();
  }
  ESP_ERROR_CHECK(err);
}


#if defined(ADAPT_BLUERETRO_BRIDGE) && \
    defined(ADAPT_BLUERETRO_BT_OUTPUT_EXPERIMENTAL)
void printBtOutputTrace() {
  AdaptBtOutputTraceEntry entries[ADAPT_BT_OUTPUT_TRACE_DEPTH] = {};
  bool enabled = false;
  uint32_t overwritten = 0;
  const size_t count = adapt_bt_output_copy_trace(
      entries, ADAPT_BT_OUTPUT_TRACE_DEPTH, &enabled, &overwritten);
  printf(
      "BTOUTTRACE ENABLED=%u COUNT=%u OVERWRITTEN=%" PRIu32
      " NOW_US=%" PRIu64 "\n",
      enabled ? 1u : 0u, static_cast<unsigned>(count), overwritten,
      static_cast<uint64_t>(esp_timer_get_time()));
  for (size_t index = 0; index < count; ++index) {
    const AdaptBtOutputTraceEntry& entry = entries[index];
    printf(
        "BTOUTTRACE ID=%" PRIu32 " GEN=%" PRIu32 " REV=%" PRIu32
        " SEQ=%u BTN=%08" PRIX32 " FLAGS=%02X TARGET=%" PRIu32
        " SET=%" PRIu64 " QUEUED=%" PRIu64 " DEQUEUED=%" PRIu64
        " PRE=%" PRIu64 " POST=%" PRIu64 " COMPLETE=%" PRIu64 "\n",
        entry.trace_id, entry.connection_generation, entry.frame_revision,
        static_cast<unsigned>(entry.frame_sequence), entry.buttons,
        static_cast<unsigned>(entry.flags), entry.hci_completion_target,
        entry.set_frame_us, entry.queued_us, entry.dequeued_us,
        entry.pre_vhci_us, entry.post_vhci_us, entry.completed_us);
  }
  printf("BTOUTTRACE END COUNT=%u\n", static_cast<unsigned>(count));
}

bool handleBtOutputTraceCommand(const char* command) {
  if (strcmp(command, "BT OUTPUT TRACE CLEAR") == 0) {
    adapt_bt_output_trace_configure(true, true);
    printf("OK:BT_OUTPUT_TRACE_CLEAR ENABLED=1\n");
  } else if (strcmp(command, "BT OUTPUT TRACE ON") == 0) {
    adapt_bt_output_trace_configure(true, false);
    printf("OK:BT_OUTPUT_TRACE_ON ENABLED=1\n");
  } else if (strcmp(command, "BT OUTPUT TRACE OFF") == 0) {
    adapt_bt_output_trace_configure(false, false);
    printf("OK:BT_OUTPUT_TRACE_OFF ENABLED=0\n");
  } else if (strcmp(command, "BT OUTPUT TRACE") == 0) {
    printBtOutputTrace();
  } else {
    return false;
  }
  return true;
}
#else
bool handleBtOutputTraceCommand(const char*) { return false; }
#endif

#if ADAPT_ESP32_PORTAL
int hexNibble(char value) {
  if (value >= '0' && value <= '9') return value - '0';
  if (value >= 'a' && value <= 'f') return value - 'a' + 10;
  if (value >= 'A' && value <= 'F') return value - 'A' + 10;
  return -1;
}

bool decodeCredentialHex(const char* encoded, size_t encodedLength,
                         char* output, size_t capacity, size_t* decodedLength) {
  if ((encodedLength & 1u) != 0 || encodedLength / 2u >= capacity) {
    return false;
  }
  const size_t length = encodedLength / 2u;
  for (size_t index = 0; index < length; ++index) {
    const int high = hexNibble(encoded[index * 2u]);
    const int low = hexNibble(encoded[index * 2u + 1u]);
    if (high < 0 || low < 0) return false;
    output[index] = static_cast<char>((high << 4) | low);
    if (output[index] == '\0') return false;
  }
  output[length] = '\0';
  *decodedLength = length;
  return true;
}

bool handleWifiConfigHexCommand(const char* command) {
  static constexpr const char* kLongPrefix = "ESP32 WIFI CONFIGHEX ";
  static constexpr const char* kShortPrefix = "WIFI CONFIGHEX ";
  const char* arguments = nullptr;
  if (strncmp(command, kLongPrefix, strlen(kLongPrefix)) == 0) {
    arguments = command + strlen(kLongPrefix);
  } else if (strncmp(command, kShortPrefix, strlen(kShortPrefix)) == 0) {
    arguments = command + strlen(kShortPrefix);
  } else {
    return false;
  }

  const char* separator = strchr(arguments, ' ');
  if (separator == nullptr || separator == arguments ||
      strchr(separator + 1, ' ') != nullptr) {
    printf("ERR:ESP32_WIFI_CONFIG_FORMAT\n");
    return true;
  }

  char ssid[33] = {};
  char password[65] = {};
  size_t ssidLength = 0;
  size_t passwordLength = 0;
  const size_t encodedSsidLength =
      static_cast<size_t>(separator - arguments);
  const char* encodedPassword = separator + 1;
  const bool openNetwork = strcmp(encodedPassword, "-") == 0;
  if (!decodeCredentialHex(
          arguments, encodedSsidLength, ssid, sizeof(ssid), &ssidLength) ||
      (!openNetwork &&
       !decodeCredentialHex(encodedPassword, strlen(encodedPassword),
                            password, sizeof(password), &passwordLength)) ||
      ssidLength == 0 ||
      (!openNetwork && (passwordLength < 8 || passwordLength > 64)) ||
      (!openNetwork && passwordLength == 64 &&
       strspn(password, "0123456789abcdefABCDEF") != passwordLength)) {
    memset(password, 0, sizeof(password));
    printf("ERR:ESP32_WIFI_CONFIG_INVALID\n");
    return true;
  }
  if (pendingWifiCredentials) {
    memset(password, 0, sizeof(password));
    printf("ERR:ESP32_WIFI_CONFIG_BUSY\n");
    return true;
  }

  memcpy(pendingWifiSsid, ssid, ssidLength + 1u);
  memcpy(pendingWifiPassword, password, passwordLength + 1u);
  memset(password, 0, sizeof(password));
  pendingWifiCredentials = true;
  pendingWifiCredentialsStartedMs =
      xTaskGetTickCount() * portTICK_PERIOD_MS;
  printf("OK:ESP32_WIFI_CONFIG_QUEUED SSID_BYTES=%u SECURITY=%s\n",
         static_cast<unsigned>(ssidLength),
         openNetwork ? "OPEN" : "PSK");
  return true;
}
#else
bool handleWifiConfigHexCommand(const char*) { return false; }
#endif

#if ADAPT_ESP32_SELF_UPDATE
int base64DecodeValue(char ch) {
  if (ch >= 'A' && ch <= 'Z') return ch - 'A';
  if (ch >= 'a' && ch <= 'z') return ch - 'a' + 26;
  if (ch >= '0' && ch <= '9') return ch - '0' + 52;
  if (ch == '+') return 62;
  if (ch == '/') return 63;
  return -1;
}

bool decodeOtaBase64(const char* encoded, size_t encodedLength,
                     uint8_t* output, size_t capacity, size_t* decodedLength) {
  if (encoded == nullptr || output == nullptr || decodedLength == nullptr ||
      encodedLength == 0 || (encodedLength & 3u) != 0) {
    return false;
  }
  size_t outLen = 0;
  for (size_t i = 0; i < encodedLength; i += 4u) {
    const char c0 = encoded[i];
    const char c1 = encoded[i + 1u];
    const char c2 = encoded[i + 2u];
    const char c3 = encoded[i + 3u];
    const int v0 = base64DecodeValue(c0);
    const int v1 = base64DecodeValue(c1);
    if (v0 < 0 || v1 < 0) return false;
    const bool pad2 = (c2 == '=');
    const bool pad3 = (c3 == '=');
    if (pad2 && !pad3) return false;
    if ((pad2 || pad3) && (i + 4u) != encodedLength) return false;
    const int v2 = pad2 ? 0 : base64DecodeValue(c2);
    const int v3 = pad3 ? 0 : base64DecodeValue(c3);
    if (v2 < 0 || v3 < 0) return false;
    if (outLen >= capacity) return false;
    output[outLen++] = static_cast<uint8_t>((v0 << 2) | (v1 >> 4));
    if (!pad2) {
      if (outLen >= capacity) return false;
      output[outLen++] = static_cast<uint8_t>(((v1 & 0x0F) << 4) | (v2 >> 2));
    }
    if (!pad3) {
      if (outLen >= capacity) return false;
      output[outLen++] = static_cast<uint8_t>(((v2 & 0x03) << 6) | v3);
    }
  }
  *decodedLength = outLen;
  return outLen > 0;
}

bool parseUnsignedDecimal(const char* text, size_t length, uint32_t* value) {
  if (text == nullptr || value == nullptr || length == 0) return false;
  uint64_t acc = 0;
  for (size_t i = 0; i < length; ++i) {
    if (text[i] < '0' || text[i] > '9') return false;
    acc = acc * 10u + static_cast<uint64_t>(text[i] - '0');
    if (acc > UINT32_MAX) return false;
  }
  *value = static_cast<uint32_t>(acc);
  return true;
}

void formatSha256Hex(const uint8_t digest[32], char output[65]) {
  static constexpr char kHex[] = "0123456789abcdef";
  for (size_t i = 0; i < 32; ++i) {
    output[i * 2u] = kHex[(digest[i] >> 4) & 0x0F];
    output[i * 2u + 1u] = kHex[digest[i] & 0x0F];
  }
  output[64] = '\0';
}

bool esp32OtaBlockedByRp2040() {
#if ADAPT_ESP32_RP2040_UPDATE
  const AdaptRp2040UpdateStatus rp = adaptRp2040UpdateStatus();
  const bool completeKnown = rp.state == ADAPT_RP_UPDATE_COMPLETE;
  return adaptLinkRp2040InstallLeaseActive(completeKnown, rp.completed_at_ms);
#else
  return adaptLinkRp2040InstallLeaseActive(false, 0);
#endif
}

const char* nonEmptyToken(const char* text) {
  return (text != nullptr && text[0] != '\0') ? text : "-";
}

struct Esp32OtaWorkerArgs {
  bool (*fn)();
  SemaphoreHandle_t done;
  bool ok;
};

void esp32OtaWorkerTask(void* param) {
  auto* args = static_cast<Esp32OtaWorkerArgs*>(param);
  args->ok = args->fn();
  xSemaphoreGive(args->done);
  vTaskDelete(nullptr);
}

bool runEsp32OtaOpOnWorkerStack(bool (*fn)()) {
  // esp_ota_end(), esp_ota_set_boot_partition(), and NVS writes need an 8 KiB
  // stack (matching adapt_portal.cpp's httpd task), larger than app_main's 3.5 KiB.
  SemaphoreHandle_t done = xSemaphoreCreateBinary();
  if (done == nullptr) return false;
  Esp32OtaWorkerArgs args = {fn, done, false};
  if (xTaskCreate(esp32OtaWorkerTask, "esp_ota_op", 8192, &args,
                  tskIDLE_PRIORITY + 2, nullptr) != pdPASS) {
    vSemaphoreDelete(done);
    return false;
  }
  xSemaphoreTake(done, portMAX_DELAY);
  vSemaphoreDelete(done);
  return args.ok;
}

bool handleEsp32OtaCommand(const char* command) {
  static constexpr const char* kPrefix = "ESP32 OTA";
  static constexpr size_t kMaxChunkBytes = 768;
  const size_t prefixLen = strlen(kPrefix);
  if (strncmp(command, kPrefix, prefixLen) != 0) return false;
  const char* args = command + prefixLen;
  if (*args != '\0' && *args != ' ') return false;
  while (*args == ' ') ++args;

  if (*args == '\0' || strcmp(args, "STATUS") == 0) {
    static AdaptEsp32UpdateStatus st;
    static char sha[65];
    st = adaptEsp32UpdateStatus();
    formatSha256Hex(st.image_sha256, sha);
    printf("OK:ESP32_OTA STATUS STATE=%s ROLLBACK_SUP=%d ROLLBACK_PEND=%d "
           "ROLLBACK_NOTICE=%d RUN_VER=%s RUN_PART=%s TGT_VER=%s TGT_PART=%s "
           "BYTES=%lu/%lu ERR=%u SHA256=%s DETAIL=%s\n",
           adaptEsp32UpdateStateName(st.state),
           st.rollback_supported ? 1 : 0,
           st.rollback_pending ? 1 : 0,
           st.rollback_notice ? 1 : 0,
           nonEmptyToken(st.running_version),
           nonEmptyToken(st.running_partition),
           nonEmptyToken(st.target_version),
           nonEmptyToken(st.target_partition),
           static_cast<unsigned long>(st.bytes_received),
           static_cast<unsigned long>(st.package_size),
           static_cast<unsigned>(st.error),
           sha,
           nonEmptyToken(st.detail));
    return true;
  }

  if (strncmp(args, "BEGIN ", 6) == 0) {
    if (esp32OtaBlockedByRp2040()) {
      printf("ERR:ESP32_OTA_RP2040_BUSY\n");
      return true;
    }
    const char* sizeText = args + 6;
    while (*sizeText == ' ') ++sizeText;
    uint32_t totalSize = 0;
    if (!parseUnsignedDecimal(sizeText, strlen(sizeText), &totalSize) ||
        totalSize == 0) {
      printf("ERR:ESP32_OTA_BEGIN ERR=2 DETAIL=invalid size\n");
      return true;
    }
    if (!adaptEsp32UpdateBeginUpload(totalSize)) {
      static AdaptEsp32UpdateStatus st;
      st = adaptEsp32UpdateStatus();
      printf("ERR:ESP32_OTA_BEGIN ERR=%u DETAIL=%s\n",
             static_cast<unsigned>(st.error), nonEmptyToken(st.detail));
      return true;
    }
    static AdaptEsp32UpdateStatus st;
    st = adaptEsp32UpdateStatus();
    printf("OK:ESP32_OTA READY MAX=%u TGT_PART=%s RUN_PART=%s\n",
           static_cast<unsigned>(kMaxChunkBytes),
           nonEmptyToken(st.target_partition),
           nonEmptyToken(st.running_partition));
    return true;
  }

  if (strncmp(args, "DATA ", 5) == 0) {
    const char* offsetText = args + 5;
    while (*offsetText == ' ') ++offsetText;
    const char* space = strchr(offsetText, ' ');
    if (space == nullptr) {
      printf("ERR:ESP32_OTA_DATA ERR=2 DETAIL=missing payload\n");
      return true;
    }
    uint32_t offset = 0;
    if (!parseUnsignedDecimal(
            offsetText, static_cast<size_t>(space - offsetText), &offset)) {
      printf("ERR:ESP32_OTA_DATA ERR=2 DETAIL=invalid offset\n");
      return true;
    }
    const char* b64 = space + 1;
    while (*b64 == ' ') ++b64;
    static AdaptEsp32UpdateStatus before;
    before = adaptEsp32UpdateStatus();
    if (before.state != ADAPT_ESP_UPDATE_RECEIVING ||
        offset != before.bytes_received) {
      printf("ERR:ESP32_OTA_DATA ERR=2 DETAIL=offset mismatch\n");
      return true;
    }
    static uint8_t decoded[kMaxChunkBytes];
    size_t decodedLen = 0;
    if (!decodeOtaBase64(b64, strlen(b64), decoded, sizeof(decoded),
                         &decodedLen)) {
      printf("ERR:ESP32_OTA_DATA ERR=2 DETAIL=invalid base64\n");
      return true;
    }
    if (!adaptEsp32UpdateWriteUpload(decoded, decodedLen)) {
      static AdaptEsp32UpdateStatus st;
      st = adaptEsp32UpdateStatus();
      printf("ERR:ESP32_OTA_DATA ERR=%u DETAIL=%s\n",
             static_cast<unsigned>(st.error), nonEmptyToken(st.detail));
      return true;
    }
    static AdaptEsp32UpdateStatus after;
    after = adaptEsp32UpdateStatus();
    printf("OK:ESP32_OTA DATA OFFSET=%lu\n",
           static_cast<unsigned long>(after.bytes_received));
    return true;
  }

  if (strcmp(args, "END") == 0) {
    if (!runEsp32OtaOpOnWorkerStack(adaptEsp32UpdateFinishUpload)) {
      static AdaptEsp32UpdateStatus st;
      st = adaptEsp32UpdateStatus();
      printf("ERR:ESP32_OTA_END ERR=%u DETAIL=%s\n",
             static_cast<unsigned>(st.error), nonEmptyToken(st.detail));
      return true;
    }
    static AdaptEsp32UpdateStatus st;
    static char sha[65];
    st = adaptEsp32UpdateStatus();
    formatSha256Hex(st.image_sha256, sha);
    printf("OK:ESP32_OTA STAGED VER=%s TGT_PART=%s RUN_PART=%s SIZE=%lu SHA256=%s\n",
           nonEmptyToken(st.target_version),
           nonEmptyToken(st.target_partition),
           nonEmptyToken(st.running_partition),
           static_cast<unsigned long>(st.package_size),
           sha);
    return true;
  }

  if (strcmp(args, "APPLY") == 0) {
    if (esp32OtaBlockedByRp2040()) {
      printf("ERR:ESP32_OTA_RP2040_BUSY\n");
      return true;
    }
    static AdaptEsp32UpdateStatus before;
    before = adaptEsp32UpdateStatus();
    if (!runEsp32OtaOpOnWorkerStack(adaptEsp32UpdateApply)) {
      static AdaptEsp32UpdateStatus st;
      st = adaptEsp32UpdateStatus();
      printf("ERR:ESP32_OTA_APPLY ERR=%u DETAIL=%s\n",
             static_cast<unsigned>(st.error), nonEmptyToken(st.detail));
      return true;
    }
    printf("OK:ESP32_OTA APPLYING TGT_PART=%s VER=%s\n",
           nonEmptyToken(before.target_partition),
           nonEmptyToken(before.target_version));
    return true;
  }

  if (strcmp(args, "ABORT") == 0) {
    adaptEsp32UpdateAbortUpload("UART OTA upload aborted");
    printf("OK:ESP32_OTA ABORTED\n");
    return true;
  }

  if (strcmp(args, "CLEAR") == 0) {
    if (!adaptEsp32UpdateClear()) {
      static AdaptEsp32UpdateStatus st;
      st = adaptEsp32UpdateStatus();
      printf("ERR:ESP32_OTA_CLEAR ERR=%u DETAIL=%s\n",
             static_cast<unsigned>(st.error), nonEmptyToken(st.detail));
      return true;
    }
    printf("OK:ESP32_OTA CLEARED\n");
    return true;
  }

  printf("ERR:ESP32_OTA_CMD\n");
  return true;
}
#else
bool handleEsp32OtaCommand(const char*) { return false; }
#endif

void setupManagementUart() {
  // UART0 is also the ESP-IDF console. Take explicit ownership instead of
  // mixing the ROM FIFO reader with an optional VFS-installed RX driver.
  // Rebind stdout afterward so diagnostics and command replies use the same
  // deterministic driver and physical pins.
  (void)uart_driver_delete(UART_NUM_0);
  const uart_config_t config = {
      .baud_rate = 115200,
      .data_bits = UART_DATA_8_BITS,
      .parity = UART_PARITY_DISABLE,
      .stop_bits = UART_STOP_BITS_1,
      .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
      .rx_flow_ctrl_thresh = 0,
      .source_clk = UART_SCLK_DEFAULT,
  };
  ESP_ERROR_CHECK(uart_param_config(UART_NUM_0, &config));
  ESP_ERROR_CHECK(uart_driver_install(
      UART_NUM_0, 2048, 0, 0, nullptr, 0));
  uart_vfs_dev_use_driver(UART_NUM_0);
  ESP_ERROR_CHECK(uart_flush_input(UART_NUM_0));
}

void serviceManagementUart() {
  static char command[1280] = {};
  static size_t length = 0;
  static bool discardUntilNewline = false;
  uint8_t byte = 0;
  while (uart_read_bytes(UART_NUM_0, &byte, 1, 0) == 1) {
    if (byte == '\r') continue;
    if (byte != '\n') {
      if (!discardUntilNewline && length + 1u < sizeof(command)) {
        command[length++] = static_cast<char>(byte);
      } else {
        discardUntilNewline = true;
      }
      continue;
    }
    if (!discardUntilNewline && length != 0) {
      command[length] = '\0';
      if (!handleEsp32OtaCommand(command) &&
          !handleWifiConfigHexCommand(command)) {
        (void)handleBtOutputTraceCommand(command);
      }
      fflush(stdout);
    }
    length = 0;
    discardUntilNewline = false;
  }
}
}  // namespace

bool adaptLinkRp2040TrialActive() {
  const uint32_t now = tickNowMs();
  portENTER_CRITICAL(&linkHealthMux);
  const bool active = adapt_link::rp2040TrialActive(linkHealth, now);
  portEXIT_CRITICAL(&linkHealthMux);
  return active;
}

bool adaptLinkRp2040SettledSince(uint32_t since_ms) {
  const uint32_t now = tickNowMs();
  portENTER_CRITICAL(&linkHealthMux);
  const bool settled =
      adapt_link::rp2040SettledSince(linkHealth, since_ms, now);
  portEXIT_CRITICAL(&linkHealthMux);
  return settled;
}

bool adaptLinkRp2040InstallLeaseActive(bool complete_known,
                                       uint32_t completed_at_ms) {
  const uint32_t now = tickNowMs();
  portENTER_CRITICAL(&linkHealthMux);
  const bool active = adapt_link::rp2040InstallLeaseActive(
      linkHealth, complete_known, completed_at_ms, now);
  portEXIT_CRITICAL(&linkHealthMux);
  return active;
}

extern "C" void app_main(void) {
  ESP_LOGI(
      kTag,
      "Reflex Adapt ESP32 SPI bridge reset_reason=%d heap_internal=%u",
      static_cast<int>(esp_reset_reason()),
      static_cast<unsigned>(
          heap_caps_get_free_size(MALLOC_CAP_INTERNAL)));
#if ADAPT_ESP32_PORTAL && ADAPT_ESP32_RP2040_UPDATE
  espPowerOnBoot = esp_reset_reason() == ESP_RST_POWERON;
#endif
  releaseRp2040ControlGpios();
  // esp_restart() invokes shutdown handlers before entering ROM. Re-latch the
  // RUN/QSPI_SS pads as high-impedance inputs immediately before every
  // software restart so the direct R369/R370 paths cannot pulse the RP2040
  // while the ESP32 installs or rolls back its own firmware.
  ESP_ERROR_CHECK(
      esp_register_shutdown_handler(releaseRp2040ControlGpios));
  initNvs();
#if defined(ADAPT_BLUERETRO_BRIDGE)
  adaptPs4SignerInit();
#endif
#if ADAPT_ESP32_PORTAL
  portalRpcMutex = xSemaphoreCreateMutex();
  adaptPortalInit(portalRpcExchange);
#endif
  setupOptionalGpios();
  setupManagementUart();
  rebuildPacket();
  setupSpiSlave();
  ESP_LOGI(
      kTag, "starting Bluetooth heap_internal=%u",
      static_cast<unsigned>(
          heap_caps_get_free_size(MALLOC_CAP_INTERNAL)));
  reflex_bt_esp32_init();
  ESP_LOGI(
      kTag, "Bluetooth init returned heap_internal=%u",
      static_cast<unsigned>(
          heap_caps_get_free_size(MALLOC_CAP_INTERNAL)));
#if ADAPT_ESP32_RP2040_UPDATE
  adaptRp2040UpdateInit();
#endif
#if ADAPT_ESP32_SELF_UPDATE
  adaptEsp32UpdateInit();
#endif
#if ADAPT_ESP32_PORTAL && ADAPT_ESP32_PORTAL_DEFAULT_ON
  adaptPortalStart();
#endif

  while (true) {
    reflex_bt_esp32_task();
    serviceManagementUart();
    serviceSpiTaskPriority();
    updatePairButton();
    updateStatusLed();
#if ADAPT_ESP32_PORTAL
    servicePortalState();
#if ADAPT_ESP32_RP2040_UPDATE
    serviceRecoveryPortal();
#endif
#endif
#if ADAPT_ESP32_SELF_UPDATE
    const uint32_t healthNowMs =
        xTaskGetTickCount() * portTICK_PERIOD_MS;
    const uint32_t peerTransactionAtMs =
        lastSpiTransactionAtMs;
    // Clocking alone is only the fallback for an RP2040 that predates
    // heartbeats; a heartbeat peer must prove it accepts our packets.
    const bool legacySpiClockFresh =
        peerTransactionAtMs != 0 &&
        static_cast<uint32_t>(
            healthNowMs - peerTransactionAtMs) <=
            kSpiPeerHealthMaxAgeMs;
    portENTER_CRITICAL(&linkHealthMux);
    const bool rp2040SpiHealthy = adapt_link::peerHealthy(
        linkHealth, healthNowMs, legacySpiClockFresh);
    portEXIT_CRITICAL(&linkHealthMux);
    if (firmwareNoticeAckRequested) {
      firmwareNoticeAckRequested = false;
      (void)adaptEsp32UpdateAcknowledgeRollbackNotice();
    }
    const ReflexBtEsp32Status btHealthStatus =
        reflex_bt_esp32_status();
#if defined(ADAPT_ESP32_TEST_NEVER_BT_READY)
    const bool bluetoothHealthy = false;
#elif defined(ADAPT_BLUERETRO_BRIDGE)
    // The saved-LAN portal deliberately suspends Bluetooth input before
    // enabling Wi-Fi. A completed suspension proves that the HCI control path
    // is responsive even though config-ready may be temporarily false. Do not
    // roll back an otherwise healthy OTA image merely because its updater is
    // being reached through that intentional radio state.
    const bool bluetoothInputHealthy =
        btHealthStatus.ready ||
        (btHealthStatus.input_suspended &&
         !btHealthStatus.input_suspend_transitioning);
    const bool bluetoothHealthy =
        reflex_bt_esp32_output_enabled()
            ? adapt_bt_output_ready()
            : bluetoothInputHealthy;
#else
    const bool bluetoothHealthy = btHealthStatus.ready;
#endif
    adaptEsp32UpdateService(
        rp2040SpiHealthy, bluetoothHealthy);
#else
    (void)spiReady;
#endif
    // One scheduler tick is intentional. With the default 100 Hz FreeRTOS
    // tick, pdMS_TO_TICKS(1) truncates to zero and starves IDLE0 until the
    // task watchdog resets the Bluetooth bridge.
    vTaskDelay(1);
  }
}
