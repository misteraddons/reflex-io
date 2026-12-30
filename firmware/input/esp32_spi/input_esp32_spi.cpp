#include "Input_Esp32Spi.h"

#ifdef ENABLE_INPUT_ESP32_SPI

#include <SPI.h>
#if defined(ARDUINO_ARCH_RP2040) && !defined(ARDUINO_ARCH_MBED)
#include <hardware/watchdog.h>
#endif

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "../../core/controller_state.h"
#if defined(ADAPT_FEATURE_BT_AUTO_SLEEP)
#include "../../core/controller_settings_state.h"
#endif
#include "../../core/bluetooth_pairing_runtime.h"
#include "../../core/controller_feedback_config.h"
#include "../../core/esp32_rp2040_update.h"
#include "../../core/management_report_bridge.h"
#include "../../core/rp2040_update_rollback.h"
#include "../usb_host/input_usb/input_usb.h"
#include "../../platform/runtime/rp2040_crash_telemetry.h"
#include "esp32_service_uart.h"
#include "esp32_spi_link_recovery.h"
#include "esp32_spi_protocol.h"
#include "esp32_spi_sony_association_bridge.h"
#include "esp32_spi_ps4_signer_transport.h"
#include "esp32_spi_sony_touch_decode.h"
#include "../runtime/input_frame_runtime.h"

#ifndef PIN_ESP32_SPI_MISO
  #define PIN_ESP32_SPI_MISO 20
#endif
#ifndef PIN_ESP32_SPI_CS
  #define PIN_ESP32_SPI_CS 21
#endif
#ifndef PIN_ESP32_SPI_SCK
  #define PIN_ESP32_SPI_SCK 22
#endif
#ifndef PIN_ESP32_SPI_MOSI
  #define PIN_ESP32_SPI_MOSI 23
#endif
#ifndef PIN_ESP32_SPI_READY
  #define PIN_ESP32_SPI_READY 255
#endif
#ifndef ESP32_SPI_CLOCK_HZ
  #define ESP32_SPI_CLOCK_HZ 1000000
#endif
#ifndef PIN_ESP32_SPI_READY_ACTIVE_LOW
  #define PIN_ESP32_SPI_READY_ACTIVE_LOW 0
#endif

namespace {

constexpr uint8_t kNoReadyPin = 255;
constexpr uint32_t kBridgeStaleTimeoutMs = 250;
constexpr uint32_t kReadyAcquireWaitUs = 150;
constexpr uint32_t kReadyReleaseTimeoutUs = 2000;
constexpr uint8_t kControlRepeatCount = 8;
constexpr uint8_t kPersistenceTransportMaxAttempts = 3;
constexpr uint32_t kPersistenceAckTimeoutMs = 1000;
constexpr uint32_t kPersistenceTransportRetryMs = 200;
constexpr uint32_t kActiveRumbleRefreshMs = 40;
constexpr uint32_t kPortalRpcMinIntervalUs = 10000;
constexpr uint32_t kNormalPollIntervalUs = 1000;
constexpr uint32_t kPortalIdlePollIntervalUs = 10000;
constexpr uint32_t kSpiLinkBenchmarkDefaultSamples = 1000;
constexpr uint32_t kSpiLinkBenchmarkMaxSamples = 10000;
constexpr uint32_t kSpiLinkBenchmarkProbeTimeoutUs = 20000;
constexpr uint32_t kSpiLinkBenchmarkHistogramBinUs = 200;
constexpr size_t kSpiLinkBenchmarkHistogramBins = 128;

enum class SpiLinkBenchmarkStopReason : uint8_t {
  None,
  Complete,
  Command,
  LinkLost,
  RadioConflict,
  BaselineTimeout,
};

struct SpiLinkBenchmarkState {
  bool running;
  bool baseline_synchronized;
  bool awaiting_ack;
  uint8_t pending_sequence;
  uint8_t last_observed_sequence;
  SpiLinkBenchmarkStopReason stop_reason;
  uint32_t target_samples;
  uint32_t sent_samples;
  uint32_t acknowledged_samples;
  uint32_t timeout_samples;
  uint32_t mismatch_samples;
  uint32_t staged_at_us;
  uint32_t started_at_ms;
  uint32_t stopped_at_ms;
  uint32_t minimum_rtt_us;
  uint32_t maximum_rtt_us;
  uint64_t total_rtt_us;
  uint32_t histogram[kSpiLinkBenchmarkHistogramBins];
  uint32_t baseline_valid_packets;
  uint32_t baseline_attempt_packets;
  uint32_t baseline_invalid_packets;
  uint32_t histogram_overflow_samples;
  uint32_t baseline_ready_misses;
  uint32_t baseline_release_timeouts;
};
SpiLinkBenchmarkState spiLinkBenchmark{};

bool bridgeSeen = false;
bool readyReleasePending = false;
uint8_t lastSequence = 0;
uint32_t lastValidAtMs = 0;
uint8_t lastBridgeFlags = 0;
uint8_t lastPlayerCount = 0;
uint32_t packetAttemptCount = 0;
uint32_t validPacketCount = 0;
uint32_t invalidPacketCount = 0;
uint32_t readyReleaseTimeoutCount = 0;
uint32_t readyMissCount = 0;
uint32_t readyAcquireCatchCount = 0;
uint32_t lastReadyAcquireUs = 0;
uint32_t maxReadyAcquireUs = 0;
uint32_t lastTransferUs = 0;
uint32_t maxTransferUs = 0;
uint32_t lastReadyReleaseUs = 0;
uint32_t maxReadyReleaseUs = 0;
uint32_t lastTransactionStartUs = 0;
uint32_t maxTransactionStartGapUs = 0;
bool transactionStartSeen = false;
uint32_t rpUpdateResponseMagicCount = 0;
uint32_t rpUpdateResponseValidCount = 0;
uint32_t rpUpdateResponseInvalidCount = 0;
uint8_t lastRpUpdateResponseStatus = 0;
uint16_t lastRpUpdateResponseSession = 0;
uint32_t controlSendCount = 0;
Esp32SpiControlPacket pendingControl{};
uint8_t pendingControlRepeats = 0;
#if defined(ADAPT_FEATURE_NATIVE_PS3_OUTPUT) && defined(ADAPT_CAP_MULTI_SOURCE_CONTROLLER_INPUT)
constexpr uint32_t kPs3DisconnectLifetimeMs = 120;
Esp32SpiControlPacket deferredPadDisconnect{};
uint32_t deferredPadDisconnectAtMs = 0;
uint32_t queuedPadDisconnectAtMs = 0;
uint16_t padDisconnectToken = 0;
#endif
bool deferredForgetBonds = false;
bool deferredForgetWifi = false;
bool pairingControlEnabled = false;
bool pairingStateReconcilePending = true;
uint8_t lastConnectedMask = 0;
uint8_t pairingBaselineMask = 0;
uint8_t lastBondCount = 0;
uint8_t lastSelectedBondIndex = 0;
uint8_t lastSelectedBondAddr[6] = {};
bool lastPortalSupported = false;
bool lastRpUpdateSupported = false;
bool lastPortalActive = false;
bool lastPortalBlocked = false;
bool lastWifiConfigured = false;
uint8_t lastTouchWireFlags = 0;
// ESP32_SPI_WIRE_EXT_* bits from the extended trailer (new ESP32 images).
uint8_t lastEsp32ExtStatus = 0;
// The user cleared the ESP32 rollback notice here; resend the ack until the
// ESP32 stops publishing it.
bool esp32NoticeAckLatched = false;
uint8_t esp32NoticeAckSends = 0;
uint32_t esp32NoticeAckAtMs = 0;
constexpr uint8_t kEsp32NoticeAckMaxSends = 5;
constexpr uint32_t kEsp32NoticeAckRetryMs = 1000;
Esp32LinkRecoveryState linkRecovery{};
// An ESP32 OTA (upload, verify, apply and restart) reports FWUP; wait this
// long after the last such packet before treating silence as a hang.
constexpr uint32_t kEsp32OtaRecoveryHoldMs = 20000;
bool esp32OtaActiveSeen = false;
uint32_t lastEsp32OtaActiveAtMs = 0;
uint8_t lastPortalDisplayToken[6] = {};
bool lastLocalBdAddrValid = false;
uint8_t lastLocalBdAddr[6] = {};
bool ds3AutoPairQueued = false;
bool ds3AutoPairArmed = false;
uint8_t ds3AutoPairAddress[6] = {};
uint8_t lastControllerType[ESP32_SPI_BRIDGE_MAX_PLAYERS] = {};
uint8_t lastJoyconSide[ESP32_SPI_BRIDGE_MAX_PLAYERS] = {};
uint8_t lastBatteryPercent[ESP32_SPI_BRIDGE_MAX_PLAYERS] = {};
uint8_t lastIdentityAddr[ESP32_SPI_BRIDGE_MAX_PLAYERS][6] = {};
uint8_t sourceLogicalPlayer[ESP32_SPI_BRIDGE_MAX_PLAYERS] = {0, 1, 2, 3};
Esp32SpiControlPacket lastFeedback[ESP32_SPI_BRIDGE_MAX_PLAYERS] = {};
uint32_t lastFeedbackQueuedMs[ESP32_SPI_BRIDGE_MAX_PLAYERS] = {};
Esp32SpiPortalResponse portalResponse{};
uint8_t lastPortalRequestSequence = 0;
bool portalRequestHandled = false;
Esp32SpiPortalRequest pendingPortalRequest{};
bool portalRequestPending = false;
bool portalRpcServiceSeen = false;
uint32_t lastPortalRpcServiceUs = 0;
bool spiInitialized = false;
bool playerLimitControlPending = false;
bool btOutputRequested = false;
uint8_t btOutputRequestedPersona = ESP32_SPI_BT_OUTPUT_PERSONA_REFLEX;
Esp32SpiBtOutputFrame btOutputFrame{};
Esp32SpiSonyAssociationPacket sonyAssociationPacket{};
uint8_t sonyAssociationRepeats = 0;
uint8_t sonyAssociationSequence = 0;
uint8_t sonyAssociationStatus = ESP32_SPI_PERSISTENCE_STATUS_NONE;
uint8_t sonyAssociationAttempts = 0;
bool sonyAssociationAwaitingAck = false;
bool sonyAssociationPendingSeen = false;
uint32_t sonyAssociationDeadlineMs = 0;
uint32_t sonyAssociationRetryAtMs = 0;
uint8_t btOutputForgetToken = 0;
uint8_t btOutputForgetStatus = ESP32_SPI_PERSISTENCE_STATUS_NONE;
uint8_t btOutputForgetAttempts = 0;
bool btOutputForgetActive = false;
bool btOutputForgetAllBonds = false;
bool btOutputForgetAwaitingAck = false;
bool btOutputForgetPendingSeen = false;
uint32_t btOutputForgetDeadlineMs = 0;
uint32_t btOutputForgetRetryAtMs = 0;
uint8_t wifiForgetToken = 0;
uint8_t wifiForgetStatus = ESP32_SPI_PERSISTENCE_STATUS_NONE;
uint8_t wifiForgetAttempts = 0;
bool wifiForgetActive = false;
bool wifiForgetAwaitingAck = false;
bool wifiForgetPendingSeen = false;
uint32_t wifiForgetDeadlineMs = 0;
uint32_t wifiForgetRetryAtMs = 0;
Esp32SpiPersistenceResult lastRemotePersistenceResult{};
bool remotePersistenceSnapshotSeen = false;
uint8_t remotePersistenceStableSamples = 0;
bool lastBtOutputStatusValid = false;
bool lastBtOutputReady = false;
bool lastBtOutputAdvertising = false;
bool lastBtOutputEncrypted = false;
bool lastBtOutputBonded = false;
bool lastBtOutputNotifyEnabled = false;
uint8_t lastBtOutputRumbleLeft = 0;
uint8_t lastBtOutputRumbleRight = 0;
uint8_t lastBtOutputPeerAddr[6] = {};
Esp32SpiBtOutputDiagnostics lastBtOutputDiagnostics{};
bool lastBtOutputDiagnosticsValid = false;
Esp32SpiBtOutputRadioDiagnostics lastBtOutputRadioDiagnostics{};
bool lastBtOutputRadioDiagnosticsValid = false;
uint8_t lastBtOutputRadioSampleSequence = 0;
uint32_t lastBtOutputRadioSampleAtMs = 0;

Esp32SpiPs4SignerTransport ps4Signer{};
uint8_t nextPs4SignerSequence = 0;

void clearPs4SignerSensitiveState() {
  const uint8_t sequence = ps4Signer.sequence;
  memset(&ps4Signer, 0, sizeof(ps4Signer));
  ps4Signer.sequence = sequence;
}

uint16_t crc16CcittFalse(const uint8_t* data, size_t length) {
  uint16_t crc = 0xFFFFu;
  for (size_t i = 0; i < length; ++i) {
    crc ^= (uint16_t)data[i] << 8;
    for (uint8_t bit = 0; bit < 8; ++bit) {
      if (crc & 0x8000u) {
        crc = (crc << 1) ^ 0x1021u;
      } else {
        crc <<= 1;
      }
    }
  }
  return crc;
}

bool buildPs4SignerRequest(Esp32SpiPs4SignRequest& request) {
  return esp32SpiPs4SignerBuildRequest(
      ps4Signer, request, millis(), crc16CcittFalse);
}

bool handlePs4SignerResponse(const uint8_t* rxBytes) {
  return esp32SpiPs4SignerHandleResponse(ps4Signer, rxBytes, crc16CcittFalse);
}

const char* spiLinkBenchmarkStopReasonName(
    SpiLinkBenchmarkStopReason reason) {
  switch (reason) {
    case SpiLinkBenchmarkStopReason::Complete: return "COMPLETE";
    case SpiLinkBenchmarkStopReason::Command: return "COMMAND";
    case SpiLinkBenchmarkStopReason::LinkLost: return "LINK_LOST";
    case SpiLinkBenchmarkStopReason::RadioConflict: return "RADIO_CONFLICT";
    case SpiLinkBenchmarkStopReason::BaselineTimeout: return "BASELINE_TIMEOUT";
    case SpiLinkBenchmarkStopReason::None:
    default: return "NONE";
  }
}

bool spiLinkBenchmarkRadioBusy() {
  return lastPortalActive || portalRequestPending ||
      pendingControlRepeats != 0 ||
      (lastBridgeFlags &
       (ESP32_SPI_BRIDGE_FLAG_PAIRING_ENABLED |
        ESP32_SPI_BRIDGE_FLAG_SCANNING |
        ESP32_SPI_BRIDGE_FLAG_PORTAL_REQUEST |
        ESP32_SPI_BRIDGE_FLAG_DS3_PAIRING_ARMED |
        ESP32_SPI_BRIDGE_FLAG_BT_OUTPUT_CONNECTED)) != 0;
}

SpiLinkBenchmarkStopReason spiLinkBenchmarkRuntimeStopReason() {
  if (!spiInitialized || !bridgeSeen ||
      static_cast<uint32_t>(millis() - lastValidAtMs) >= kBridgeStaleTimeoutMs ||
      !btOutputRequested ||
      (lastBridgeFlags & ESP32_SPI_BRIDGE_FLAG_BT_OUTPUT_ACTIVE) == 0 ||
      !lastBtOutputStatusValid || !lastBtOutputDiagnosticsValid ||
      btOutputFrame.magic != ESP32_SPI_BT_OUTPUT_FRAME_MAGIC) {
    return SpiLinkBenchmarkStopReason::LinkLost;
  }
  if (esp32Rp2040UpdateActive() || spiLinkBenchmarkRadioBusy()) {
    return SpiLinkBenchmarkStopReason::RadioConflict;
  }
  return SpiLinkBenchmarkStopReason::None;
}

void finishSpiLinkBenchmark(SpiLinkBenchmarkStopReason reason) {
  if (!spiLinkBenchmark.running) return;
  spiLinkBenchmark.running = false;
  spiLinkBenchmark.awaiting_ack = false;
  spiLinkBenchmark.stop_reason = reason;
  spiLinkBenchmark.stopped_at_ms = millis();
}

void serviceSpiLinkBenchmarkLifecycle() {
  if (!spiLinkBenchmark.running) return;
  const SpiLinkBenchmarkStopReason stopReason =
      spiLinkBenchmarkRuntimeStopReason();
  if (stopReason != SpiLinkBenchmarkStopReason::None) {
    finishSpiLinkBenchmark(stopReason);
  }
}

void recordSpiLinkBenchmarkRtt(uint32_t rttUs) {
  if (spiLinkBenchmark.acknowledged_samples == 0 ||
      rttUs < spiLinkBenchmark.minimum_rtt_us) {
    spiLinkBenchmark.minimum_rtt_us = rttUs;
  }
  if (rttUs > spiLinkBenchmark.maximum_rtt_us) {
    spiLinkBenchmark.maximum_rtt_us = rttUs;
  }
  spiLinkBenchmark.total_rtt_us += rttUs;
  size_t bin = rttUs / kSpiLinkBenchmarkHistogramBinUs;
  if (bin >= kSpiLinkBenchmarkHistogramBins) {
    spiLinkBenchmark.histogram_overflow_samples++;
    bin = kSpiLinkBenchmarkHistogramBins - 1u;
  }
  spiLinkBenchmark.histogram[bin]++;
}

uint32_t spiLinkBenchmarkPercentileUs(uint8_t percentile) {
  if (spiLinkBenchmark.acknowledged_samples == 0) return 0;
  const uint32_t rank =
      (spiLinkBenchmark.acknowledged_samples * percentile + 99u) / 100u;
  uint32_t cumulative = 0;
  for (size_t index = 0; index < kSpiLinkBenchmarkHistogramBins; ++index) {
    cumulative += spiLinkBenchmark.histogram[index];
    if (cumulative >= rank) {
      return static_cast<uint32_t>(index + 1u) *
          kSpiLinkBenchmarkHistogramBinUs;
    }
  }
  return kSpiLinkBenchmarkHistogramBins *
      kSpiLinkBenchmarkHistogramBinUs;
}

void observeSpiLinkBenchmarkAck(uint8_t sequence) {
  if (!spiLinkBenchmark.running ||
      sequence == spiLinkBenchmark.last_observed_sequence) {
    return;
  }
  spiLinkBenchmark.last_observed_sequence = sequence;
  if (!spiLinkBenchmark.baseline_synchronized) {
    return;
  }

  if (!spiLinkBenchmark.awaiting_ack ||
      sequence != spiLinkBenchmark.pending_sequence) {
    spiLinkBenchmark.mismatch_samples++;
    return;
  }

  const uint32_t rttUs =
      static_cast<uint32_t>(micros() - spiLinkBenchmark.staged_at_us);
  recordSpiLinkBenchmarkRtt(rttUs);
  spiLinkBenchmark.acknowledged_samples++;
  spiLinkBenchmark.awaiting_ack = false;
  if (spiLinkBenchmark.sent_samples >= spiLinkBenchmark.target_samples) {
    finishSpiLinkBenchmark(SpiLinkBenchmarkStopReason::Complete);
  }
}

void serviceSpiLinkBenchmarkBeforeTransfer() {
  if (!spiLinkBenchmark.running) return;
  serviceSpiLinkBenchmarkLifecycle();
  if (!spiLinkBenchmark.running) return;

  const uint32_t nowUs = micros();
  if (!spiLinkBenchmark.baseline_synchronized) {
    if (lastBtOutputDiagnostics.last_frame_sequence ==
        btOutputFrame.sequence) {
      spiLinkBenchmark.baseline_synchronized = true;
      spiLinkBenchmark.last_observed_sequence =
          lastBtOutputDiagnostics.last_frame_sequence;
    } else if (static_cast<uint32_t>(
                   nowUs - spiLinkBenchmark.staged_at_us) >=
               kSpiLinkBenchmarkProbeTimeoutUs) {
      finishSpiLinkBenchmark(SpiLinkBenchmarkStopReason::BaselineTimeout);
    }
    return;
  }

  if (spiLinkBenchmark.awaiting_ack) {
    if (static_cast<uint32_t>(nowUs - spiLinkBenchmark.staged_at_us) <
        kSpiLinkBenchmarkProbeTimeoutUs) {
      return;
    }
    spiLinkBenchmark.timeout_samples++;
    spiLinkBenchmark.awaiting_ack = false;
  }
  if (spiLinkBenchmark.sent_samples >= spiLinkBenchmark.target_samples) {
    finishSpiLinkBenchmark(SpiLinkBenchmarkStopReason::Complete);
    return;
  }

  uint8_t nextSequence =
      static_cast<uint8_t>(spiLinkBenchmark.pending_sequence + 1u);
  if (nextSequence == 0) nextSequence = 1;
  spiLinkBenchmark.pending_sequence = nextSequence;
  btOutputFrame.sequence = nextSequence;
  btOutputFrame.crc16 = crc16CcittFalse(
      reinterpret_cast<const uint8_t*>(&btOutputFrame),
      sizeof(btOutputFrame) - sizeof(btOutputFrame.crc16));
  spiLinkBenchmark.staged_at_us = nowUs;
  spiLinkBenchmark.sent_samples++;
  spiLinkBenchmark.awaiting_ack = true;
}
bool readyPinPresent() {
  return PIN_ESP32_SPI_READY != kNoReadyPin;
}

bool bridgeReadyToRead() {
  if (!readyPinPresent()) {
    return true;
  }
  const bool asserted = digitalRead(PIN_ESP32_SPI_READY) != LOW;
  return PIN_ESP32_SPI_READY_ACTIVE_LOW ? !asserted : asserted;
}

bool waitForBridgeReadyAssert() {
  if (bridgeReadyToRead()) {
    lastReadyAcquireUs = 0;
    return true;
  }
  // Once a bridge has gone stale, do not spend 15% of every poll waiting for
  // absent hardware. During an active link, however, a short wait absorbs the
  // ESP32 DMA task's occasional late re-arm without skipping a full 1 ms slot.
  if (!bridgeSeen ||
      static_cast<uint32_t>(millis() - lastValidAtMs) >=
          kBridgeStaleTimeoutMs) {
    lastReadyAcquireUs = 0;
    return false;
  }
  const uint32_t startedAtUs = micros();
  while (!bridgeReadyToRead()) {
    const uint32_t elapsedUs = static_cast<uint32_t>(micros() - startedAtUs);
    if (elapsedUs >= kReadyAcquireWaitUs) {
      lastReadyAcquireUs = elapsedUs;
      if (elapsedUs > maxReadyAcquireUs) maxReadyAcquireUs = elapsedUs;
      return false;
    }
    tight_loop_contents();
  }
  lastReadyAcquireUs = static_cast<uint32_t>(micros() - startedAtUs);
  if (lastReadyAcquireUs > maxReadyAcquireUs) {
    maxReadyAcquireUs = lastReadyAcquireUs;
  }
  readyAcquireCatchCount++;
  return true;
}

void waitForBridgeReadyRelease() {
  if (!readyPinPresent()) return;
  readyReleasePending = true;
  const uint32_t startedAtUs = micros();
  while (bridgeReadyToRead()) {
    const uint32_t elapsedUs = static_cast<uint32_t>(micros() - startedAtUs);
    if (elapsedUs >= kReadyReleaseTimeoutUs) {
      lastReadyReleaseUs = elapsedUs;
      if (elapsedUs > maxReadyReleaseUs) {
        maxReadyReleaseUs = elapsedUs;
      }
      readyReleaseTimeoutCount++;
      // Do not make one missed READY-low phase permanent. After this bounded
      // wait, an asserted line is either the still-queued transaction or a new
      // transaction whose short inactive phase was missed. Let the next poll
      // clock it; CRC validation rejects a genuinely stale/partial response.
      readyReleasePending = false;
      return;
    }
    tight_loop_contents();
  }
  lastReadyReleaseUs = static_cast<uint32_t>(micros() - startedAtUs);
  if (lastReadyReleaseUs > maxReadyReleaseUs) {
    maxReadyReleaseUs = lastReadyReleaseUs;
  }
  readyReleasePending = false;
}

// Bounded blocking waits (Factory Reset's ESP32 erase steps run up to 5 s
// each) outlast the 4 s runtime watchdog. Each 1 ms step feeds it; millis()
// still bounds every loop by its timeout.
void esp32SpiBlockingWaitStep() {
#if defined(ARDUINO_ARCH_RP2040) && !defined(ARDUINO_ARCH_MBED)
  watchdog_update();
#endif
  delay(1);
}

void queueControlPacket(uint8_t command, uint8_t value) {
  pendingControl = {};
  pendingControl.command = command;
  pendingControl.value = value;
  pendingControlRepeats = kControlRepeatCount;
}

bool destructiveControlPending() {
  return deferredForgetBonds || deferredForgetWifi ||
         (pendingControlRepeats != 0 &&
          (pendingControl.command == ESP32_SPI_CONTROL_FORGET_BONDS ||
           pendingControl.command == ESP32_SPI_CONTROL_FORGET_WIFI));
}

void queueDeferredDestructiveControl() {
  if (pendingControlRepeats != 0) {
    return;
  }
  if (deferredForgetBonds) {
    deferredForgetBonds = false;
    queueControlPacket(ESP32_SPI_CONTROL_FORGET_BONDS, 1);
    return;
  }
  if (deferredForgetWifi) {
    deferredForgetWifi = false;
    queueControlPacket(ESP32_SPI_CONTROL_FORGET_WIFI, 1);
  }
}

void finalizeControlPacket(Esp32SpiControlPacket& control) {
  control.magic = ESP32_SPI_CONTROL_MAGIC;
  control.version = ESP32_SPI_BRIDGE_VERSION;
  control.crc16 = crc16CcittFalse(
      reinterpret_cast<const uint8_t*>(&control),
      sizeof(control) - sizeof(control.crc16));
}

bool persistenceDeadlineReached(uint32_t now, uint32_t deadline) {
  return deadline == 0 || static_cast<int32_t>(now - deadline) >= 0;
}

void recordRemotePersistenceResult(
    const Esp32SpiPersistenceResult& result) {
  const bool same = remotePersistenceSnapshotSeen &&
      lastRemotePersistenceResult.sequence == result.sequence &&
      lastRemotePersistenceResult.operation_status ==
          result.operation_status;
  lastRemotePersistenceResult = result;
  remotePersistenceSnapshotSeen = true;
  remotePersistenceStableSamples = same
      ? (remotePersistenceStableSamples == UINT8_MAX
             ? UINT8_MAX
             : static_cast<uint8_t>(remotePersistenceStableSamples + 1u))
      : 1;
}

uint8_t nextPersistenceSequence(
    uint8_t current, uint8_t maximum, uint8_t operation) {
  if (!remotePersistenceSnapshotSeen ||
      remotePersistenceStableSamples < 2) return 0;
  return esp32SpiNextPersistenceSequence(
      current, maximum, operation,
      esp32SpiPersistenceOperation(
          lastRemotePersistenceResult.operation_status),
      lastRemotePersistenceResult.sequence);
}
bool durablePersistenceSupported() {
  return (lastTouchWireFlags &
          ESP32_SPI_WIRE_CAP_DURABLE_PERSISTENCE) != 0;
}


void queueBtOutputForgetControl() {
  queueControlPacket(
      ESP32_SPI_CONTROL_FORGET_BT_OUTPUT_BOND,
      btOutputForgetAllBonds
          ? ESP32_SPI_BT_OUTPUT_FORGET_ALL_BONDS : 0);
  pendingControl.reserved = btOutputForgetToken;
}

void queueWifiForgetControl() {
  queueControlPacket(ESP32_SPI_CONTROL_FORGET_WIFI, 1);
  pendingControl.reserved = wifiForgetToken;
}

void failSonyAssociationTransport() {
  sonyAssociationStatus = ESP32_SPI_PERSISTENCE_STATUS_FAILED;
  sonyAssociationPacket = {};
  sonyAssociationRepeats = 0;
  sonyAssociationAwaitingAck = false;
  sonyAssociationPendingSeen = false;
  sonyAssociationDeadlineMs = 0;
  sonyAssociationRetryAtMs = 0;
}

void cancelSonyAssociationTransport() {
  // Factory Reset owns the persistence channel from this point forward. Drop
  // every staged/retry copy so no stale USB association can follow the
  // all-bonds control packet and repopulate ESP32 storage after its erase.
  sonyAssociationPacket = {};
  sonyAssociationRepeats = 0;
  sonyAssociationStatus = ESP32_SPI_PERSISTENCE_STATUS_NONE;
  sonyAssociationAttempts = 0;
  sonyAssociationAwaitingAck = false;
  sonyAssociationPendingSeen = false;
  sonyAssociationDeadlineMs = 0;
  sonyAssociationRetryAtMs = 0;
}

void failBtOutputForgetTransport() {
  btOutputForgetStatus = ESP32_SPI_PERSISTENCE_STATUS_FAILED;
  btOutputForgetActive = false;
  btOutputForgetAwaitingAck = false;
  btOutputForgetPendingSeen = false;
  btOutputForgetDeadlineMs = 0;
  btOutputForgetRetryAtMs = 0;
}

void failWifiForgetTransport() {
  wifiForgetStatus = ESP32_SPI_PERSISTENCE_STATUS_FAILED;
  wifiForgetActive = false;
  wifiForgetAwaitingAck = false;
  wifiForgetPendingSeen = false;
  wifiForgetDeadlineMs = 0;
  wifiForgetRetryAtMs = 0;
}

void servicePersistenceTransportRetries() {
  const uint32_t now = millis();
  if (sonyAssociationPacket.magic ==
          ESP32_SPI_SONY_ASSOCIATION_MAGIC &&
      sonyAssociationStatus == ESP32_SPI_PERSISTENCE_STATUS_PENDING) {
    if (sonyAssociationAwaitingAck && sonyAssociationRepeats == 0 &&
        persistenceDeadlineReached(now, sonyAssociationDeadlineMs)) {
      sonyAssociationAwaitingAck = false;
      sonyAssociationPendingSeen = false;
      sonyAssociationDeadlineMs = 0;
      if (sonyAssociationAttempts >= kPersistenceTransportMaxAttempts) {
        failSonyAssociationTransport();
      } else {
        sonyAssociationRetryAtMs =
            now + kPersistenceTransportRetryMs;
      }
    }
    if (!sonyAssociationAwaitingAck &&
        sonyAssociationPacket.magic ==
            ESP32_SPI_SONY_ASSOCIATION_MAGIC &&
        sonyAssociationAttempts < kPersistenceTransportMaxAttempts &&
        persistenceDeadlineReached(now, sonyAssociationRetryAtMs)) {
      ++sonyAssociationAttempts;
      sonyAssociationRepeats = kControlRepeatCount;
      sonyAssociationAwaitingAck = true;
      sonyAssociationDeadlineMs = now + kPersistenceAckTimeoutMs;
      sonyAssociationRetryAtMs = 0;
    }
  }

  if (btOutputForgetActive &&
      btOutputForgetStatus == ESP32_SPI_PERSISTENCE_STATUS_PENDING) {
    if (btOutputForgetAwaitingAck && pendingControlRepeats == 0 &&
        persistenceDeadlineReached(now, btOutputForgetDeadlineMs)) {
      btOutputForgetAwaitingAck = false;
      btOutputForgetPendingSeen = false;
      btOutputForgetDeadlineMs = 0;
      if (btOutputForgetAttempts >= kPersistenceTransportMaxAttempts) {
        failBtOutputForgetTransport();
      } else {
        btOutputForgetRetryAtMs =
            now + kPersistenceTransportRetryMs;
      }
    }
    if (!btOutputForgetAwaitingAck && btOutputForgetActive &&
        btOutputForgetAttempts < kPersistenceTransportMaxAttempts &&
        pendingControlRepeats == 0 &&
        persistenceDeadlineReached(now, btOutputForgetRetryAtMs)) {
      ++btOutputForgetAttempts;
      queueBtOutputForgetControl();
      btOutputForgetAwaitingAck = true;
      btOutputForgetDeadlineMs = now + kPersistenceAckTimeoutMs;
      btOutputForgetRetryAtMs = 0;
    }
  }

  if (wifiForgetActive &&
      wifiForgetStatus == ESP32_SPI_PERSISTENCE_STATUS_PENDING) {
    if (wifiForgetAwaitingAck && pendingControlRepeats == 0 &&
        persistenceDeadlineReached(now, wifiForgetDeadlineMs)) {
      wifiForgetAwaitingAck = false;
      wifiForgetPendingSeen = false;
      wifiForgetDeadlineMs = 0;
      if (wifiForgetAttempts >= kPersistenceTransportMaxAttempts) {
        failWifiForgetTransport();
      } else {
        wifiForgetRetryAtMs = now + kPersistenceTransportRetryMs;
      }
    }
    if (!wifiForgetAwaitingAck && wifiForgetActive &&
        wifiForgetAttempts < kPersistenceTransportMaxAttempts &&
        pendingControlRepeats == 0 &&
        persistenceDeadlineReached(now, wifiForgetRetryAtMs)) {
      ++wifiForgetAttempts;
      queueWifiForgetControl();
      wifiForgetAwaitingAck = true;
      wifiForgetDeadlineMs = now + kPersistenceAckTimeoutMs;
      wifiForgetRetryAtMs = 0;
    }
  }
}

void applyPersistenceResult(const Esp32SpiPersistenceResult& result) {
  const uint8_t operation =
      esp32SpiPersistenceOperation(result.operation_status);
  const uint8_t status =
      esp32SpiPersistenceStatus(result.operation_status);
  // RBOS has no explicit NONE operation bit. Token zero plus status NONE is
  // nevertheless the same clean snapshot as the input-role all-zero overlay.
  if (result.sequence == 0 &&
      status == ESP32_SPI_PERSISTENCE_STATUS_NONE) {
    recordRemotePersistenceResult({});
    return;
  }
  if (result.sequence == 0 ||
      operation < ESP32_SPI_PERSISTENCE_OPERATION_SONY_ASSOCIATION ||
      operation > ESP32_SPI_PERSISTENCE_OPERATION_WIFI_FORGET ||
      status < ESP32_SPI_PERSISTENCE_STATUS_PENDING ||
      status > ESP32_SPI_PERSISTENCE_STATUS_FAILED) {
    return;
  }
  recordRemotePersistenceResult(result);

  const uint32_t now = millis();
  if (operation == ESP32_SPI_PERSISTENCE_OPERATION_SONY_ASSOCIATION &&
      sonyAssociationPacket.magic ==
          ESP32_SPI_SONY_ASSOCIATION_MAGIC &&
      result.sequence == sonyAssociationPacket.sequence &&
      sonyAssociationAwaitingAck) {
    if (status == ESP32_SPI_PERSISTENCE_STATUS_PENDING) {
      sonyAssociationPendingSeen = true;
      sonyAssociationDeadlineMs = now + kPersistenceAckTimeoutMs;
    } else if (!sonyAssociationPendingSeen) {
      // A retained terminal result may share this sequence after an
      // independent RP2040 restart. It is not authoritative until this
      // request's PENDING phase has crossed the wire.
      return;
    } else if (status == ESP32_SPI_PERSISTENCE_STATUS_SUCCESS) {
      sonyAssociationStatus = status;
      sonyAssociationPacket = {};
      sonyAssociationRepeats = 0;
      sonyAssociationAwaitingAck = false;
      sonyAssociationPendingSeen = false;
      sonyAssociationDeadlineMs = 0;
      sonyAssociationRetryAtMs = 0;
    } else if (status == ESP32_SPI_PERSISTENCE_STATUS_FAILED) {
      sonyAssociationAwaitingAck = false;
      sonyAssociationPendingSeen = false;
      sonyAssociationDeadlineMs = 0;
      if (sonyAssociationAttempts >= kPersistenceTransportMaxAttempts) {
        failSonyAssociationTransport();
      } else {
        sonyAssociationStatus = ESP32_SPI_PERSISTENCE_STATUS_PENDING;
        sonyAssociationRetryAtMs =
            now + kPersistenceTransportRetryMs;
      }
    }
    return;
  }

  if (operation == ESP32_SPI_PERSISTENCE_OPERATION_BT_OUTPUT_FORGET &&
      btOutputForgetActive &&
      result.sequence == btOutputForgetToken &&
      btOutputForgetAwaitingAck) {
    if (status == ESP32_SPI_PERSISTENCE_STATUS_PENDING) {
      btOutputForgetPendingSeen = true;
      btOutputForgetDeadlineMs = now + kPersistenceAckTimeoutMs;
    } else if (!btOutputForgetPendingSeen) {
      return;
    } else if (status == ESP32_SPI_PERSISTENCE_STATUS_SUCCESS) {
      btOutputForgetStatus = status;
      btOutputForgetActive = false;
      btOutputForgetAwaitingAck = false;
      btOutputForgetPendingSeen = false;
      btOutputForgetDeadlineMs = 0;
      btOutputForgetRetryAtMs = 0;
    } else if (status == ESP32_SPI_PERSISTENCE_STATUS_FAILED) {
      btOutputForgetAwaitingAck = false;
      btOutputForgetPendingSeen = false;
      btOutputForgetDeadlineMs = 0;
      if (btOutputForgetAttempts >= kPersistenceTransportMaxAttempts) {
        failBtOutputForgetTransport();
      } else {
        btOutputForgetStatus = ESP32_SPI_PERSISTENCE_STATUS_PENDING;
        btOutputForgetRetryAtMs =
            now + kPersistenceTransportRetryMs;
      }
    }
  }

  if (operation == ESP32_SPI_PERSISTENCE_OPERATION_WIFI_FORGET &&
      wifiForgetActive &&
      result.sequence == wifiForgetToken &&
      wifiForgetAwaitingAck) {
    if (status == ESP32_SPI_PERSISTENCE_STATUS_PENDING) {
      wifiForgetPendingSeen = true;
      wifiForgetDeadlineMs = now + kPersistenceAckTimeoutMs;
    } else if (!wifiForgetPendingSeen) {
      return;
    } else if (status == ESP32_SPI_PERSISTENCE_STATUS_SUCCESS) {
      wifiForgetStatus = status;
      wifiForgetActive = false;
      wifiForgetAwaitingAck = false;
      wifiForgetPendingSeen = false;
      wifiForgetDeadlineMs = 0;
      wifiForgetRetryAtMs = 0;
    } else if (status == ESP32_SPI_PERSISTENCE_STATUS_FAILED) {
      wifiForgetAwaitingAck = false;
      wifiForgetPendingSeen = false;
      wifiForgetDeadlineMs = 0;
      if (wifiForgetAttempts >= kPersistenceTransportMaxAttempts) {
        failWifiForgetTransport();
      } else {
        wifiForgetStatus = ESP32_SPI_PERSISTENCE_STATUS_PENDING;
        wifiForgetRetryAtMs = now + kPersistenceTransportRetryMs;
      }
    }
  }
}

void queueFeedbackPacket(uint8_t sourceSlot) {
  if (sourceSlot >= ESP32_SPI_BRIDGE_MAX_PLAYERS) return;
  if ((lastConnectedMask & (1u << sourceSlot)) == 0) return;
  const uint8_t logical = sourceLogicalPlayer[sourceSlot];
  // An explicit unassigned slot leaves the pad connected but requests LEDs off.
  const bool showPlayer = logical != CONTROLLER_FEEDBACK_NO_PLAYER;
  ControllerFeedbackColor color = showPlayer
      ? controllerFeedbackColorForPlayer(logical) : ControllerFeedbackColor{};
  uint8_t playerLeds = showPlayer ? controllerFeedbackPlayerLedMask(logical) : 0;
  if (lastControllerType[sourceSlot] == ESP32_SPI_CONTROLLER_DUALSENSE) {
    const uint8_t dualSensePolicy =
        controllerFeedbackDualSenseLedPolicy();
    if ((dualSensePolicy & DUALSENSE_LED_LIGHTBAR) == 0) {
      color = {0, 0, 0};
    }
    if ((dualSensePolicy & DUALSENSE_LED_PLAYER) == 0) {
      playerLeds = 0;
    }
  }
  Esp32SpiControlPacket feedback{};
  feedback.command = ESP32_SPI_CONTROL_SET_FEEDBACK;
  feedback.value = sourceSlot;
  feedback.slot = logical;
  feedback.rumble_left = rumble_left[sourceSlot];
  feedback.rumble_right = rumble_right[sourceSlot];
  feedback.led_r = color.r;
  feedback.led_g = color.g;
  feedback.led_b = color.b;
  feedback.player_leds = playerLeds;
  feedback.flags = ESP32_SPI_FEEDBACK_RUMBLE_VALID |
                   ESP32_SPI_FEEDBACK_LED_VALID;
  const bool changed =
      memcmp(&feedback.command, &lastFeedback[sourceSlot].command,
             offsetof(Esp32SpiControlPacket, crc16) -
                 offsetof(Esp32SpiControlPacket, command)) != 0;
  const bool activeRumble =
      feedback.rumble_left != 0 || feedback.rumble_right != 0;
  const uint32_t now = millis();
  if (!changed &&
      (!activeRumble ||
       now - lastFeedbackQueuedMs[sourceSlot] < kActiveRumbleRefreshMs)) {
    return;
  }
  lastFeedback[sourceSlot] = feedback;
  lastFeedbackQueuedMs[sourceSlot] = now;
  pendingControl = feedback;
  pendingControlRepeats = 2;
}

void queueChangedFeedback() {
  if (pendingControlRepeats != 0) return;
  static uint8_t nextSource = 0;
  for (uint8_t checked = 0; checked < ESP32_SPI_BRIDGE_MAX_PLAYERS; ++checked) {
    const uint8_t source = static_cast<uint8_t>(
        (nextSource + checked) % ESP32_SPI_BRIDGE_MAX_PLAYERS);
    const uint8_t before = pendingControlRepeats;
    queueFeedbackPacket(source);
    if (pendingControlRepeats != before) {
      nextSource = static_cast<uint8_t>((source + 1u) % ESP32_SPI_BRIDGE_MAX_PLAYERS);
      return;
    }
  }
}

bool queuedControlPending() {
  return pendingControl.command != ESP32_SPI_CONTROL_NONE &&
      pendingControlRepeats != 0;
}

// A queued command goes out now, unless an interleaved PS4 signer session
// needs this slot for its SIGNER_HOLD heartbeat.
bool sendQueuedControlNow() {
#if defined(ADAPT_FEATURE_NATIVE_PS3_OUTPUT) && defined(ADAPT_CAP_MULTI_SOURCE_CONTROLLER_INPUT)
  if (pendingControl.command == ESP32_SPI_CONTROL_DISCONNECT_PAD &&
      millis() - queuedPadDisconnectAtMs >= kPs3DisconnectLifetimeMs) return false;
#endif
  return queuedControlPending() &&
      !esp32SpiPs4SignerDefersControl(ps4Signer);
}

uint8_t heartbeatFlags() {
  uint8_t flags = ESP32_SPI_HEARTBEAT_ALL_BONDS;
  if (bridgeSeen &&
      static_cast<uint32_t>(millis() - lastValidAtMs) < kBridgeStaleTimeoutMs) {
    flags |= ESP32_SPI_HEARTBEAT_BRIDGE_FRESH;
  }
  if (esp32Rp2040UpdateActive()) flags |= ESP32_SPI_HEARTBEAT_RP2040_UPDATING;
  if (rp2040UpdateRollbackTrialActive()) {
    flags |= ESP32_SPI_HEARTBEAT_RP2040_TRIAL;
  }
  if (esp32SpiPs4SignerHoldActive(ps4Signer)) {
    flags |= ESP32_SPI_HEARTBEAT_SIGNER_HOLD;
  }
  return flags;
}

// A queued control command, or else a heartbeat. Earlier ESP32 images treat
// a CRC-valid NONE command as a no-op; new ones use it as link proof.
Esp32SpiControlPacket buildControlPacket() {
  Esp32SpiControlPacket control{};
  if (sendQueuedControlNow()) {
    control = pendingControl;
  } else {
    esp32SpiFillHeartbeat(control, lastSequence,
                          static_cast<uint8_t>(validPacketCount),
                          heartbeatFlags());
#if defined(ADAPT_FEATURE_BT_AUTO_SLEEP)
    control.rumble_left = ESP32_SPI_SLEEP_TAG | btAutoSleepMinutes;
#endif
  }
  finalizeControlPacket(control);
  return control;
}

bool validatePortalRequest(const Esp32SpiPortalRequest& request) {
  if (request.magic != ESP32_SPI_PORTAL_REQUEST_MAGIC ||
      request.version != ESP32_SPI_BRIDGE_VERSION ||
      request.length > ESP32_SPI_PORTAL_REPORT_SIZE) {
    return false;
  }
  const uint16_t actualCrc =
      crc16CcittFalse(reinterpret_cast<const uint8_t*>(&request),
                      sizeof(request) - sizeof(request.crc16));
  return actualCrc == request.crc16;
}

void finalizePortalResponse(Esp32SpiPortalResponse& response) {
  response.magic = ESP32_SPI_PORTAL_RESPONSE_MAGIC;
  response.version = ESP32_SPI_BRIDGE_VERSION;
  response.crc16 =
      crc16CcittFalse(reinterpret_cast<const uint8_t*>(&response),
                      sizeof(response) - sizeof(response.crc16));
}

void queuePortalRequest(const Esp32SpiBridgePacket& packet) {
  if ((packet.flags & ESP32_SPI_BRIDGE_FLAG_PORTAL_REQUEST) == 0) {
    portalRequestHandled = false;
    portalRequestPending = false;
    pendingPortalRequest = {};
    return;
  }

  Esp32SpiPortalRequest request{};
  memcpy(&request, packet.pads, sizeof(request));
  if (!validatePortalRequest(request)) {
    return;
  }
  if (portalRequestHandled &&
      request.sequence == lastPortalRequestSequence) {
    return;
  }

  if (portalRequestPending &&
      request.sequence == pendingPortalRequest.sequence) {
    return;
  }

  pendingPortalRequest = request;
  portalRequestPending = true;
}

void servicePortalRequest() {
  if (!portalRequestPending) {
    return;
  }

  const uint32_t nowUs = micros();
  if (portalRpcServiceSeen &&
      static_cast<uint32_t>(nowUs - lastPortalRpcServiceUs) <
          kPortalRpcMinIntervalUs) {
    return;
  }

  const Esp32SpiPortalRequest request = pendingPortalRequest;

  Esp32SpiPortalResponse response{};
  response.sequence = request.sequence;
  response.report_id = request.report_id;
  response.status = ESP32_SPI_PORTAL_STATUS_OK;

  switch (request.operation) {
    case ESP32_SPI_PORTAL_SET_REPORT:
      if (!adaptManagementSetReport(request.report_id, request.data,
                                    request.length)) {
        response.status = ESP32_SPI_PORTAL_STATUS_UNSUPPORTED;
      }
      break;

    case ESP32_SPI_PORTAL_GET_REPORT: {
      uint16_t responseLength = 0;
      if (!adaptManagementGetReport(request.report_id, response.data,
                                    ESP32_SPI_PORTAL_REPORT_SIZE,
                                    &responseLength)) {
        response.status = ESP32_SPI_PORTAL_STATUS_UNSUPPORTED;
      }
      response.length = static_cast<uint8_t>(responseLength);
      break;
    }

    default:
      response.status = ESP32_SPI_PORTAL_STATUS_UNSUPPORTED;
      break;
  }

  finalizePortalResponse(response);
  portalResponse = response;
  lastPortalRequestSequence = request.sequence;
  portalRequestHandled = true;
  portalRequestPending = false;
  pendingPortalRequest = {};
  // Measure from completion so even an expensive report handler is followed
  // by a full quiet interval before another synchronous WebHID operation.
  lastPortalRpcServiceUs = micros();
  portalRpcServiceSeen = true;
}

void clearBtOutputStatus() {
  lastBtOutputStatusValid = false;
  lastBtOutputReady = false;
  lastBtOutputAdvertising = false;
  lastBtOutputEncrypted = false;
  lastBtOutputBonded = false;
  lastBtOutputNotifyEnabled = false;
  lastBtOutputRumbleLeft = 0;
  lastBtOutputRumbleRight = 0;
  memset(lastBtOutputPeerAddr, 0, sizeof(lastBtOutputPeerAddr));
  lastBtOutputDiagnostics = {};
  lastBtOutputDiagnosticsValid = false;
  lastBtOutputRadioDiagnostics = {};
  lastBtOutputRadioDiagnosticsValid = false;
  lastBtOutputRadioSampleSequence = 0;
  lastBtOutputRadioSampleAtMs = 0;
}
bool validateBtOutputStatus(const Esp32SpiBtOutputStatus& status) {
  if (status.magic != ESP32_SPI_BT_OUTPUT_STATUS_MAGIC ||
      status.version != ESP32_SPI_BRIDGE_VERSION) {
    return false;
  }
  return crc16CcittFalse(
      reinterpret_cast<const uint8_t*>(&status),
      sizeof(status) - sizeof(status.crc16)) == status.crc16;
}

bool validateBtOutputDiagnostics(
    const Esp32SpiBtOutputDiagnostics& diagnostics) {
  if (diagnostics.magic != ESP32_SPI_BT_OUTPUT_DIAGNOSTICS_MAGIC ||
      diagnostics.version !=
          ESP32_SPI_BT_OUTPUT_DIAGNOSTICS_VERSION) {
    return false;
  }
  return crc16CcittFalse(
      reinterpret_cast<const uint8_t*>(&diagnostics),
      sizeof(diagnostics) - sizeof(diagnostics.crc16)) ==
      diagnostics.crc16;
}

bool applyBtOutputStatus(const Esp32SpiBridgePacket& packet) {
  Esp32SpiBtOutputStatus status{};
  memcpy(&status, packet.pads, sizeof(status));
  if (!validateBtOutputStatus(status)) {
    lastBtOutputDiagnostics = {};
    lastBtOutputDiagnosticsValid = false;
    lastBtOutputRadioDiagnostics = {};
    lastBtOutputRadioDiagnosticsValid = false;
    lastBtOutputRadioSampleAtMs = 0;
    return false;
  }
  lastBtOutputReady =
      (status.flags & ESP32_SPI_BT_OUTPUT_STATUS_READY) != 0;
  lastBtOutputAdvertising =
      (status.flags & ESP32_SPI_BT_OUTPUT_STATUS_ADVERTISING) != 0;
  lastBtOutputEncrypted =
      (status.flags & ESP32_SPI_BT_OUTPUT_STATUS_ENCRYPTED) != 0;
  lastBtOutputBonded =
      (status.flags & ESP32_SPI_BT_OUTPUT_STATUS_BONDED) != 0;
  lastBtOutputNotifyEnabled =
      (status.flags & ESP32_SPI_BT_OUTPUT_STATUS_NOTIFY_ENABLED) != 0;
  lastBtOutputRumbleLeft = status.rumble_left;
  lastBtOutputRumbleRight = status.rumble_right;
  memcpy(lastBtOutputPeerAddr, status.peer_addr, sizeof(lastBtOutputPeerAddr));
  Esp32SpiBtOutputDiagnostics diagnostics{};
  memcpy(&diagnostics,
         reinterpret_cast<const uint8_t*>(packet.pads) +
             ESP32_SPI_BT_OUTPUT_DIAGNOSTICS_OFFSET,
         sizeof(diagnostics));
  lastBtOutputDiagnosticsValid =
      validateBtOutputDiagnostics(diagnostics);
  lastBtOutputDiagnostics =
      lastBtOutputDiagnosticsValid
          ? diagnostics : Esp32SpiBtOutputDiagnostics{};

  const bool radioSupported =
      (status.reserved & ESP32_SPI_BT_OUTPUT_STATUS_CAP_RADIO_V1) != 0;
  Esp32SpiBtOutputRadioDiagnostics radio{};
  if (radioSupported) {
    memcpy(&radio,
           reinterpret_cast<const uint8_t*>(packet.pads) +
               ESP32_SPI_BT_OUTPUT_RADIO_OFFSET,
           sizeof(radio));
  }
  const bool radioHasSample =
      radioSupported &&
      (radio.flags & ESP32_SPI_BT_OUTPUT_RADIO_SAMPLE_VALID) != 0;
  const bool priorHadSample =
      lastBtOutputRadioDiagnosticsValid &&
      (lastBtOutputRadioDiagnostics.flags &
       ESP32_SPI_BT_OUTPUT_RADIO_SAMPLE_VALID) != 0;
  if (!radioHasSample) {
    lastBtOutputRadioSampleAtMs = 0;
  } else if (!priorHadSample ||
             radio.sample_sequence != lastBtOutputRadioSampleSequence) {
    lastBtOutputRadioSampleSequence = radio.sample_sequence;
    lastBtOutputRadioSampleAtMs = millis();
  }
  lastBtOutputRadioDiagnosticsValid = radioSupported;
  lastBtOutputRadioDiagnostics =
      radioSupported ? radio : Esp32SpiBtOutputRadioDiagnostics{};
  if (!radioSupported) lastBtOutputRadioSampleSequence = 0;
  if ((status.reserved &
       ESP32_SPI_BT_OUTPUT_STATUS_CAP_PERSISTENCE_RESULT) != 0) {
    Esp32SpiPersistenceResult result{};
    result.sequence =
        esp32SpiBtOutputPersistenceToken(status.reserved);
    result.operation_status = esp32SpiPersistenceOperationStatus(
        esp32SpiBtOutputPersistenceOperation(status.reserved),
        esp32SpiBtOutputPersistenceStatus(status.reserved));
    applyPersistenceResult(result);
  }
  if (lastBtOutputDiagnosticsValid) {
    observeSpiLinkBenchmarkAck(lastBtOutputDiagnostics.last_frame_sequence);
  }
  return true;
}

bool readEsp32SpiPacket(Esp32SpiBridgePacket& packet) {
  rp2040CrashTelemetrySetPhase(RP2040_CRASH_PHASE_ESP32_READY_ASSERT);
  servicePersistenceTransportRetries();
  // A completed transfer must be followed by READY inactive before another
  // CS assertion. The dedicated firmware-update loop is fast enough to see a
  // stale asserted level while the ESP32 is still completing the prior DMA
  // transaction, which previously caused one- or two-chunk update stalls.
  if (readyReleasePending) {
    if (bridgeReadyToRead()) {
      readyMissCount++;
      rp2040CrashTelemetrySetPhase(RP2040_CRASH_PHASE_RUNTIME);
      return false;
    }
    readyReleasePending = false;
  }
  if (!waitForBridgeReadyAssert()) {
    readyMissCount++;
    rp2040CrashTelemetrySetPhase(RP2040_CRASH_PHASE_RUNTIME);
    return false;
  }
  serviceSpiLinkBenchmarkBeforeTransfer();

  uint8_t rxBytes[ESP32_SPI_BRIDGE_WIRE_SIZE] = {};
  uint8_t wireTrailer[2] = {};
  uint8_t txBytes[ESP32_SPI_BRIDGE_WIRE_SIZE] = {};
  Esp32SpiRpUpdateRequest updateRequest{};
  const bool sendingUpdate =
      esp32Rp2040UpdateBuildRequest(updateRequest);
  Esp32SpiPs4SignRequest signRequest{};
  const bool sendingSigner =
      !sendingUpdate && buildPs4SignerRequest(signRequest);
  const Esp32SpiControlPacket control =
      (sendingUpdate || sendingSigner)
          ? Esp32SpiControlPacket{}
          : buildControlPacket();
  // Heartbeats share the control slot but do not consume a queued repeat.
  const bool sendingControl =
      !sendingUpdate && !sendingSigner && sendQueuedControlNow();
  const bool sendingSonyAssociation = !sendingUpdate && !sendingSigner &&
      sonyAssociationRepeats != 0 &&
      sonyAssociationPacket.magic == ESP32_SPI_SONY_ASSOCIATION_MAGIC;
  if (sendingUpdate) {
    memcpy(txBytes, &updateRequest, sizeof(updateRequest));
  } else if (sendingSigner) {
    memcpy(txBytes, &signRequest, sizeof(signRequest));
  } else {
    memcpy(txBytes, &control, sizeof(control));
    if (portalResponse.magic == ESP32_SPI_PORTAL_RESPONSE_MAGIC) {
      memcpy(txBytes + ESP32_SPI_PORTAL_RESPONSE_OFFSET,
             &portalResponse, sizeof(portalResponse));
    }
    if (btOutputFrame.magic == ESP32_SPI_BT_OUTPUT_FRAME_MAGIC) {
      memcpy(txBytes + ESP32_SPI_BT_OUTPUT_FRAME_OFFSET,
             &btOutputFrame, sizeof(btOutputFrame));
    }
    if (sendingSonyAssociation) {
      memcpy(txBytes + ESP32_SPI_SONY_ASSOCIATION_OFFSET,
             &sonyAssociationPacket, sizeof(sonyAssociationPacket));
    }
  }
  packetAttemptCount++;
  const uint32_t transactionStartedAtUs = micros();
  if (transactionStartSeen) {
    const uint32_t transactionGapUs = static_cast<uint32_t>(
        transactionStartedAtUs - lastTransactionStartUs);
    if (transactionGapUs > maxTransactionStartGapUs) {
      maxTransactionStartGapUs = transactionGapUs;
    }
  } else {
    transactionStartSeen = true;
  }
  lastTransactionStartUs = transactionStartedAtUs;
  SPI.beginTransaction(SPISettings(ESP32_SPI_CLOCK_HZ, MSBFIRST, SPI_MODE0));
  digitalWrite(PIN_ESP32_SPI_CS, LOW);
  delayMicroseconds(2);
  rp2040CrashTelemetrySetPhase(RP2040_CRASH_PHASE_ESP32_SPI_TRANSFER);
  SPI.transfer(txBytes, rxBytes, sizeof(rxBytes));
  digitalWrite(PIN_ESP32_SPI_CS, HIGH);
  SPI.endTransaction();
  lastTransferUs = static_cast<uint32_t>(micros() - transactionStartedAtUs);
  if (lastTransferUs > maxTransferUs) {
    maxTransferUs = lastTransferUs;
  }
  rp2040CrashTelemetrySetPhase(RP2040_CRASH_PHASE_ESP32_READY_RELEASE);
  waitForBridgeReadyRelease();
  rp2040CrashTelemetrySetPhase(RP2040_CRASH_PHASE_RUNTIME);

  if (handlePs4SignerResponse(rxBytes)) {
    return false;
  }
  memcpy(&packet, rxBytes, sizeof(packet));
  memcpy(wireTrailer, rxBytes + sizeof(packet), sizeof(wireTrailer));

  if (sendingControl) {
    controlSendCount++;
    if (pendingControlRepeats > 0) {
      pendingControlRepeats--;
    }
    if (pendingControlRepeats == 0) {
      pendingControl = {};
    }
  }
  if (sendingSonyAssociation && sonyAssociationRepeats > 0) {
    --sonyAssociationRepeats;
  }

  if (packet.magic != ESP32_SPI_BRIDGE_MAGIC ||
      packet.version != ESP32_SPI_BRIDGE_VERSION ||
      packet.player_count > ESP32_SPI_BRIDGE_MAX_PLAYERS) {
    invalidPacketCount++;
    return false;
  }

  const uint16_t expectedCrc = packet.crc16;
  const uint16_t actualCrc =
      crc16CcittFalse(rxBytes, sizeof(packet) - sizeof(packet.crc16));
  if (expectedCrc != actualCrc) {
    invalidPacketCount++;
    return false;
  }
  lastTouchWireFlags =
      esp32SpiWireTrailerMagicValid(wireTrailer[0])
          ? wireTrailer[1]
          : 0;
  // The extended form follows our heartbeats only; packets after a queued
  // control keep 0xA5, so hold the last extended status until it changes.
  if (esp32SpiWireTrailerExtended(wireTrailer[0])) {
    lastEsp32ExtStatus = static_cast<uint8_t>(
        wireTrailer[0] & static_cast<uint8_t>(
                             ~ESP32_SPI_WIRE_TRAILER_EXT_MASK));
  }
  validPacketCount++;
  return true;
}

bool applyPersistenceResultFromPacket(
    const Esp32SpiBridgePacket& packet) {
  if ((packet.flags & ESP32_SPI_BRIDGE_FLAG_BT_OUTPUT_ACTIVE) != 0) {
    (void)applyBtOutputStatus(packet);
    return remotePersistenceStableSamples >= 2;
  }
  Esp32SpiPersistenceResult result{};
  result.sequence = packet.pads[3].reserved2[0];
  result.operation_status = packet.pads[3].reserved2[1];
  applyPersistenceResult(result);
  return remotePersistenceStableSamples >= 2;
}

bool synchronizeRemotePersistenceResult(uint32_t timeoutMs) {
  // Drain two possibly queued responses, then require two identical CRC-valid
  // empty/terminal snapshots. An independently rebooted RP2040 must not infer
  // the ESP32's retained result from zero-initialized counters or stale DMA
  // packets armed before the lower-priority rebuild worker ran.
  remotePersistenceSnapshotSeen = false;
  remotePersistenceStableSamples = 0;
  lastRemotePersistenceResult = {};
  const uint32_t startedAt = millis();
  Esp32SpiBridgePacket packet{};
  uint8_t drainedResponses = 0;
  while (millis() - startedAt < timeoutMs) {
    if (readEsp32SpiPacket(packet)) {
      // The priority-24 slave can arm two copies of an old latestPacket before
      // the priority-4 rebuild worker publishes current owner state.
      if (drainedResponses < 2) {
        ++drainedResponses;
        continue;
      }
      (void)applyPersistenceResultFromPacket(packet);
      const uint8_t status = esp32SpiPersistenceStatus(
          lastRemotePersistenceResult.operation_status);
      if (remotePersistenceStableSamples >= 2 &&
          status != ESP32_SPI_PERSISTENCE_STATUS_PENDING) return true;
    }
    esp32SpiBlockingWaitStep();
  }
  return false;
}

bool handleRpUpdateResponse(const Esp32SpiBridgePacket& packet) {
  Esp32SpiRpUpdateResponse response{};
  memcpy(&response, packet.pads, sizeof(response));
  if (response.magic != ESP32_SPI_RP_UPDATE_RESPONSE_MAGIC) {
    return false;
  }
  ++rpUpdateResponseMagicCount;
  lastRpUpdateResponseStatus = response.status;
  lastRpUpdateResponseSession = response.session_id;
  const bool valid = esp32Rp2040UpdateHandleResponse(response);
  if (valid) {
    ++rpUpdateResponseValidCount;
  } else {
    ++rpUpdateResponseInvalidCount;
  }
  return valid;
}

void clearFrame(uint8_t index) {
  controller_state_t blank{};
  blank.sticks_precision_bits = ANALOG_STICK_PRECISION_16;
  inputFrame(index) = blank;
}

bool applyPadPacket(uint8_t index, const Esp32SpiBridgePadPacket& pad,
                    bool slotEnabled, bool touchTransportSafe) {
  controller_state_t next{};
  next.sticks_precision_bits = ANALOG_STICK_PRECISION_16;

  if (slotEnabled && pad.connected) {
    next.connected = true;
    next.config = pad.config;
    next.HAS_BTN_HOME = true;
    next.HAS_BTN_SELECT = true;
    next.HAS_BTN_START = true;
    next.digital_buttons = pad.digital_buttons;
    next.LX = pad.lx;
    next.LY = pad.ly;
    next.RX = pad.rx;
    next.RY = pad.ry;
    next.ANALOG_L2 = pad.analog_l2;
    next.ANALOG_R2 = pad.analog_r2;
    const uint8_t touchFlags = touchTransportSafe
        ? ESP32_SPI_WIRE_CAP_TOUCH_SANITIZED
        : 0;
    next.touch[0] =
        decodeEsp32SpiSonyTouchPointIfSafe(pad.touch[0], touchFlags);
    next.touch[1] =
        decodeEsp32SpiSonyTouchPointIfSafe(pad.touch[1], touchFlags);

    if (next.LX || next.LY) {
      next.HAS_ANALOG_STICK_MAIN = true;
    }
    if (next.RX || next.RY) {
      next.HAS_ANALOG_STICK_AUX = true;
    }
    if (next.ANALOG_L2 || next.ANALOG_R2) {
      next.HAS_ANALOG_TRIGGERS = true;
    }

    const char* typeName = "BT Pad";
    switch (pad.controller_type) {
      case ESP32_SPI_CONTROLLER_DUALSHOCK3: typeName = "DualShock3"; break;
      case ESP32_SPI_CONTROLLER_DUALSHOCK4: typeName = "DualShock4"; break;
      case ESP32_SPI_CONTROLLER_DUALSENSE: typeName = "DualSense"; break;
      case ESP32_SPI_CONTROLLER_SWITCH: typeName = "Switch Pro"; break;
      case ESP32_SPI_CONTROLLER_XBOX: typeName = "Xbox BT"; break;
      case ESP32_SPI_CONTROLLER_SWITCH2: typeName = "Switch 2 Pro"; break;
      case ESP32_SPI_CONTROLLER_SWITCH_N64: typeName = "N64 NSO"; break;
      case ESP32_SPI_CONTROLLER_SWITCH_JOYCON: typeName = "Joy-Con"; break;
      case ESP32_SPI_CONTROLLER_SWITCH_NES: typeName = "NES NSO"; break;
      case ESP32_SPI_CONTROLLER_SWITCH_SNES: typeName = "SNES NSO"; break;
      case ESP32_SPI_CONTROLLER_SWITCH_GENESIS: typeName = "Genesis NSO"; break;
      case ESP32_SPI_CONTROLLER_WII: typeName = "Wii Remote"; break;
      case ESP32_SPI_CONTROLLER_WII_U_PRO: typeName = "Wii U Pro"; break;
      default: break;
    }
    formatInputFrameTypeName(next, "%s", typeName);
  }

  controller_state_t& frame = inputFrame(index);
  const bool changed =
      frame.connected != next.connected ||
      frame.config != next.config ||
      frame.digital_buttons != next.digital_buttons ||
      frame.analog_sticks != next.analog_sticks ||
      frame.analog_buttons != next.analog_buttons ||
      frame.analog_pad != next.analog_pad ||
      memcmp(frame.touch, next.touch, sizeof(frame.touch)) != 0;

  if (changed) {
    frame = next;
    markInputFrameUpdated(index);
  }

  return changed;
}

void disconnectAllFrames() {
  for (uint8_t index = 0; index < inputPortCount(); ++index) {
    if (inputFrameConst(index).connected) {
      clearFrame(index);
      markInputFrameUpdated(index);
    }
  }
}

uint8_t connectedPadMask(const Esp32SpiBridgePacket& packet) {
  uint8_t mask = 0;
  const uint8_t count = packet.player_count < ESP32_SPI_BRIDGE_MAX_PLAYERS
                            ? packet.player_count
                            : ESP32_SPI_BRIDGE_MAX_PLAYERS;
  for (uint8_t index = 0; index < count; ++index) {
    if (packet.pads[index].connected) {
      mask |= static_cast<uint8_t>(1u << index);
    }
  }
  return mask;
}

void serviceBluetoothPairingRequest() {
  BluetoothPairingSource source = BLUETOOTH_PAIRING_SOURCE_NONE;
  if (bluetooth_pairing_consume_request(&source)) {
    pairingBaselineMask = lastConnectedMask;
    if (lastLocalBdAddrValid) {
      inputusb_queue_ds3_pairing(lastLocalBdAddr);
    }
    queueControlPacket(ESP32_SPI_CONTROL_SET_PAIRING, 1);
    pairingControlEnabled = true;
    bluetooth_pairing_set_active(source);
  }

  const BluetoothPairingStatus pairing = bluetooth_pairing_status();
  if (pairingControlEnabled && !pairing.pending && !pairing.active) {
    queueControlPacket(ESP32_SPI_CONTROL_SET_PAIRING, 0);
    pairingControlEnabled = false;
  }
}

void reconcileBluetoothPairingState(const Esp32SpiBridgePacket& packet) {
  const bool remotePairing =
      (packet.flags & ESP32_SPI_BRIDGE_FLAG_PAIRING_ENABLED) != 0;
  const BluetoothPairingStatus pairing = bluetooth_pairing_status();
  if (!remotePairing) {
    pairingStateReconcilePending = false;
    if (!pairing.pending && !pairing.active) {
      pairingControlEnabled = false;
    }
    return;
  }

  // The ESP32 survives an RP2040-only firmware update. Clear pairing that was
  // left enabled by the previous RP2040 session instead of pulsing both LEDs
  // forever after the local 30-second pairing runtime has already ended.
  if (!pairing.pending && !pairing.active &&
      pendingControlRepeats == 0 &&
      (pairingStateReconcilePending || !pairingControlEnabled)) {
    queueControlPacket(ESP32_SPI_CONTROL_SET_PAIRING, 0);
    pairingStateReconcilePending = false;
    pairingControlEnabled = false;
  }
}

void serviceAutomaticDs3Pairing() {
  if (!inputusb_has_wired_ds3()) {
    ds3AutoPairQueued = false;
    ds3AutoPairArmed = false;
    memset(ds3AutoPairAddress, 0, sizeof(ds3AutoPairAddress));
    return;
  }
  if (!lastLocalBdAddrValid) {
    return;
  }
  const bool addressAlreadyQueued =
      ds3AutoPairQueued &&
      memcmp(ds3AutoPairAddress, lastLocalBdAddr,
             sizeof(ds3AutoPairAddress)) == 0;
  if (!addressAlreadyQueued &&
      inputusb_queue_ds3_pairing(lastLocalBdAddr)) {
    memcpy(ds3AutoPairAddress, lastLocalBdAddr,
           sizeof(ds3AutoPairAddress));
    ds3AutoPairQueued = true;
  }
  if (!ds3AutoPairArmed &&
      inputusb_ds3_pairing_verified(lastLocalBdAddr) &&
      pendingControlRepeats == 0) {
    queueControlPacket(ESP32_SPI_CONTROL_ARM_DS3_PAIRING, 1);
    ds3AutoPairArmed = true;
  }
}

void updateBluetoothPairingFromPacket(const Esp32SpiBridgePacket& packet) {
  const uint8_t connectedMask = connectedPadMask(packet);
  const uint8_t connectionChanges =
      static_cast<uint8_t>(connectedMask ^ lastConnectedMask);
  for (uint8_t source = 0; source < ESP32_SPI_BRIDGE_MAX_PLAYERS; ++source) {
    if ((connectionChanges & (1u << source)) != 0) {
      lastFeedback[source] = {};
      lastFeedbackQueuedMs[source] = 0;
    }
  }
  const BluetoothPairingStatus pairing = bluetooth_pairing_status();
  if (pairing.active) {
    pairingBaselineMask &= connectedMask;
  }
  const uint8_t newlyConnectedMask =
      static_cast<uint8_t>(connectedMask & ~pairingBaselineMask);
  if (pairing.active && newlyConnectedMask != 0) {
    bluetooth_pairing_complete(true);
    queueControlPacket(ESP32_SPI_CONTROL_SET_PAIRING, 0);
    pairingControlEnabled = false;
  }
  lastConnectedMask = connectedMask;
}

bool esp32BridgeFresh() {
  return bridgeSeen &&
      static_cast<uint32_t>(millis() - lastValidAtMs) < kBridgeStaleTimeoutMs;
}

void serviceEsp32NoticeAck() {
  if (!esp32NoticeAckLatched) return;
  if (esp32BridgeFresh() &&
      (lastEsp32ExtStatus & ESP32_SPI_WIRE_EXT_ROLLBACK_NOTICE) == 0) {
    esp32NoticeAckLatched = false;
    return;
  }
  const uint32_t now = millis();
  if (pendingControlRepeats != 0 ||
      esp32NoticeAckSends >= kEsp32NoticeAckMaxSends ||
      static_cast<uint32_t>(now - esp32NoticeAckAtMs) <
          kEsp32NoticeAckRetryMs) {
    return;
  }
  queueControlPacket(ESP32_SPI_CONTROL_ACK_FIRMWARE_NOTICE, 1);
  ++esp32NoticeAckSends;
  esp32NoticeAckAtMs = now;
}

#if defined(ADAPT_FEATURE_NATIVE_PS3_OUTPUT) && defined(ADAPT_CAP_MULTI_SOURCE_CONTROLLER_INPUT)
bool disconnectTargetStillConnected(const Esp32SpiControlPacket& packet, uint32_t elapsedMs) {
  const uint8_t source = packet.value;
  return elapsedMs < kPs3DisconnectLifetimeMs && esp32BridgeFresh() &&
         source < ESP32_SPI_BRIDGE_MAX_PLAYERS && (lastConnectedMask & (1u << source)) != 0 &&
         memcmp(esp32SpiDisconnectPadAddress(packet), lastIdentityAddr[source], 6) == 0;
}

void servicePadDisconnect() {
  const uint32_t now = millis();
  if (pendingControl.command == ESP32_SPI_CONTROL_DISCONNECT_PAD &&
      !disconnectTargetStillConnected(pendingControl, now - queuedPadDisconnectAtMs)) {
    pendingControl = {};
    pendingControlRepeats = 0;
  }
  if (deferredPadDisconnect.command == ESP32_SPI_CONTROL_NONE) return;
  if (!disconnectTargetStillConnected(deferredPadDisconnect, now - deferredPadDisconnectAtMs)) {
    deferredPadDisconnect = {};
    return;
  }
  if (pendingControlRepeats != 0) return;
  pendingControl = deferredPadDisconnect;
  pendingControlRepeats = 3;
  queuedPadDisconnectAtMs = deferredPadDisconnectAtMs;
  deferredPadDisconnect = {};
}
#endif

void serviceHungEsp32Recovery() {
  const uint32_t now = millis();
  const uint32_t bridgeSilentMs = now - linkRecovery.last_valid_ms;
  Esp32LinkRecoveryBlockers blockers{};
  blockers.rp2040_update_active = esp32Rp2040UpdateActive();
  blockers.flash_bridge_active = esp32ServiceUartBridgeActive();
  blockers.deliberate_reset_hold =
      esp32ServiceUartAutoResetBlocked(bridgeSilentMs);
  blockers.esp32_update_recent =
      esp32OtaActiveSeen &&
      static_cast<uint32_t>(now - lastEsp32OtaActiveAtMs) <
          kEsp32OtaRecoveryHoldMs;
  if (!esp32LinkRecoveryShouldReset(linkRecovery, blockers, now)) return;
  esp32LinkRecoveryNoteReset(linkRecovery, now);
  esp32ServiceUartAutoReset(bridgeSilentMs);
}

}  // namespace

#if defined(ADAPT_FEATURE_NATIVE_PS3_OUTPUT) && defined(ADAPT_CAP_MULTI_SOURCE_CONTROLLER_INPUT)
void esp32SpiRequestDisconnectPad(uint8_t sourceSlot, const uint8_t address[6]) {
  if (!esp32BridgeFresh() || sourceSlot >= ESP32_SPI_BRIDGE_MAX_PLAYERS ||
      (lastConnectedMask & (1u << sourceSlot)) == 0) return;
  constexpr uint8_t emptyAddress[6] = {};
  if (memcmp(address, emptyAddress, sizeof(emptyAddress)) == 0 ||
      memcmp(address, lastIdentityAddr[sourceSlot], sizeof(emptyAddress)) != 0) return;

  const uint32_t now = millis();
  deferredPadDisconnect = {};
  deferredPadDisconnect.command = ESP32_SPI_CONTROL_DISCONNECT_PAD;
  deferredPadDisconnect.value = sourceSlot;
  memcpy(reinterpret_cast<uint8_t*>(&deferredPadDisconnect) +
             offsetof(Esp32SpiControlPacket, rumble_left),
         address, sizeof(emptyAddress));
  if (++padDisconnectToken == 0) ++padDisconnectToken;
  deferredPadDisconnect.flags = static_cast<uint8_t>(padDisconnectToken);
  deferredPadDisconnect.reserved = static_cast<uint8_t>(padDisconnectToken >> 8);
  deferredPadDisconnectAtMs = now;
}
#endif

bool esp32SpiPs4SignerBegin(
    const uint8_t rsaN[256], const uint8_t rsaE[256],
    const uint8_t rsaP[128], const uint8_t rsaQ[128],
    const uint8_t nonce[256]) {
  if (!spiInitialized || rsaN == nullptr || rsaE == nullptr ||
      rsaP == nullptr || rsaQ == nullptr || nonce == nullptr) {
    return false;
  }
  memset(&ps4Signer, 0, sizeof(ps4Signer));
  do {
    ++nextPs4SignerSequence;
  } while (nextPs4SignerSequence == 0);
  ps4Signer.sequence = nextPs4SignerSequence;
  ps4Signer.active = true;
  ps4Signer.started_at_ms = millis();
  memcpy(ps4Signer.rsa_n, rsaN, sizeof(ps4Signer.rsa_n));
  memcpy(ps4Signer.rsa_e, rsaE, sizeof(ps4Signer.rsa_e));
  memcpy(ps4Signer.rsa_p, rsaP, sizeof(ps4Signer.rsa_p));
  memcpy(ps4Signer.rsa_q, rsaQ, sizeof(ps4Signer.rsa_q));
  memcpy(ps4Signer.nonce, nonce, sizeof(ps4Signer.nonce));
  return true;
}

Esp32SpiPs4SignerPollResult esp32SpiPs4SignerPoll(
    uint8_t signature[256], uint32_t* durationUs) {
  if (ps4Signer.ready) {
    if (signature != nullptr) {
      memcpy(signature, ps4Signer.signature, sizeof(ps4Signer.signature));
    }
    if (durationUs != nullptr) {
      *durationUs = ps4Signer.duration_us;
    }
    clearPs4SignerSensitiveState();
    return ESP32_SPI_PS4_SIGNER_READY;
  }
  if (ps4Signer.failed) {
    if (durationUs != nullptr) {
      *durationUs = ps4Signer.duration_us;
    }
    clearPs4SignerSensitiveState();
    return ESP32_SPI_PS4_SIGNER_FAILED;
  }
  return ps4Signer.active
      ? ESP32_SPI_PS4_SIGNER_PENDING
      : ESP32_SPI_PS4_SIGNER_UNAVAILABLE;
}

void esp32SpiPs4SignerCancel() {
  memset(&ps4Signer, 0, sizeof(ps4Signer));
}

bool esp32SpiEsp32RollbackNoticePending() {
  return !esp32NoticeAckLatched &&
      (lastEsp32ExtStatus & ESP32_SPI_WIRE_EXT_ROLLBACK_NOTICE) != 0;
}

void esp32SpiAcknowledgeEsp32RollbackNotice() {
  if ((lastEsp32ExtStatus & ESP32_SPI_WIRE_EXT_ROLLBACK_NOTICE) == 0) return;
  esp32NoticeAckLatched = true;
  esp32NoticeAckSends = 0;
  esp32NoticeAckAtMs = millis() - kEsp32NoticeAckRetryMs;
}
void esp32SpiRequestForgetBonds() {
  cancelSonyAssociationTransport();
  if (spiInitialized) {
    queueControlPacket(ESP32_SPI_CONTROL_FORGET_BONDS, 1);
  } else {
    deferredForgetBonds = true;
  }
  pairingControlEnabled = false;
  lastConnectedMask = 0;
  pairingBaselineMask = 0;
  for (uint8_t source = 0; source < ESP32_SPI_BRIDGE_MAX_PLAYERS; ++source) {
    lastFeedback[source] = {};
    lastFeedbackQueuedMs[source] = 0;
  }
  disconnectAllFrames();
}

bool esp32SpiForgetAllBondsBlocking(uint32_t timeoutMs) {
  esp32SpiRequestForgetBonds();
  if (!spiInitialized) {
    return false;
  }
  const uint32_t startedAt = millis();
  Esp32SpiBridgePacket packet{};
  while (pendingControlRepeats != 0 &&
         millis() - startedAt < timeoutMs) {
    readEsp32SpiPacket(packet);
    esp32SpiBlockingWaitStep();
  }
  return pendingControlRepeats == 0;
}

bool esp32SpiForgetAllBondsDurableBlocking(uint32_t timeoutMs) {
  // Preserve the legacy broad request only for pre-SPI deferred recovery. A
  // live Factory Reset must start directly with the tokenized all-bonds owner;
  // otherwise a token-zero erase can reach flash before its PENDING phase is
  // visible and later promote a retained terminal result.
  if (!spiInitialized) {
    deferredForgetBonds = true;
    return false;
  }
  return esp32SpiForgetBtOutputBondBlocking(timeoutMs, true);
}

void esp32SpiRequestForgetBond(uint8_t index) {
  queueControlPacket(ESP32_SPI_CONTROL_FORGET_BOND, index);
}

void esp32SpiRequestReconnectBond(uint8_t index) {
  queueControlPacket(ESP32_SPI_CONTROL_RECONNECT_BOND, index);
}

void esp32SpiSelectBond(uint8_t index) {
  queueControlPacket(ESP32_SPI_CONTROL_SELECT_BOND, index);
}

void esp32SpiSetLogicalPlayerForSource(uint8_t sourceSlot, uint8_t logicalPlayer) {
  if (sourceSlot >= ESP32_SPI_BRIDGE_MAX_PLAYERS) return;
  if (sourceLogicalPlayer[sourceSlot] == logicalPlayer) return;
  sourceLogicalPlayer[sourceSlot] = logicalPlayer;
  if (pendingControl.command == ESP32_SPI_CONTROL_SET_FEEDBACK && pendingControl.value == sourceSlot) {
    pendingControlRepeats = 0;
  }
  lastFeedback[sourceSlot] = {};
  lastFeedbackQueuedMs[sourceSlot] = 0;
}

void esp32SpiSetBtOutputEnabled(bool enabled, uint8_t persona) {
  const uint8_t sanitizedPersona =
      persona < ESP32_SPI_BT_OUTPUT_PERSONA_COUNT
          ? persona
          : ESP32_SPI_BT_OUTPUT_PERSONA_REFLEX;
  const bool remoteActive =
      (lastBridgeFlags & ESP32_SPI_BRIDGE_FLAG_BT_OUTPUT_ACTIVE) != 0;
  if (btOutputRequested == enabled &&
      remoteActive == enabled &&
      btOutputRequestedPersona == sanitizedPersona) {
    return;
  }
  btOutputRequested = enabled;
  btOutputRequestedPersona = sanitizedPersona;
  if (pendingControlRepeats == 0 ||
      pendingControl.command == ESP32_SPI_CONTROL_SET_BT_OUTPUT) {
    queueControlPacket(
        ESP32_SPI_CONTROL_SET_BT_OUTPUT,
        esp32SpiBtOutputControlValue(enabled, sanitizedPersona));
  }
  if (!enabled) {
    btOutputFrame = {};
  }
}

void esp32SpiSetBtOutputWindow(uint8_t packetCount) {
  const uint8_t sanitized =
      packetCount < 1 ? 1 : (packetCount > 10 ? 10 : packetCount);
  queueControlPacket(ESP32_SPI_CONTROL_SET_BT_OUTPUT_WINDOW, sanitized);
}


bool requestBtOutputForget(bool allBonds) {
  if (btOutputForgetActive) {
    if (allBonds && !btOutputForgetAllBonds) {
      // Upgrade an in-flight targeted request. The CRC-covered retry now owns
      // the all-bonds scope, so a terminal result cannot acknowledge only the
      // generic output bond. Allocate a new token before the full-duplex
      // transfer so a stale targeted SUCCESS received during the upgrade
      // cannot satisfy Factory Reset.
      const uint8_t nextToken = nextPersistenceSequence(
          btOutputForgetToken,
          ESP32_SPI_BT_OUTPUT_FORGET_TOKEN_MAX,
          ESP32_SPI_PERSISTENCE_OPERATION_BT_OUTPUT_FORGET);
      if (nextToken == 0) return false;
      btOutputForgetAllBonds = true;
      btOutputForgetToken = nextToken;
      btOutputForgetStatus = ESP32_SPI_PERSISTENCE_STATUS_PENDING;
      btOutputForgetAttempts = 1;
      btOutputForgetAwaitingAck = true;
      btOutputForgetPendingSeen = false;
      btOutputForgetDeadlineMs = millis() + kPersistenceAckTimeoutMs;
      btOutputForgetRetryAtMs = 0;
      queueBtOutputForgetControl();
    }
    return true;
  }
  const uint8_t nextToken = nextPersistenceSequence(
      btOutputForgetToken,
      ESP32_SPI_BT_OUTPUT_FORGET_TOKEN_MAX,
      ESP32_SPI_PERSISTENCE_OPERATION_BT_OUTPUT_FORGET);
  if (nextToken == 0) return false;
  btOutputForgetToken = nextToken;
  btOutputForgetStatus = ESP32_SPI_PERSISTENCE_STATUS_PENDING;
  btOutputForgetAttempts = 1;
  btOutputForgetActive = true;
  btOutputForgetAllBonds = allBonds;
  btOutputForgetAwaitingAck = true;
  btOutputForgetPendingSeen = false;
  btOutputForgetDeadlineMs = millis() + kPersistenceAckTimeoutMs;
  btOutputForgetRetryAtMs = 0;
  queueBtOutputForgetControl();
  return true;
}

void esp32SpiRequestForgetBtOutputBond() {
  if (!spiInitialized) return;
  if (!synchronizeRemotePersistenceResult(250)) {
    failBtOutputForgetTransport();
    return;
  }
  if (!durablePersistenceSupported()) return;
  (void)requestBtOutputForget(false);
}

bool esp32SpiForgetBtOutputBondBlocking(
    uint32_t timeoutMs, bool allBonds) {
  if (!spiInitialized) return false;
  const uint32_t startedAt = millis();
  const uint32_t syncTimeout = timeoutMs < 250 ? timeoutMs : 250;
  if (!synchronizeRemotePersistenceResult(syncTimeout)) {
    return false;
  }
  if (!durablePersistenceSupported()) {
    const uint32_t elapsed =
        static_cast<uint32_t>(millis() - startedAt);
    return allBonds && elapsed < timeoutMs
        ? esp32SpiForgetAllBondsBlocking(timeoutMs - elapsed)
        : false;
  }
  if (!requestBtOutputForget(allBonds)) return false;
  const uint8_t token = btOutputForgetToken;
  Esp32SpiBridgePacket packet{};
  while (millis() - startedAt < timeoutMs) {
    if (readEsp32SpiPacket(packet)) {
      (void)applyPersistenceResultFromPacket(packet);
    }
    if (btOutputForgetToken == token &&
        btOutputForgetStatus ==
            ESP32_SPI_PERSISTENCE_STATUS_SUCCESS) {
      return true;
    }
    if (btOutputForgetToken == token &&
        btOutputForgetStatus ==
            ESP32_SPI_PERSISTENCE_STATUS_FAILED) {
      return false;
    }
    esp32SpiBlockingWaitStep();
  }
  return false;
}

void esp32SpiSetPortalEnabled(bool enabled) {
  queueControlPacket(
      ESP32_SPI_CONTROL_SET_PORTAL, enabled ? 1 : 0);
  if (!enabled) {
    lastPortalBlocked = false;
  }
}

void esp32SpiStartWifiSetup() {
  queueControlPacket(ESP32_SPI_CONTROL_START_WIFI_SETUP, 1);
  lastPortalBlocked = false;
}

bool requestWifiForget() {
  if (wifiForgetActive) return true;
  const uint8_t nextToken = nextPersistenceSequence(
      wifiForgetToken, ESP32_SPI_PERSISTENCE_TOKEN_MAX,
      ESP32_SPI_PERSISTENCE_OPERATION_WIFI_FORGET);
  if (nextToken == 0) return false;
  wifiForgetToken = nextToken;
  wifiForgetStatus = ESP32_SPI_PERSISTENCE_STATUS_PENDING;
  wifiForgetAttempts = 1;
  wifiForgetActive = true;
  wifiForgetAwaitingAck = true;
  wifiForgetPendingSeen = false;
  wifiForgetDeadlineMs = millis() + kPersistenceAckTimeoutMs;
  wifiForgetRetryAtMs = 0;
  queueWifiForgetControl();
  return true;
}

void esp32SpiRequestForgetWifi() {
  if (!spiInitialized) {
    deferredForgetWifi = true;
  } else if (!synchronizeRemotePersistenceResult(250)) {
    failWifiForgetTransport();
  } else if (!durablePersistenceSupported()) {
    queueControlPacket(ESP32_SPI_CONTROL_FORGET_WIFI, 1);
  } else if (!requestWifiForget()) {
    failWifiForgetTransport();
  }
  lastPortalBlocked = false;
}

bool esp32SpiForgetWifiBlocking(uint32_t timeoutMs) {
  if (!spiInitialized) return false;
  const uint32_t startedAt = millis();
  const uint32_t syncTimeout = timeoutMs < 250 ? timeoutMs : 250;
  if (!synchronizeRemotePersistenceResult(syncTimeout)) return false;
  if (!durablePersistenceSupported()) {
    queueControlPacket(ESP32_SPI_CONTROL_FORGET_WIFI, 1);
    lastPortalBlocked = false;
    Esp32SpiBridgePacket packet{};
    bool sawPostCommandStatus = false;
    while (millis() - startedAt < timeoutMs) {
      const bool commandAlreadySent = pendingControlRepeats == 0;
      if (readEsp32SpiPacket(packet)) {
        lastPortalActive =
            (packet.selected_bond_index &
             ESP32_SPI_SELECTED_BOND_PORTAL_ACTIVE) != 0;
        lastWifiConfigured =
            (packet.selected_bond_index &
             ESP32_SPI_SELECTED_BOND_WIFI_CONFIGURED) != 0;
        sawPostCommandStatus |= commandAlreadySent;
      }
      if (sawPostCommandStatus && !lastWifiConfigured) return true;
      esp32SpiBlockingWaitStep();
    }
    return false;
  }
  if (!requestWifiForget()) return false;
  const uint8_t token = wifiForgetToken;
  Esp32SpiBridgePacket packet{};
  while (millis() - startedAt < timeoutMs) {
    if (readEsp32SpiPacket(packet)) {
      (void)applyPersistenceResultFromPacket(packet);
    }
    if (wifiForgetToken == token &&
        wifiForgetStatus == ESP32_SPI_PERSISTENCE_STATUS_SUCCESS) {
      return true;
    }
    if (wifiForgetToken == token &&
        wifiForgetStatus == ESP32_SPI_PERSISTENCE_STATUS_FAILED) {
      return false;
    }
    esp32SpiBlockingWaitStep();
  }
  return false;
}

bool esp32SpiPortalRadioBusy(const Esp32SpiRuntimeStatus& status) {
  return status.pairing || status.scanning || status.ds3_pairing_armed ||
         status.bt_output_active;
}

bool esp32SpiWifiSetupBusy(const Esp32SpiRuntimeStatus& status) {
  return status.connected_mask != 0 || esp32SpiPortalRadioBusy(status);
}

void esp32SpiSetBtOutputFrame(
    bool connected, uint32_t digitalButtons,
    int16_t lx, int16_t ly, int16_t rx, int16_t ry,
    uint8_t analogL2, uint8_t analogR2) {
  // Freeze report content while sequence-only benchmark probes are in flight.
  // The ESP32 therefore acknowledges each probe without queuing a BLE report.
  if (spiLinkBenchmark.running) return;

  Esp32SpiBtOutputFrame next{};
  next.magic = ESP32_SPI_BT_OUTPUT_FRAME_MAGIC;
  next.version = ESP32_SPI_BRIDGE_VERSION;
  next.sequence = btOutputFrame.sequence;
  next.connected = connected ? 1 : 0;
  next.digital_buttons = digitalButtons;
  next.lx = lx;
  next.ly = ly;
  next.rx = rx;
  next.ry = ry;
  next.analog_l2 = analogL2;
  next.analog_r2 = analogR2;
  const bool changed =
      btOutputFrame.magic != next.magic ||
      btOutputFrame.connected != next.connected ||
      btOutputFrame.digital_buttons != next.digital_buttons ||
      btOutputFrame.lx != next.lx || btOutputFrame.ly != next.ly ||
      btOutputFrame.rx != next.rx || btOutputFrame.ry != next.ry ||
      btOutputFrame.analog_l2 != next.analog_l2 ||
      btOutputFrame.analog_r2 != next.analog_r2;
  if (changed) {
    next.sequence = static_cast<uint8_t>(btOutputFrame.sequence + 1u);
    if (next.sequence == 0) next.sequence = 1;
  }
  next.crc16 = crc16CcittFalse(
      reinterpret_cast<const uint8_t*>(&next),
      sizeof(next) - sizeof(next.crc16));
  btOutputFrame = next;
}

extern "C" bool esp32SpiQueueSonyAssociation(
    uint8_t console, const uint8_t hostAddress[6],
    const uint8_t linkKey[16], bool hasLinkKey) {
  if (console <= ESP32_SPI_SONY_ASSOCIATION_NONE ||
      console >= ESP32_SPI_SONY_ASSOCIATION_COUNT ||
      hostAddress == nullptr || (hasLinkKey && linkKey == nullptr)) {
    return false;
  }
  // Do not persist an exchange if the wired persona could only have returned
  // a legacy placeholder address. A future reconnect record is useful only
  // when it is bound to the actual ESP32 controller identity.
  if (!lastLocalBdAddrValid) return false;
  if ((console == ESP32_SPI_SONY_ASSOCIATION_PS3 && hasLinkKey) ||
      (console != ESP32_SPI_SONY_ASSOCIATION_PS3 && !hasLinkKey)) {
    return false;
  }
  uint8_t addressAny = 0;
  uint8_t addressNotFf = 0;
  for (uint8_t i = 0; i < 6; ++i) {
    addressAny |= hostAddress[i];
    addressNotFf |= static_cast<uint8_t>(hostAddress[i] != 0xFFu);
  }
  if (addressAny == 0 || addressNotFf == 0) return false;
  if (hasLinkKey) {
    uint8_t keyAny = 0;
    uint8_t keyNotFf = 0;
    for (uint8_t i = 0; i < 16; ++i) {
      keyAny |= linkKey[i];
      keyNotFf |= static_cast<uint8_t>(linkKey[i] != 0xFFu);
    }
    if (keyAny == 0 || keyNotFf == 0) return false;
  }
  // SET_REPORT can arrive immediately after an RP2040-only reboot. Drain the
  // ESP32's queued response and seed sequence allocation here so a valid Sony
  // association is not silently discarded before the normal poll loop runs.
  if ((!remotePersistenceSnapshotSeen ||
       remotePersistenceStableSamples < 2) &&
      !synchronizeRemotePersistenceResult(50)) {
    return false;
  }
  if (sonyAssociationPacket.magic ==
      ESP32_SPI_SONY_ASSOCIATION_MAGIC) {
    const bool duplicate =
        sonyAssociationPacket.console == console &&
        sonyAssociationPacket.flags ==
            (hasLinkKey
                 ? ESP32_SPI_SONY_ASSOCIATION_HAS_LINK_KEY : 0) &&
        memcmp(sonyAssociationPacket.host_address, hostAddress,
               sizeof(sonyAssociationPacket.host_address)) == 0 &&
        (!hasLinkKey ||
         memcmp(sonyAssociationPacket.link_key, linkKey,
                sizeof(sonyAssociationPacket.link_key)) == 0);
    return duplicate;
  }

  Esp32SpiSonyAssociationPacket packet{};
  packet.magic = ESP32_SPI_SONY_ASSOCIATION_MAGIC;
  packet.version = ESP32_SPI_BRIDGE_VERSION;
  const uint8_t nextSequence = nextPersistenceSequence(
      sonyAssociationSequence, UINT8_MAX,
      ESP32_SPI_PERSISTENCE_OPERATION_SONY_ASSOCIATION);
  if (nextSequence == 0) return false;
  sonyAssociationSequence = nextSequence;
  packet.sequence = sonyAssociationSequence;
  packet.console = console;
  packet.flags = hasLinkKey
      ? ESP32_SPI_SONY_ASSOCIATION_HAS_LINK_KEY
      : 0;
  memcpy(packet.host_address, hostAddress, sizeof(packet.host_address));
  if (hasLinkKey) memcpy(packet.link_key, linkKey, sizeof(packet.link_key));
  packet.crc16 = crc16CcittFalse(
      reinterpret_cast<const uint8_t*>(&packet),
      sizeof(packet) - sizeof(packet.crc16));
  sonyAssociationPacket = packet;
  sonyAssociationRepeats = kControlRepeatCount;
  sonyAssociationStatus = ESP32_SPI_PERSISTENCE_STATUS_PENDING;
  sonyAssociationAttempts = 1;
  sonyAssociationAwaitingAck = true;
  sonyAssociationPendingSeen = false;
  sonyAssociationDeadlineMs = millis() + kPersistenceAckTimeoutMs;
  sonyAssociationRetryAtMs = 0;
  return true;
}

extern "C" bool esp32SpiCopyLocalBdAddress(uint8_t address[6]) {
  if (address == nullptr || !lastLocalBdAddrValid) return false;
  uint8_t anyNotFf = 0;
  for (uint8_t value : lastLocalBdAddr) {
    anyNotFf |= static_cast<uint8_t>(value != 0xFFu);
  }
  if (anyNotFf == 0) return false;
  memcpy(address, lastLocalBdAddr, sizeof(lastLocalBdAddr));
  return true;
}

Esp32SpiRuntimeStatus esp32SpiRuntimeStatus() {
  Esp32SpiRuntimeStatus snapshot{};
  snapshot.ready = bridgeReadyToRead();
  snapshot.seen = bridgeSeen;
  snapshot.bluetooth_ready =
      (lastBridgeFlags & ESP32_SPI_BRIDGE_FLAG_BT_HOST_READY) != 0;
  snapshot.pairing =
      (lastBridgeFlags & ESP32_SPI_BRIDGE_FLAG_PAIRING_ENABLED) != 0;
  snapshot.scanning =
      (lastBridgeFlags & ESP32_SPI_BRIDGE_FLAG_SCANNING) != 0;
  snapshot.bt_output_active =
      (lastBridgeFlags & ESP32_SPI_BRIDGE_FLAG_BT_OUTPUT_ACTIVE) != 0;
  snapshot.bt_output_connected =
      (lastBridgeFlags & ESP32_SPI_BRIDGE_FLAG_BT_OUTPUT_CONNECTED) != 0;
  snapshot.bt_output_status_valid = lastBtOutputStatusValid;
  snapshot.bt_output_ready = lastBtOutputReady;
  snapshot.bt_output_advertising = lastBtOutputAdvertising;
  snapshot.bt_output_encrypted = lastBtOutputEncrypted;
  snapshot.bt_output_bonded = lastBtOutputBonded;
  snapshot.bt_output_notify_enabled = lastBtOutputNotifyEnabled;
  snapshot.bt_output_diagnostics_valid =
      lastBtOutputDiagnosticsValid;
  snapshot.bt_output_radio_valid = lastBtOutputRadioDiagnosticsValid;
  snapshot.bt_output_radio_sample_sequence =
      lastBtOutputRadioDiagnostics.sample_sequence;
  snapshot.bt_output_radio_flags = lastBtOutputRadioDiagnostics.flags;
  snapshot.bt_output_rssi_status =
      lastBtOutputRadioDiagnostics.rssi_status;
  snapshot.bt_output_channel_map_status =
      lastBtOutputRadioDiagnostics.channel_map_status;
  snapshot.bt_output_rssi_dbm = lastBtOutputRadioDiagnostics.rssi_dbm;
  memcpy(snapshot.bt_output_channel_map,
         lastBtOutputRadioDiagnostics.channel_map,
         sizeof(snapshot.bt_output_channel_map));
  snapshot.bt_output_radio_query_duration_ms =
      lastBtOutputRadioDiagnostics.query_duration_ms;
  snapshot.bt_output_radio_sample_age_ms =
      lastBtOutputRadioDiagnosticsValid &&
              lastBtOutputRadioSampleAtMs != 0
          ? static_cast<uint32_t>(millis() - lastBtOutputRadioSampleAtMs)
          : 0xFFFFFFFFu;
  snapshot.bt_output_params_valid =
      lastBtOutputDiagnosticsValid &&
      (lastBtOutputDiagnostics.flags &
       ESP32_SPI_BT_OUTPUT_DIAG_PARAMS_VALID) != 0;
  snapshot.bt_output_notify_pending =
      lastBtOutputDiagnosticsValid &&
      (lastBtOutputDiagnostics.flags &
       ESP32_SPI_BT_OUTPUT_DIAG_NOTIFY_PENDING) != 0;
  snapshot.bt_output_notify_submitting =
      lastBtOutputDiagnosticsValid &&
      (lastBtOutputDiagnostics.flags &
       ESP32_SPI_BT_OUTPUT_DIAG_NOTIFY_SUBMITTING) != 0;
  snapshot.bt_output_notify_in_flight =
      lastBtOutputDiagnosticsValid &&
      (lastBtOutputDiagnostics.flags &
       ESP32_SPI_BT_OUTPUT_DIAG_NOTIFY_IN_FLIGHT) != 0;
  snapshot.bt_output_backpressure_seen =
      lastBtOutputDiagnosticsValid &&
      (lastBtOutputDiagnostics.flags &
       ESP32_SPI_BT_OUTPUT_DIAG_BACKPRESSURE) != 0;
  snapshot.bt_output_last_disconnect_status =
      lastBtOutputDiagnostics.last_disconnect_status;
  snapshot.bt_output_last_disconnect_reason =
      lastBtOutputDiagnostics.last_disconnect_reason;
  snapshot.bt_output_last_frame_sequence =
      lastBtOutputDiagnostics.last_frame_sequence;
  snapshot.bt_output_last_queued_sequence =
      lastBtOutputDiagnostics.last_queued_sequence;
  snapshot.bt_output_last_sent_sequence =
      lastBtOutputDiagnostics.last_sent_sequence;
  snapshot.bt_output_initial_interval =
      lastBtOutputDiagnostics.initial_interval;
  snapshot.bt_output_initial_latency =
      lastBtOutputDiagnostics.initial_latency;
  snapshot.bt_output_initial_supervision_timeout =
      lastBtOutputDiagnostics.initial_supervision_timeout;
  snapshot.bt_output_current_interval =
      lastBtOutputDiagnostics.current_interval;
  snapshot.bt_output_current_latency =
      lastBtOutputDiagnostics.current_latency;
  snapshot.bt_output_current_supervision_timeout =
      lastBtOutputDiagnostics.current_supervision_timeout;
  snapshot.bt_output_connection_count =
      lastBtOutputDiagnostics.connection_count;
  snapshot.bt_output_disconnect_count =
      lastBtOutputDiagnostics.disconnect_count;
  snapshot.bt_output_active_connection_ms =
      lastBtOutputDiagnostics.active_connection_ms;
  snapshot.bt_output_last_connection_ms =
      lastBtOutputDiagnostics.last_connection_ms;
  snapshot.bt_output_frame_updates =
      lastBtOutputDiagnostics.frame_updates;
  snapshot.bt_output_notify_attempts =
      lastBtOutputDiagnostics.notify_attempts;
  snapshot.bt_output_notify_enqueued =
      lastBtOutputDiagnostics.notify_enqueued;
  snapshot.bt_output_notify_sent =
      lastBtOutputDiagnostics.notify_sent;
  snapshot.bt_output_notify_backpressure =
      lastBtOutputDiagnostics.notify_backpressure;
  snapshot.bt_output_notify_coalesced =
      lastBtOutputDiagnostics.notify_coalesced;
  snapshot.bt_output_last_frame_age_ms =
      lastBtOutputDiagnostics.last_frame_age_ms;
  snapshot.bt_output_last_sent_age_ms =
      lastBtOutputDiagnostics.last_sent_age_ms;
  snapshot.bt_output_pending_age_ms =
      lastBtOutputDiagnostics.pending_age_ms;
  snapshot.bt_output_hci_acl_submitted =
      lastBtOutputDiagnostics.hci_acl_submitted;
  snapshot.bt_output_hci_acl_completed =
      lastBtOutputDiagnostics.hci_acl_completed;
  snapshot.bt_output_hci_completion_events =
      lastBtOutputDiagnostics.hci_completion_events;
  snapshot.bt_output_hci_acl_outstanding =
      lastBtOutputDiagnostics.hci_acl_outstanding;
  snapshot.bt_output_hci_acl_max_outstanding =
      lastBtOutputDiagnostics.hci_acl_max_outstanding;
  snapshot.bt_output_last_hci_completion_age_ms =
      lastBtOutputDiagnostics.last_hci_completion_age_ms;
  snapshot.bt_output_hci_acl_capacity =
      lastBtOutputDiagnostics.hci_acl_capacity;
  snapshot.bt_output_notification_window_requested =
      lastBtOutputDiagnostics.notification_window_requested;
  snapshot.bt_output_notification_window_effective =
      lastBtOutputDiagnostics.notification_window_effective;
  snapshot.bt_output_notification_in_flight =
      lastBtOutputDiagnostics.notification_in_flight;
  snapshot.portal_supported = lastPortalSupported;
  snapshot.rp_update_supported = lastRpUpdateSupported;
  snapshot.portal_active = lastPortalActive;
  snapshot.portal_update_active =
      lastPortalActive && bridgeSeen &&
      static_cast<uint32_t>(millis() - lastValidAtMs) <
          kBridgeStaleTimeoutMs &&
      (lastBridgeFlags &
       ESP32_SPI_BRIDGE_FLAG_PORTAL_UPDATE_ACTIVE) != 0;
  snapshot.portal_blocked = lastPortalBlocked;
  snapshot.wifi_configured = lastWifiConfigured;
  snapshot.wifi_connected =
      (lastTouchWireFlags & ESP32_SPI_WIRE_WIFI_CONNECTED) != 0;
  snapshot.portal_provisioning =
      lastPortalActive && !lastWifiConfigured;
  snapshot.bt_input_suspended =
      (lastTouchWireFlags & ESP32_SPI_WIRE_BT_INPUT_SUSPENDED) != 0;
  snapshot.touch_transport_safe =
      (lastTouchWireFlags &
       ESP32_SPI_WIRE_CAP_TOUCH_SANITIZED) != 0;
  snapshot.touch_layout_seen =
      (lastTouchWireFlags &
       ESP32_SPI_WIRE_TOUCH_LAYOUT_SEEN) != 0;
  snapshot.touch_active =
      (lastTouchWireFlags &
       ESP32_SPI_WIRE_TOUCH_ACTIVE) != 0;
  snapshot.touch_rejected =
      (lastTouchWireFlags &
       ESP32_SPI_WIRE_TOUCH_REJECTED) != 0;
  snapshot.touch_length_error =
      (lastTouchWireFlags &
       ESP32_SPI_WIRE_TOUCH_LENGTH_ERROR) != 0;
  snapshot.ds3_pairing_armed =
      !lastPortalActive && (lastBridgeFlags &
       ESP32_SPI_BRIDGE_FLAG_DS3_PAIRING_ARMED) != 0;
  snapshot.bt_output_rumble_left = lastBtOutputRumbleLeft;
  snapshot.bt_output_rumble_right = lastBtOutputRumbleRight;
  memcpy(snapshot.bt_output_peer_addr, lastBtOutputPeerAddr,
         sizeof(snapshot.bt_output_peer_addr));
  snapshot.connected_mask = lastConnectedMask;
  snapshot.player_count = lastPlayerCount;
  snapshot.bond_count = lastBondCount;
  snapshot.selected_bond_index = lastSelectedBondIndex;
  memcpy(snapshot.selected_bond_addr, lastSelectedBondAddr,
         sizeof(snapshot.selected_bond_addr));
  memcpy(snapshot.portal_display_token, lastPortalDisplayToken,
         sizeof(snapshot.portal_display_token));
  snapshot.local_bd_addr_valid = lastLocalBdAddrValid;
  memcpy(snapshot.local_bd_addr, lastLocalBdAddr,
         sizeof(snapshot.local_bd_addr));
  snapshot.sony_association_sequence =
      sonyAssociationPacket.magic ==
              ESP32_SPI_SONY_ASSOCIATION_MAGIC
          ? sonyAssociationPacket.sequence : sonyAssociationSequence;
  snapshot.sony_association_status = sonyAssociationStatus;
  snapshot.sony_association_attempts = sonyAssociationAttempts;
  snapshot.bt_output_forget_token = btOutputForgetToken;
  snapshot.bt_output_forget_status = btOutputForgetStatus;
  snapshot.bt_output_forget_attempts = btOutputForgetAttempts;
  snapshot.wifi_forget_token = wifiForgetToken;
  snapshot.wifi_forget_status = wifiForgetStatus;
  snapshot.wifi_forget_attempts = wifiForgetAttempts;
  snapshot.persistence_snapshot_seen = remotePersistenceSnapshotSeen;
  snapshot.remote_persistence_operation = esp32SpiPersistenceOperation(
      lastRemotePersistenceResult.operation_status);
  snapshot.remote_persistence_sequence =
      lastRemotePersistenceResult.sequence;
  memcpy(snapshot.controller_type, lastControllerType,
         sizeof(snapshot.controller_type));
  memcpy(snapshot.joycon_side, lastJoyconSide, sizeof(snapshot.joycon_side));
  memcpy(snapshot.battery_percent, lastBatteryPercent,
         sizeof(snapshot.battery_percent));
  memcpy(snapshot.identity_addr, lastIdentityAddr,
         sizeof(snapshot.identity_addr));
  snapshot.protocol_version = ESP32_SPI_BRIDGE_VERSION;
  snapshot.packet_age_ms = bridgeSeen ? millis() - lastValidAtMs : 0;
  snapshot.valid_packets = validPacketCount;
  snapshot.invalid_packets = invalidPacketCount;
  snapshot.esp32_rollback_notice = esp32SpiEsp32RollbackNoticePending();
  snapshot.esp32_update_trial =
      (lastEsp32ExtStatus & ESP32_SPI_WIRE_EXT_UPDATE_TRIAL) != 0;
  snapshot.esp32_link_proven =
      (lastEsp32ExtStatus & ESP32_SPI_WIRE_EXT_LINK_PROVEN) != 0;
  snapshot.esp32_hung_resets = linkRecovery.total_resets;
  return snapshot;
}

Esp32SpiLinkBenchmarkStartResult esp32SpiStartLinkBenchmark(
    uint32_t sampleCount) {
  if (sampleCount == 0 || sampleCount > kSpiLinkBenchmarkMaxSamples) {
    return ESP32_SPI_LINK_BENCHMARK_INVALID_SAMPLES;
  }
  if (spiLinkBenchmark.running) {
    return ESP32_SPI_LINK_BENCHMARK_ALREADY_RUNNING;
  }
  if (esp32Rp2040UpdateActive()) {
    return ESP32_SPI_LINK_BENCHMARK_FIRMWARE_UPDATE_ACTIVE;
  }
  if (!spiInitialized || !bridgeSeen ||
      static_cast<uint32_t>(millis() - lastValidAtMs) >= kBridgeStaleTimeoutMs) {
    return ESP32_SPI_LINK_BENCHMARK_NOT_READY;
  }
  if (!btOutputRequested ||
      (lastBridgeFlags & ESP32_SPI_BRIDGE_FLAG_BT_OUTPUT_ACTIVE) == 0 ||
      btOutputFrame.magic != ESP32_SPI_BT_OUTPUT_FRAME_MAGIC) {
    return ESP32_SPI_LINK_BENCHMARK_OUTPUT_INACTIVE;
  }
  if ((lastBridgeFlags &
       ESP32_SPI_BRIDGE_FLAG_BT_OUTPUT_CONNECTED) != 0) {
    return ESP32_SPI_LINK_BENCHMARK_OUTPUT_CONNECTED;
  }
  if (!lastBtOutputStatusValid || !lastBtOutputDiagnosticsValid) {
    return ESP32_SPI_LINK_BENCHMARK_DIAGNOSTICS_UNAVAILABLE;
  }
  if (pendingControlRepeats != 0 || deferredForgetBonds ||
      deferredForgetWifi || playerLimitControlPending ||
      portalRequestPending) {
    return ESP32_SPI_LINK_BENCHMARK_CONTROL_BUSY;
  }
  if (spiLinkBenchmarkRadioBusy()) {
    return ESP32_SPI_LINK_BENCHMARK_RADIO_BUSY;
  }

  spiLinkBenchmark = {};
  spiLinkBenchmark.running = true;
  spiLinkBenchmark.stop_reason = SpiLinkBenchmarkStopReason::None;
  spiLinkBenchmark.target_samples = sampleCount;
  spiLinkBenchmark.pending_sequence = btOutputFrame.sequence;
  spiLinkBenchmark.last_observed_sequence =
      lastBtOutputDiagnostics.last_frame_sequence;
  spiLinkBenchmark.baseline_synchronized =
      lastBtOutputDiagnostics.last_frame_sequence == btOutputFrame.sequence;
  spiLinkBenchmark.staged_at_us = micros();
  spiLinkBenchmark.started_at_ms = millis();
  spiLinkBenchmark.baseline_valid_packets = validPacketCount;
  spiLinkBenchmark.baseline_attempt_packets = packetAttemptCount;
  spiLinkBenchmark.baseline_invalid_packets = invalidPacketCount;
  spiLinkBenchmark.baseline_ready_misses = readyMissCount;
  spiLinkBenchmark.baseline_release_timeouts = readyReleaseTimeoutCount;
  return ESP32_SPI_LINK_BENCHMARK_STARTED;
}

bool esp32SpiStopLinkBenchmark() {
  if (!spiLinkBenchmark.running) return false;
  finishSpiLinkBenchmark(SpiLinkBenchmarkStopReason::Command);
  return true;
}

void esp32SpiWriteLinkBenchmarkStatus(Print& out) {
  const uint32_t completedAtMs =
      spiLinkBenchmark.running ? millis() : spiLinkBenchmark.stopped_at_ms;
  const uint32_t elapsedMs =
      spiLinkBenchmark.started_at_ms == 0
          ? 0
          : static_cast<uint32_t>(
                completedAtMs - spiLinkBenchmark.started_at_ms);
  const uint32_t averageRttUs =
      spiLinkBenchmark.acknowledged_samples == 0
          ? 0
          : static_cast<uint32_t>(
                spiLinkBenchmark.total_rtt_us /
                spiLinkBenchmark.acknowledged_samples);
  const uint32_t validPackets =
      validPacketCount - spiLinkBenchmark.baseline_valid_packets;
  const uint32_t attemptedPackets =
      packetAttemptCount - spiLinkBenchmark.baseline_attempt_packets;
  const uint32_t invalidPackets =
      invalidPacketCount - spiLinkBenchmark.baseline_invalid_packets;
  const uint32_t readyMisses =
      readyMissCount - spiLinkBenchmark.baseline_ready_misses;
  const uint32_t releaseTimeouts =
      readyReleaseTimeoutCount -
      spiLinkBenchmark.baseline_release_timeouts;
  const bool completed =
      spiLinkBenchmark.stop_reason == SpiLinkBenchmarkStopReason::Complete;
  const bool passed =
      completed &&
      spiLinkBenchmark.target_samples != 0 &&
      spiLinkBenchmark.sent_samples == spiLinkBenchmark.target_samples &&
      spiLinkBenchmark.acknowledged_samples ==
          spiLinkBenchmark.target_samples &&
      spiLinkBenchmark.timeout_samples == 0 &&
      spiLinkBenchmark.mismatch_samples == 0 &&
      spiLinkBenchmark.histogram_overflow_samples == 0 &&
      invalidPackets == 0 &&
      readyMisses == 0 &&
      releaseTimeouts == 0 &&
      validPackets == attemptedPackets;

  out.print(F("SPIBENCH ACTIVE="));
  out.print(spiLinkBenchmark.running ? 1 : 0);
  out.print(F(" DONE="));
  out.print(completed ? 1 : 0);
  out.print(F(" PASS="));
  out.print(passed ? 1 : 0);
  out.print(F(" STOP="));
  out.print(spiLinkBenchmarkStopReasonName(spiLinkBenchmark.stop_reason));
  out.print(F(" TARGET="));
  out.print(spiLinkBenchmark.target_samples);
  out.print(F(" SENT="));
  out.print(spiLinkBenchmark.sent_samples);
  out.print(F(" ACK="));
  out.print(spiLinkBenchmark.acknowledged_samples);
  out.print(F(" TIMEOUT="));
  out.print(spiLinkBenchmark.timeout_samples);
  out.print(F(" MISMATCH="));
  out.print(spiLinkBenchmark.mismatch_samples);
  out.print(F(" SYNC="));
  out.print(spiLinkBenchmark.baseline_synchronized ? 1 : 0);
  out.print(F(" INFLIGHT="));
  out.print(spiLinkBenchmark.awaiting_ack ? 1 : 0);
  out.print(F(" SEQ="));
  out.print((int)spiLinkBenchmark.pending_sequence);
  out.print('/');
  out.print((int)spiLinkBenchmark.last_observed_sequence);
  out.print(F(" MINUS="));
  out.print(spiLinkBenchmark.acknowledged_samples == 0
                ? 0
                : spiLinkBenchmark.minimum_rtt_us);
  out.print(F(" AVGUS="));
  out.print(averageRttUs);
  out.print(F(" P50US="));
  out.print(spiLinkBenchmarkPercentileUs(50));
  out.print(F(" P95US="));
  out.print(spiLinkBenchmarkPercentileUs(95));
  out.print(F(" P99US="));
  out.print(spiLinkBenchmarkPercentileUs(99));
  out.print(F(" MAXUS="));
  out.print(spiLinkBenchmark.maximum_rtt_us);
  out.print(F(" HISTBINUS="));
  out.print(kSpiLinkBenchmarkHistogramBinUs);
  out.print(F(" HISTMAXUS="));
  out.print(
      kSpiLinkBenchmarkHistogramBinUs *
      kSpiLinkBenchmarkHistogramBins);
  out.print(F(" HISTOVF="));
  out.print(spiLinkBenchmark.histogram_overflow_samples);
  out.print(F(" ELAPSED_MS="));
  out.print(elapsedMs);
  out.print(F(" PKT="));
  out.print(validPackets);
  out.print('/');
  out.print(attemptedPackets);
  out.print('/');
  out.print(invalidPackets);
  out.print(F(" RM="));
  out.print(readyMisses);
  out.print(F(" HS="));
  out.print(releaseTimeouts);
  out.print(F(" XFERUS="));
  out.print(lastTransferUs);
  out.print('/');
  out.println(maxTransferUs);
}

void esp32SpiFirmwareUpdateTask() {
  Esp32SpiBridgePacket packet{};
  if (readEsp32SpiPacket(packet)) {
    (void)handleRpUpdateResponse(packet);
  }
}

void esp32SpiWriteStatus(Print& out) {
  out.print(F("ESP32SPI READY="));
  out.print(bridgeReadyToRead() ? 1 : 0);
  out.print(F(" SEEN="));
  out.print(bridgeSeen ? 1 : 0);
  out.print(F(" BT="));
  out.print((lastBridgeFlags & ESP32_SPI_BRIDGE_FLAG_BT_HOST_READY) ? 1 : 0);
  out.print(F(" PAIR="));
  out.print((lastBridgeFlags & ESP32_SPI_BRIDGE_FLAG_PAIRING_ENABLED) ? 1 : 0);
  out.print(F(" SCAN="));
  out.print((lastBridgeFlags & ESP32_SPI_BRIDGE_FLAG_SCANNING) ? 1 : 0);
  out.print(F(" SUSP="));
  out.print((lastTouchWireFlags &
             ESP32_SPI_WIRE_BT_INPUT_SUSPENDED) ? 1 : 0);
  out.print(F(" PAD="));
  out.print((lastBridgeFlags & ESP32_SPI_BRIDGE_FLAG_ANY_CONTROLLER) ? 1 : 0);
  out.print(F(" DS3ARM="));
  out.print((!lastPortalActive && (lastBridgeFlags &
             ESP32_SPI_BRIDGE_FLAG_DS3_PAIRING_ARMED)) ? 1 : 0);
  out.print(F(" PORTAL="));
  out.print(lastPortalActive ? 1 : 0);
  out.print('/');
  out.print(lastPortalBlocked ? 1 : 0);
  out.print('/');
  out.print((lastBridgeFlags & ESP32_SPI_BRIDGE_FLAG_PORTAL_REQUEST) ? 1 : 0);
  out.print(F(" FWUP="));
  out.print((lastPortalActive &&
             (lastBridgeFlags &
              ESP32_SPI_BRIDGE_FLAG_PORTAL_UPDATE_ACTIVE)) ? 1 : 0);
  out.print(F(" PORTALCAP="));
  out.print(lastPortalSupported ? 1 : 0);
  out.print(F(" WIFI="));
  out.print(lastWifiConfigured ? 1 : 0);
  out.print(F(" WIFILINK="));
  out.print((lastTouchWireFlags &
             ESP32_SPI_WIRE_WIFI_CONNECTED) ? 1 : 0);
  out.print(F(" RPCAP="));
  out.print(lastRpUpdateSupported ? 1 : 0);
  out.print(F(" TOUCHSAFE="));
  out.print((lastTouchWireFlags &
             ESP32_SPI_WIRE_CAP_TOUCH_SANITIZED) ? 1 : 0);
  out.print(F(" TOUCH="));
  out.print((lastTouchWireFlags &
             ESP32_SPI_WIRE_TOUCH_LAYOUT_SEEN) ? 1 : 0);
  out.print('/');
  out.print((lastTouchWireFlags &
             ESP32_SPI_WIRE_TOUCH_ACTIVE) ? 1 : 0);
  out.print('/');
  out.print((lastTouchWireFlags &
             ESP32_SPI_WIRE_TOUCH_REJECTED) ? 1 : 0);
  out.print('/');
  out.print((lastTouchWireFlags &
             ESP32_SPI_WIRE_TOUCH_LENGTH_ERROR) ? 1 : 0);
  out.print(F(" BTOUT="));
  out.print((lastBridgeFlags & ESP32_SPI_BRIDGE_FLAG_BT_OUTPUT_ACTIVE) ? 1 : 0);
  out.print('/');
  out.print((lastBridgeFlags & ESP32_SPI_BRIDGE_FLAG_BT_OUTPUT_CONNECTED) ? 1 : 0);
  out.print('/');
  out.print(lastBtOutputReady ? 1 : 0);
  out.print('/');
  out.print(lastBtOutputNotifyEnabled ? 1 : 0);
  out.print(F(" BTSEC="));
  out.print(lastBtOutputEncrypted ? 1 : 0);
  out.print('/');
  out.print(lastBtOutputBonded ? 1 : 0);
  out.print(F(" BTRUM="));
  out.print((int)lastBtOutputRumbleLeft);
  out.print('/');
  out.print((int)lastBtOutputRumbleRight);
  out.print(F(" BTDIAG="));
  out.print(lastBtOutputDiagnosticsValid ? 1 : 0);
  if (lastBtOutputDiagnosticsValid) {
    out.print(F(" BTF="));
    out.print((int)lastBtOutputDiagnostics.flags, HEX);
    out.print(F(" BTGATE="));
    out.print(
        (lastBtOutputDiagnostics.flags &
         ESP32_SPI_BT_OUTPUT_DIAG_NOTIFY_PENDING) ? 1 : 0);
    out.print('/');
    out.print(
        (lastBtOutputDiagnostics.flags &
         ESP32_SPI_BT_OUTPUT_DIAG_NOTIFY_SUBMITTING) ? 1 : 0);
    out.print('/');
    out.print(
        (lastBtOutputDiagnostics.flags &
         ESP32_SPI_BT_OUTPUT_DIAG_NOTIFY_IN_FLIGHT) ? 1 : 0);
    out.print(F(" BTCONN="));
    out.print(lastBtOutputDiagnostics.connection_count);
    out.print('/');
    out.print(lastBtOutputDiagnostics.disconnect_count);
    out.print(F(" BTDUR="));
    out.print(lastBtOutputDiagnostics.active_connection_ms);
    out.print('/');
    out.print(lastBtOutputDiagnostics.last_connection_ms);
    out.print(F(" BTPARAM="));
    out.print((int)lastBtOutputDiagnostics.current_interval);
    out.print('/');
    out.print((int)lastBtOutputDiagnostics.current_latency);
    out.print('/');
    out.print((int)lastBtOutputDiagnostics.current_supervision_timeout);
    out.print(F(" BTPREQ="));
    out.print(
        (lastBtOutputDiagnostics.flags &
         ESP32_SPI_BT_OUTPUT_DIAG_PARAM_REQUEST_SENT) ? 1 : 0);
    out.print('/');
    out.print(
        (lastBtOutputDiagnostics.flags &
         ESP32_SPI_BT_OUTPUT_DIAG_PARAM_RESPONSE_RECEIVED) ? 1 : 0);
    out.print('/');
    out.print(
        (lastBtOutputDiagnostics.flags &
         ESP32_SPI_BT_OUTPUT_DIAG_PARAM_RESPONSE_ACCEPTED) ? 1 : 0);
    out.print(F(" BTINIT="));
    out.print((int)lastBtOutputDiagnostics.initial_interval);
    out.print('/');
    out.print((int)lastBtOutputDiagnostics.initial_latency);
    out.print('/');
    out.print((int)lastBtOutputDiagnostics.initial_supervision_timeout);
    out.print(F(" BTDISC="));
    out.print((int)lastBtOutputDiagnostics.last_disconnect_status, HEX);
    out.print('/');
    out.print((int)lastBtOutputDiagnostics.last_disconnect_reason, HEX);
    out.print(F(" BTSEQ="));
    out.print((int)lastBtOutputDiagnostics.last_frame_sequence);
    out.print('/');
    out.print((int)lastBtOutputDiagnostics.last_queued_sequence);
    out.print('/');
    out.print((int)lastBtOutputDiagnostics.last_sent_sequence);
    out.print(F(" BTFLOW="));
    out.print(lastBtOutputDiagnostics.frame_updates);
    out.print('/');
    out.print(lastBtOutputDiagnostics.notify_attempts);
    out.print('/');
    out.print(lastBtOutputDiagnostics.notify_enqueued);
    out.print('/');
    out.print(lastBtOutputDiagnostics.notify_sent);
    out.print('/');
    out.print(lastBtOutputDiagnostics.notify_backpressure);
    out.print('/');
    out.print(lastBtOutputDiagnostics.notify_coalesced);
    out.print(F(" BTAGE="));
    out.print(lastBtOutputDiagnostics.last_frame_age_ms);
    out.print('/');
    out.print(lastBtOutputDiagnostics.last_sent_age_ms);
    out.print('/');
    out.print(lastBtOutputDiagnostics.pending_age_ms);
    out.print(F(" BTHCI="));
    out.print(lastBtOutputDiagnostics.hci_acl_submitted);
    out.print('/');
    out.print(lastBtOutputDiagnostics.hci_acl_completed);
    out.print('/');
    out.print(lastBtOutputDiagnostics.hci_completion_events);
    out.print('/');
    out.print(lastBtOutputDiagnostics.hci_acl_outstanding);
    out.print('/');
    out.print(lastBtOutputDiagnostics.hci_acl_max_outstanding);
    out.print('/');
    out.print(lastBtOutputDiagnostics.last_hci_completion_age_ms);
    out.print(F(" BTWINDOW="));
    out.print((int)lastBtOutputDiagnostics.notification_window_requested);
    out.print('/');
    out.print((int)lastBtOutputDiagnostics.notification_window_effective);
    out.print('/');
    out.print((int)lastBtOutputDiagnostics.hci_acl_capacity);
    out.print('/');
    out.print((int)lastBtOutputDiagnostics.notification_in_flight);
  }
  out.print(F(" BTRADIO="));
  if (lastBtOutputRadioDiagnosticsValid) {
    out.print((int)lastBtOutputRadioDiagnostics.sample_sequence);
    out.print('/');
    out.print(
        (lastBtOutputRadioDiagnostics.flags &
         (ESP32_SPI_BT_OUTPUT_RADIO_RSSI_PENDING |
          ESP32_SPI_BT_OUTPUT_RADIO_CHANNEL_MAP_PENDING)) ? 1 : 0);
    out.print('/');
    out.print(lastBtOutputRadioDiagnostics.query_duration_ms);
    out.print(F(" BTRADIOAGE="));
    out.print(lastBtOutputRadioSampleAtMs != 0
                  ? static_cast<uint32_t>(
                        millis() - lastBtOutputRadioSampleAtMs)
                  : 0xFFFFFFFFu);
    out.print(F(" BTRSSI="));
    if (lastBtOutputRadioDiagnostics.rssi_status < 0x10) out.print('0');
    out.print((int)lastBtOutputRadioDiagnostics.rssi_status, HEX);
    out.print('/');
    out.print((int)lastBtOutputRadioDiagnostics.rssi_dbm);
    out.print(F(" BTCHMAP="));
    if (lastBtOutputRadioDiagnostics.channel_map_status < 0x10) {
      out.print('0');
    }
    out.print(
        (int)lastBtOutputRadioDiagnostics.channel_map_status, HEX);
    out.print('/');
    for (int8_t i = 4; i >= 0; --i) {
      if (lastBtOutputRadioDiagnostics.channel_map[i] < 0x10) {
        out.print('0');
      }
      out.print(lastBtOutputRadioDiagnostics.channel_map[i], HEX);
    }
  } else {
    out.print('0');
  }
  out.print(F(" MASK="));
  out.print((int)lastConnectedMask, HEX);
  out.print('/');
  out.print((int)pairingBaselineMask, HEX);
  out.print(F(" PLAYERS="));
  out.print((int)lastPlayerCount);
  out.print(F(" BONDS="));
  out.print((int)lastBondCount);
  out.print(F(" ADDR="));
  if (lastLocalBdAddrValid) {
    for (uint8_t i = 0; i < sizeof(lastLocalBdAddr); ++i) {
      if (i != 0) out.print(':');
      if (lastLocalBdAddr[i] < 0x10) out.print('0');
      out.print(lastLocalBdAddr[i], HEX);
    }
  } else {
    out.print('-');
  }
  out.print(F(" SONYASSOC="));
  out.print((int)(sonyAssociationPacket.magic ==
                          ESP32_SPI_SONY_ASSOCIATION_MAGIC
                      ? sonyAssociationPacket.sequence
                      : sonyAssociationSequence));
  out.print('/');
  out.print((int)sonyAssociationStatus);
  out.print('/');
  out.print((int)sonyAssociationAttempts);
  out.print(F(" BTFORGET="));
  out.print((int)btOutputForgetToken);
  out.print('/');
  out.print((int)btOutputForgetStatus);
  out.print('/');
  out.print((int)btOutputForgetAttempts);
  out.print(F(" WIFIFORGET="));
  out.print((int)wifiForgetToken);
  out.print('/');
  out.print((int)wifiForgetStatus);
  out.print('/');
  out.print((int)wifiForgetAttempts);
  out.print(F(" PACK="));
  out.print((int)esp32SpiPersistenceOperation(
      lastRemotePersistenceResult.operation_status));
  out.print('/');
  out.print((int)lastRemotePersistenceResult.sequence);
  out.print('/');
  out.print(remotePersistenceSnapshotSeen ? 1 : 0);
  out.print(F(" SEQ="));
  out.print((int)lastSequence);
  out.print(F(" PKT="));
  out.print(validPacketCount);
  out.print('/');
  out.print(packetAttemptCount);
  out.print('/');
  out.print(invalidPacketCount);
  out.print(F(" HS="));
  out.print(readyReleaseTimeoutCount);
  out.print(F(" HZ="));
  out.print(ESP32_SPI_CLOCK_HZ);
  out.print(F(" RM="));
  out.print(readyMissCount);
  out.print(F(" ACQ="));
  out.print(readyAcquireCatchCount);
  out.print('/');
  out.print(lastReadyAcquireUs);
  out.print('/');
  out.print(maxReadyAcquireUs);
  out.print(F(" XFERUS="));
  out.print(lastTransferUs);
  out.print('/');
  out.print(maxTransferUs);
  out.print(F(" RELUS="));
  out.print(lastReadyReleaseUs);
  out.print('/');
  out.print(maxReadyReleaseUs);
  out.print(F(" GAPUS="));
  out.print(maxTransactionStartGapUs);
  out.print(F(" CTRL="));
  out.print(controlSendCount);
  out.print(F(" RPRSP="));
  out.print(rpUpdateResponseMagicCount);
  out.print('/');
  out.print(rpUpdateResponseValidCount);
  out.print('/');
  out.print(rpUpdateResponseInvalidCount);
  out.print('@');
  out.print((int)lastRpUpdateResponseStatus);
  out.print(':');
  out.print(lastRpUpdateResponseSession);
  out.print(F(" FB="));
  for (uint8_t source = 0; source < ESP32_SPI_BRIDGE_MAX_PLAYERS; ++source) {
    if (source != 0) out.print(',');
    if ((lastConnectedMask & (1u << source)) == 0) {
      out.print('-');
      continue;
    }
    out.print((int)sourceLogicalPlayer[source]);
    out.print('/');
    out.print((int)lastFeedback[source].player_leds, HEX);
    out.print('@');
    out.print((int)lastFeedback[source].led_r, HEX);
    out.print('.');
    out.print((int)lastFeedback[source].led_g, HEX);
    out.print('.');
    out.print((int)lastFeedback[source].led_b, HEX);
  }
  out.print(F(" EXT="));
  out.print((int)lastEsp32ExtStatus, HEX);
  out.print(F(" HUNGRESET="));
  out.print(linkRecovery.total_resets);
  out.print(F(" AGE="));
  out.println(bridgeSeen ? (millis() - lastValidAtMs) : 0);
  esp32Rp2040UpdateWriteStatus(out);
}

RZInputEsp32Spi::RZInputEsp32Spi() : RZInputModule() {}

const char* RZInputEsp32Spi::getUsbId() {
  return "RZBT";
}

void RZInputEsp32Spi::configureBcdDeviceVersion() {
  bcd_device_version.platform = 0;
  bcd_device_version.platform_sub = 0;
}

const char* RZInputEsp32Spi::getDescription() {
  static char desc[20];
  snprintf(desc, sizeof(desc), "ESP32 %s", bridgeSeen ? "SPI OK" : "SPI wait");
  return desc;
}

void RZInputEsp32Spi::setup() {
  pollInterval = kNormalPollIntervalUs;
  spiLinkBenchmark = {};
  setInputPortCount(ESP32_SPI_BRIDGE_MAX_PLAYERS);
  readyReleasePending = false;
  readyMissCount = 0;
  readyAcquireCatchCount = 0;
  lastReadyAcquireUs = 0;
  maxReadyAcquireUs = 0;
  lastTransferUs = 0;
  maxTransferUs = 0;
  lastReadyReleaseUs = 0;
  maxReadyReleaseUs = 0;
  lastTransactionStartUs = 0;
  maxTransactionStartGapUs = 0;
  transactionStartSeen = false;
  rpUpdateResponseMagicCount = 0;
  rpUpdateResponseValidCount = 0;
  rpUpdateResponseInvalidCount = 0;
  lastRpUpdateResponseStatus = 0;
  lastRpUpdateResponseSession = 0;
  portalResponse = {};
  lastPortalRequestSequence = 0;
  portalRequestHandled = false;
  pendingPortalRequest = {};
  portalRequestPending = false;
  portalRpcServiceSeen = false;
  lastPortalRpcServiceUs = 0;

  for (uint8_t i = 0; i < inputPortCount(); ++i) {
    clearFrame(i);
  }

  pinMode(PIN_ESP32_SPI_CS, OUTPUT);
  digitalWrite(PIN_ESP32_SPI_CS, HIGH);
  if (readyPinPresent()) {
    pinMode(PIN_ESP32_SPI_READY,
            PIN_ESP32_SPI_READY_ACTIVE_LOW ? INPUT_PULLUP : INPUT_PULLDOWN);
  }

  SPI.setRX(PIN_ESP32_SPI_MISO);
  SPI.setTX(PIN_ESP32_SPI_MOSI);
  SPI.setSCK(PIN_ESP32_SPI_SCK);
  SPI.begin();
  spiInitialized = true;
  playerLimitControlPending = true;
  queueDeferredDestructiveControl();
  if (pendingControlRepeats == 0) {
    queueControlPacket(ESP32_SPI_CONTROL_SET_PLAYER_LIMIT,
                       ESP32_SPI_BRIDGE_MAX_PLAYERS);
    playerLimitControlPending = false;
  }
  for (uint8_t i = 0; i < ESP32_SPI_BRIDGE_MAX_PLAYERS; ++i) {
    sourceLogicalPlayer[i] = i;
    lastFeedback[i] = {};
    lastFeedbackQueuedMs[i] = 0;
  }
}

void RZInputEsp32Spi::setup2() {
}

void RZInputEsp32Spi::afterOutputFrameSent(bool polled, bool updated) {
  (void)polled;
  (void)updated;
  servicePortalRequest();
}

bool RZInputEsp32Spi::poll() {
  // A saved-LAN portal can intentionally suspend a controller-free Bluetooth
  // input radio. There is no input latency to preserve in that state, and
  // continuing to hammer the ESP32 slave at 1 kHz while esp_ota_write() has
  // flash cache disabled creates tens of thousands of READY misses and can
  // destabilize the Wi-Fi upload. Keep the normal 1 kHz cadence everywhere
  // else, including the dedicated RP2040 firmware-update transport and the
  // candidate health-confirmation window. A trial needs 1,000 fresh packets;
  // throttling it to 100 Hz can expire rollback acceptance before completion.
  const bool portalIdle =
      lastPortalActive && lastConnectedMask == 0 && !btOutputRequested &&
      !esp32Rp2040UpdateActive() &&
      !rp2040UpdateRollbackTrialActive() &&
      (lastTouchWireFlags &
       ESP32_SPI_WIRE_BT_INPUT_SUSPENDED) != 0;
  pollInterval =
      portalIdle ? kPortalIdlePollIntervalUs : kNormalPollIntervalUs;
  beginPollCycle();
  // MODERN2USB normally calls this child from the 1 kHz USB+Bluetooth composite
  // scheduler, which intentionally restores its own 1 ms poll interval after
  // every aggregate pass. Enforce the portal-idle cadence locally as well so
  // the composite cannot continue issuing 1,000 SPI DMA transactions/second
  // while the ESP32 has flash cache disabled inside esp_ota_write(). Wired USB
  // host polling remains at 1 kHz, and any RP2040 update or queued control
  // immediately restores the normal SPI cadence.
  if (portalIdle && pendingControlRepeats == 0 &&
      !portalRequestPending && transactionStartSeen &&
      static_cast<uint32_t>(micros() - lastTransactionStartUs) <
          kPortalIdlePollIntervalUs) {
    return endPollCycle();
  }
  serviceSpiLinkBenchmarkLifecycle();
  queueDeferredDestructiveControl();
  const bool destructivePending = destructiveControlPending();
  if (!btOutputRequested && !destructivePending) {
    serviceBluetoothPairingRequest();
    serviceAutomaticDs3Pairing();
  }
  if (!destructivePending && playerLimitControlPending &&
      pendingControlRepeats == 0) {
    queueControlPacket(ESP32_SPI_CONTROL_SET_PLAYER_LIMIT,
                       ESP32_SPI_BRIDGE_MAX_PLAYERS);
    playerLimitControlPending = false;
  }
  if (!destructivePending) {
    serviceEsp32NoticeAck();
  }
  if (!btOutputRequested && !destructivePending) {
#if defined(ADAPT_FEATURE_NATIVE_PS3_OUTPUT) && defined(ADAPT_CAP_MULTI_SOURCE_CONTROLLER_INPUT)
    servicePadDisconnect();
#endif
    queueChangedFeedback();
  }

  Esp32SpiBridgePacket packet{};
  if (readEsp32SpiPacket(packet)) {
    const bool sequenceChanged = !bridgeSeen || packet.sequence != lastSequence;
    bridgeSeen = true;
    lastSequence = packet.sequence;
    lastValidAtMs = millis();
    esp32LinkRecoveryNoteValidPacket(linkRecovery, lastValidAtMs);
    esp32ServiceUartNoteApplicationAlive();
    if ((packet.selected_bond_index &
         ESP32_SPI_SELECTED_BOND_PORTAL_ACTIVE) != 0 &&
        (packet.flags & ESP32_SPI_BRIDGE_FLAG_PORTAL_UPDATE_ACTIVE) != 0) {
      esp32OtaActiveSeen = true;
      lastEsp32OtaActiveAtMs = lastValidAtMs;
    }
    lastBridgeFlags = packet.flags;
    lastPlayerCount = packet.player_count;
    lastBondCount = packet.bond_count & ESP32_SPI_BOND_COUNT_MASK;
    lastPortalSupported =
        (packet.selected_bond_index &
         ESP32_SPI_SELECTED_BOND_PORTAL_SUPPORTED) != 0;
    lastRpUpdateSupported =
        (packet.selected_bond_index &
         ESP32_SPI_SELECTED_BOND_RP_UPDATE_SUPPORTED) != 0;
    const bool updateResponse = handleRpUpdateResponse(packet);
    lastPortalActive =
        (packet.selected_bond_index &
         ESP32_SPI_SELECTED_BOND_PORTAL_ACTIVE) != 0;
    const bool blockedBit =
        (packet.selected_bond_index &
         ESP32_SPI_SELECTED_BOND_PORTAL_BLOCKED) != 0;
    lastPortalBlocked = blockedBit && !lastPortalActive;
    lastWifiConfigured =
        (packet.selected_bond_index &
         ESP32_SPI_SELECTED_BOND_WIFI_CONFIGURED) != 0;
    lastSelectedBondIndex = esp32SpiSelectedBond(
        packet.bond_count, packet.selected_bond_index);
    if (!lastPortalActive) {
      memset(lastPortalDisplayToken, 0,
             sizeof(lastPortalDisplayToken));
    }
    // See ESP32_SPI_SELECTED_BOND_PORTAL_PAD_ADDRESS.
    memcpy(lastPortalActive && !blockedBit ? lastPortalDisplayToken
                                           : lastSelectedBondAddr,
           packet.selected_bond_addr, sizeof(lastSelectedBondAddr));
    if (updateResponse) {
      lastConnectedMask = 0;
      disconnectAllFrames();
      markPollUpdated();
      return endPollCycle();
    }

    const bool outputActive =
        (packet.flags & ESP32_SPI_BRIDGE_FLAG_BT_OUTPUT_ACTIVE) != 0;
    if (outputActive) {
      lastBtOutputStatusValid = applyBtOutputStatus(packet);
      lastConnectedMask = 0;
      disconnectAllFrames();
    } else {
      clearBtOutputStatus();
      queuePortalRequest(packet);
    }

    bool anyChanged = false;
    if (!outputActive) {
      (void)applyPersistenceResultFromPacket(packet);
    }
    if (!outputActive &&
        (packet.flags & ESP32_SPI_BRIDGE_FLAG_PORTAL_REQUEST) == 0) {
      for (uint8_t i = 0; i < 3; ++i) {
        lastLocalBdAddr[i * 2] = packet.pads[i].reserved2[0];
        lastLocalBdAddr[i * 2 + 1] = packet.pads[i].reserved2[1];
      }
      lastLocalBdAddrValid = false;
      for (uint8_t i = 0; i < sizeof(lastLocalBdAddr); ++i) {
        lastLocalBdAddrValid |= lastLocalBdAddr[i] != 0;
      }
      for (uint8_t index = 0; index < ESP32_SPI_BRIDGE_MAX_PLAYERS; ++index) {
        lastControllerType[index] = packet.pads[index].controller_type;
        lastJoyconSide[index] =
            packet.pads[index].connected & ESP32_SPI_PAD_JOYCON_SIDES;
        lastBatteryPercent[index] = packet.pads[index].battery_percent;
        memcpy(lastIdentityAddr[index], packet.pads[index].identity_addr,
               sizeof(lastIdentityAddr[index]));
      }
      updateBluetoothPairingFromPacket(packet);
      reconcileBluetoothPairingState(packet);

      for (uint8_t index = 0; index < inputPortCount(); ++index) {
        anyChanged |= applyPadPacket(
            index, packet.pads[index], index < packet.player_count,
            (lastTouchWireFlags &
             ESP32_SPI_WIRE_CAP_TOUCH_SANITIZED) != 0);
      }
    }

    if (sequenceChanged && !anyChanged) {
      markPollUpdated();
    }
  } else if (bridgeSeen && millis() - lastValidAtMs > kBridgeStaleTimeoutMs) {
    bridgeSeen = false;
    lastBridgeFlags = 0;
    lastRemotePersistenceResult = {};
    remotePersistenceSnapshotSeen = false;
    remotePersistenceStableSamples = 0;
    lastPlayerCount = 0;
    lastBondCount = 0;
    lastPortalSupported = false;
    lastRpUpdateSupported = false;
    lastPortalActive = false;
    lastPortalBlocked = false;
    lastWifiConfigured = false;
    lastTouchWireFlags = 0;
    lastEsp32ExtStatus = 0;
    memset(lastPortalDisplayToken, 0,
           sizeof(lastPortalDisplayToken));
    memset(lastSelectedBondAddr, 0, sizeof(lastSelectedBondAddr));
    lastLocalBdAddrValid = false;
    memset(lastLocalBdAddr, 0, sizeof(lastLocalBdAddr));
    ds3AutoPairQueued = false;
    ds3AutoPairArmed = false;
    memset(ds3AutoPairAddress, 0, sizeof(ds3AutoPairAddress));
    memset(lastControllerType, 0, sizeof(lastControllerType));
    memset(lastJoyconSide, 0, sizeof(lastJoyconSide));
    memset(lastBatteryPercent, 0, sizeof(lastBatteryPercent));
    memset(lastIdentityAddr, 0, sizeof(lastIdentityAddr));
    clearBtOutputStatus();

    const uint8_t disconnectedMask = lastConnectedMask;
    lastConnectedMask = 0;
    for (uint8_t source = 0; source < ESP32_SPI_BRIDGE_MAX_PLAYERS; ++source) {
      if ((disconnectedMask & (1u << source)) != 0) {
        lastFeedback[source] = {};
        lastFeedbackQueuedMs[source] = 0;
      }
    }
    disconnectAllFrames();
  }
  serviceHungEsp32Recovery();

  return endPollCycle();
}

#endif
