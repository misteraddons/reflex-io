#include "reflex_bt_output.h"

#include <algorithm>
#include <cstdint>
#include <cstring>

#include "esp_err.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/portmacro.h"
#include "freertos/task.h"

#include "esp32_spi_protocol.h"
#include "reflex_bt_output_bond.h"

extern "C" {
#include "bluetooth/hci.h"
#include "bluetooth/hidp/hidp.h"
#include "bluetooth/host.h"
#include "bluetooth/l2cap.h"
}
#include "tools/util.h"
#include "zephyr/l2cap_internal.h"
#include "zephyr/sdp.h"
#include "zephyr/sdp_internal.h"

#if CONFIG_BTDM_CTRL_AUTO_LATENCY
#error "Reflex BT Classic output requires controller auto-latency disabled"
#endif

namespace {

// Bluetooth Classic (BR/EDR) HID output owns a separate one-host Classic
// link-key bond from BlueRetro's controller-input key rings.
constexpr uint8_t kReportIdInput = 1;
constexpr uint8_t kReportIdOutput = 2;
constexpr uint32_t kDpadUp = 1UL << 28;
constexpr uint32_t kDpadDown = 1UL << 29;
constexpr uint32_t kDpadLeft = 1UL << 30;
constexpr uint32_t kDpadRight = 1UL << 31;
constexpr uint32_t kFrameWatchdogMs = 200;
constexpr uint32_t kClassicPacingIntervalUs = 1000;
constexpr uint32_t kSecurityTimeoutMs = 30000;
constexpr uint32_t kReconnectDelayMs = 1000;
constexpr uint32_t kInitiatedAuthDelayMs = 350;
constexpr uint32_t kInitiatedL2capDelayMs = 350;
constexpr uint8_t kPersonaReflex = 0;
constexpr uint8_t kPersonaGenericHid = 1;
constexpr uint8_t kPersonaCount = 2;
constexpr uint8_t kDefaultNotificationWindow = 4;
constexpr uint8_t kMaxNotificationWindow = 10;
constexpr uint16_t kFallbackAclCapacity = 1;
constexpr uint16_t kMaxAclCapacity = UINT8_MAX;
constexpr uint32_t kHciCreditStallMs = 2500;
constexpr uint16_t kHciCompletionLedgerDepth = kMaxAclCapacity;

constexpr uint16_t kDefaultL2capMtu = 672;
constexpr uint16_t kMinL2capMtu = 48;
constexpr uint16_t kMaxControlL2capPayload = 288;
constexpr size_t kSdpChannelCount = 2;
constexpr uint16_t kSdpScidBase = 0x0040;
constexpr uint16_t kHidCtrlScid = 0x0042;
constexpr uint16_t kHidIntrScid = 0x0043;

constexpr uint32_t kHidServiceHandle = 0x00010000u;
constexpr uint32_t kPnpServiceHandle = 0x00010001u;
constexpr uint16_t kSdpAttrHidSsrHostMaxLatency = 0x020F;
constexpr uint16_t kSdpAttrHidSsrHostMinTimeout = 0x0210;

constexpr uint16_t kL2capConfPending = 0x0004;
constexpr uint8_t kHidpHandshakeSuccessful = 0x00;
constexpr uint8_t kHidpHandshakeNotReady = 0x01;
constexpr uint8_t kHidpHandshakeErrInvalidReportId = 0x02;
constexpr uint8_t kHidpHandshakeErrUnsupportedRequest = 0x03;
constexpr uint8_t kHidpHandshakeErrInvalidParameter = 0x04;
constexpr uint8_t kHidpHandshakeErrFatal = 0x0F;

constexpr uint8_t kHidpTransHandshake = 0x00;
constexpr uint8_t kHidpTransControl = 0x01;
constexpr uint8_t kHidpTransGetReport = 0x04;
constexpr uint8_t kHidpTransSetReport = 0x05;
constexpr uint8_t kHidpTransGetProtocol = 0x06;
constexpr uint8_t kHidpTransSetProtocol = 0x07;
constexpr uint8_t kHidpTransGetIdle = 0x08;
constexpr uint8_t kHidpTransSetIdle = 0x09;
constexpr uint8_t kHidpTransData = 0x0A;
constexpr uint8_t kHidpDataOther = 0xA0;

constexpr uint8_t kHidpCtrlNop = 0x00;
constexpr uint8_t kHidpCtrlHardReset = 0x01;
constexpr uint8_t kHidpCtrlSoftReset = 0x02;
constexpr uint8_t kHidpCtrlSuspend = 0x03;
constexpr uint8_t kHidpCtrlExitSuspend = 0x04;
constexpr uint8_t kHidpCtrlVirtualCableUnplug = 0x05;

constexpr uint8_t kReportMap[] = {
    0x05, 0x01, 0x09, 0x05, 0xA1, 0x01,
    0x85, kReportIdInput,
    0x05, 0x09, 0x19, 0x01, 0x29, 0x1C,
    0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x1C, 0x81, 0x02,
    0x75, 0x01, 0x95, 0x04, 0x81, 0x03,
    0x05, 0x01, 0x09, 0x39, 0x15, 0x00, 0x25, 0x07,
    0x35, 0x00, 0x46, 0x3B, 0x01, 0x65, 0x14,
    0x75, 0x04, 0x95, 0x01, 0x81, 0x42,
    0x75, 0x04, 0x95, 0x01, 0x81, 0x03,
    0x09, 0x30, 0x09, 0x31, 0x09, 0x33, 0x09, 0x34,
    0x16, 0x00, 0x80, 0x26, 0xFF, 0x7F,
    0x75, 0x10, 0x95, 0x04, 0x81, 0x02,
    0x05, 0x02, 0x09, 0xC5, 0x09, 0xC4,
    0x15, 0x00, 0x26, 0xFF, 0x00,
    0x75, 0x08, 0x95, 0x02, 0x81, 0x02,
    0x85, kReportIdOutput,
    0x06, 0x00, 0xFF, 0x09, 0x01,
    0x15, 0x00, 0x26, 0xFF, 0x00,
    0x75, 0x08, 0x95, 0x02, 0x91, 0x02,
    0xC0,
};

struct __attribute__((packed)) HidGamepadInputReport {
  uint32_t buttons;
  uint8_t hat;
  int16_t lx;
  int16_t ly;
  int16_t rx;
  int16_t ry;
  uint8_t l2;
  uint8_t r2;
};
static_assert(sizeof(HidGamepadInputReport) == 15,
              "HID gamepad report layout changed");

struct __attribute__((packed)) HidpInputReportPacket {
  struct bt_hci_h4_hdr h4_hdr;
  struct bt_hci_acl_hdr acl_hdr;
  struct bt_l2cap_hdr l2cap_hdr;
  uint8_t hidp_hdr;
  uint8_t report_id;
  HidGamepadInputReport report;
};
static_assert(sizeof(HidpInputReportPacket) == 26,
              "HIDP notification packet layout changed");

constexpr uint16_t kInputReportL2capLength =
    sizeof(uint8_t) + sizeof(uint8_t) + sizeof(HidGamepadInputReport);
constexpr uint16_t kInputReportAclLength =
    sizeof(bt_l2cap_hdr) + kInputReportL2capLength;

bool parseInputNotificationPacket(
    const uint8_t* packetData, uint32_t packetLength,
    HidpInputReportPacket* parsedPacket) {
  if (packetData == nullptr || parsedPacket == nullptr ||
      packetLength != sizeof(HidpInputReportPacket)) {
    return false;
  }
  HidpInputReportPacket packet{};
  memcpy(&packet, packetData, sizeof(packet));
  if (packet.h4_hdr.type != BT_HCI_H4_TYPE_ACL ||
      packet.acl_hdr.len != kInputReportAclLength ||
      packet.l2cap_hdr.len != kInputReportL2capLength ||
      packet.l2cap_hdr.cid == 0 ||
      packet.hidp_hdr != BT_HIDP_DATA_IN ||
      packet.report_id != kReportIdInput) {
    return false;
  }
  *parsedPacket = packet;
  return true;
}

struct __attribute__((packed)) TaggedHidpInputReportPacket {
  uint8_t queue_tag;
  uint32_t connection_generation;
  HidpInputReportPacket packet;
};
static_assert(sizeof(TaggedHidpInputReportPacket) ==
                  BT_HOST_TXQ_ADAPT_OUTPUT_HEADER_SIZE +
                      sizeof(HidpInputReportPacket),
              "HIDP notification queue envelope layout changed");

struct L2capChannel {
  bool open;
  bool connPending;
  bool confReqSent;
  bool localConfigured;
  bool remoteConfigured;
  uint16_t scid;
  uint16_t dcid;
  uint16_t peerMtu;
};

constexpr bool channelReady(const L2capChannel& channel) {
  return channel.open && channel.dcid != 0 &&
         channel.localConfigured && channel.remoteConfigured;
}

void resetL2capChannel(L2capChannel& channel, uint16_t scid) {
  channel = {};
  channel.scid = scid;
  channel.peerMtu = kDefaultL2capMtu;
}

portMUX_TYPE stateMux = portMUX_INITIALIZER_UNLOCKED;
bool enabled = false;
bool advertising = false;
bool connected = false;
bool authenticated = false;
bool encrypted = false;
bool bonded = false;
bool notifyEnabled = false;
uint16_t connectionHandle = 0;
uint8_t peerAddress[6] = {};
uint8_t peerAddressType = 0;
uint8_t protocolMode = 1;
uint8_t idleRate = 0;
uint8_t outputPersona = kPersonaReflex;
uint8_t rumbleLeft = 0;
uint8_t rumbleRight = 0;
uint8_t statusSequence = 0;
uint8_t lastNotifiedSequence = 0;
uint8_t lastSentSequence = 0;
bool forceNotify = false;
Esp32SpiBtOutputFrame latestFrame{};
HidGamepadInputReport latestReport{0, 8, 0, 0, 0, 0, 0, 0};
uint32_t lastFrameAtMs = 0;
bool watchdogNeutralSent = false;
uint64_t lastNotifyAtUs = 0;
bool notificationPending = false;
uint16_t notificationPendingHandle = 0;
uint16_t notificationPendingCid = 0;
uint8_t notificationPendingSequence = 0;
HidGamepadInputReport notificationPendingReport{};
uint32_t notificationPendingAtMs = 0;
uint32_t connectionGeneration = 1;
uint32_t notificationPendingGeneration = 0;
uint32_t lastSentAtMs = 0;
uint32_t frameRevision = 0;
uint32_t lastQueuedRevision = 0;
uint32_t pendingRevision = 0;
bool notificationSubmitting = false;
uint32_t notificationSubmittingGeneration = 0;
uint8_t notificationSubmittingSequence = 0;
HidpInputReportPacket notificationSubmittingPacket{};
uint32_t notificationCompletionTargets[kMaxNotificationWindow] = {};
uint32_t notificationCompletionTraceIds[kMaxNotificationWindow] = {};
uint8_t notificationCompletionHead = 0;
uint8_t notificationCompletionCount = 0;
uint16_t hciAclCapacity = kFallbackAclCapacity;
uint8_t notificationWindowRequested = kDefaultNotificationWindow;
uint32_t hciConnectionSubmittedCount = 0;
uint32_t hciConnectionCompletedCount = 0;
bool hciSubmissionReserved = false;
bool hciReservedSendStarted = false;
bool hciReservedIsNotification = false;
uint16_t hciReservedHandle = 0;
uint32_t hciReservedConnectionGeneration = 0;
uint32_t hciReservedToken = 0;
uint32_t hciReservedTarget = 0;
uint8_t hciReservedNotificationSequence = 0;
uint32_t hciReservedTraceId = 0;
uint32_t hciReservationSerial = 0;
uint32_t hciOutstandingSinceMs = 0;
bool hciCreditStallDisconnectPending = false;

struct __attribute__((packed)) HciAclEpochEntry {
  uint32_t connection_generation;
  uint32_t reservation_token;
  uint16_t handle;
};
static_assert(sizeof(HciAclEpochEntry) == 10,
              "ACL epoch ledger layout changed");
HciAclEpochEntry hciCompletionLedger[kHciCompletionLedgerDepth] = {};
uint16_t hciCompletionLedgerCount = 0;
bool hciControllerResetRequired = false;

L2capChannel sdpChannels[kSdpChannelCount] = {};
uint8_t nextSdpRecycleIndex = 0;
L2capChannel hidCtrlChan{};
L2capChannel hidIntrChan{};
uint8_t l2capTxIdent = 0;

bool initiatedConnection = false;
bool authAttempted = false;
bool initiateAuthPending = false;
bool initiateEncryptPending = false;
bool qosSetupRequested = false;
bool qosSetupPending = false;
bool ctrlConnInitiated = false;
bool intrConnInitiated = false;
uint32_t ctrlConnectDueAtMs = 0;

bool reconnectPending = false;
bool reconnectActive = false;
bool reconnectAttempted = false;
uint32_t reconnectDueAtMs = 0;

AdaptBtOutputTraceEntry traceEntries[ADAPT_BT_OUTPUT_TRACE_DEPTH] = {};
uint8_t traceHead = 0;
uint8_t traceCount = 0;
uint32_t traceSerial = 0;
uint32_t traceOverwritten = 0;
bool traceEnabled = false;
uint32_t latestTraceId = 0;
uint32_t notificationPendingTraceId = 0;
uint32_t notificationSubmittingTraceId = 0;

uint32_t connectionOpenedAtMs = 0;
uint32_t lastConnectionMs = 0;
bool connectionParamsValid = false;
uint16_t initialConnectionInterval = 0;
uint16_t initialConnectionLatency = 0;
uint16_t initialSupervisionTimeout = 0;
uint16_t currentConnectionInterval = 0;
uint16_t currentConnectionLatency = 0;
uint16_t currentSupervisionTimeout = 0;
uint8_t lastDisconnectStatus = 0;
uint8_t lastDisconnectReason = 0;
uint32_t connectionCount = 0;
uint32_t disconnectCount = 0;
uint32_t frameUpdateCount = 0;
uint32_t notifyAttemptCount = 0;
uint32_t notifyEnqueuedCount = 0;
uint32_t notifySentCount = 0;
uint32_t notifyBackpressureCount = 0;
uint32_t notifyCoalescedCount = 0;
bool notifyBackpressureSeen = false;
uint32_t hciAclSubmittedCount = 0;
uint32_t hciAclCompletedCount = 0;
uint32_t hciCompletionEventCount = 0;
uint32_t hciAclOutstandingCount = 0;
uint32_t hciAclMaxOutstandingCount = 0;
uint32_t lastHciCompletionAtMs = 0;
Esp32SpiBtOutputRadioDiagnostics radioDiagnostics = {
    0, 0, 0xFF, 0xFF, 0, {0, 0, 0, 0, 0}, 0};
AdaptBtOutputBond storedBond{};
bool storedBondValid = false;
uint32_t securityActivityAtMs = 0;
bool securityTimedOut = false;
bool securityDisconnectPending = false;
bool currentPeerUsesStoredBond = false;
esp_timer_handle_t notifyPacingTimer = nullptr;

uint32_t nowMs() {
  return xTaskGetTickCount() * portTICK_PERIOD_MS;
}

uint16_t readLe16(const uint8_t* src) {
  uint16_t v = 0;
  memcpy(&v, src, sizeof(v));
  return v;
}

void writeLe16(uint8_t* dst, uint16_t v) {
  memcpy(dst, &v, sizeof(v));
}

uint16_t readBe16(const uint8_t* src) {
  return static_cast<uint16_t>((static_cast<uint16_t>(src[0]) << 8) | src[1]);
}

uint32_t readBe32(const uint8_t* src) {
  return (static_cast<uint32_t>(src[0]) << 24) |
         (static_cast<uint32_t>(src[1]) << 16) |
         (static_cast<uint32_t>(src[2]) << 8) |
         static_cast<uint32_t>(src[3]);
}

void writeBe16(uint8_t* dst, uint16_t v) {
  dst[0] = static_cast<uint8_t>(v >> 8);
  dst[1] = static_cast<uint8_t>(v);
}

void writeBe32(uint8_t* dst, uint32_t v) {
  dst[0] = static_cast<uint8_t>(v >> 24);
  dst[1] = static_cast<uint8_t>(v >> 16);
  dst[2] = static_cast<uint8_t>(v >> 8);
  dst[3] = static_cast<uint8_t>(v);
}

void onNotifyPacingTimer(void*) {
  adapt_bt_output_task();
}

void ensureNotifyPacingTimer() {
  if (notifyPacingTimer != nullptr) return;
  const esp_timer_create_args_t args = {
      &onNotifyPacingTimer,
      nullptr,
      ESP_TIMER_TASK,
      "bt_out_pace",
      false,
  };
  if (esp_timer_create(&args, &notifyPacingTimer) != ESP_OK) {
    notifyPacingTimer = nullptr;
  }
}

void stopNotifyPacingTimer() {
  if (notifyPacingTimer != nullptr) {
    (void)esp_timer_stop(notifyPacingTimer);
  }
}

void scheduleNotifyPacingRetry(uint64_t delayUs) {
  if (notifyPacingTimer == nullptr) return;
  (void)esp_timer_stop(notifyPacingTimer);
  (void)esp_timer_start_once(
      notifyPacingTimer, std::max<uint64_t>(delayUs, 200u));
}

AdaptBtOutputTraceEntry* findTraceLocked(uint32_t traceId) {
  if (traceId == 0) return nullptr;
  for (uint8_t offset = 0; offset < traceCount; ++offset) {
    const uint8_t index = static_cast<uint8_t>(
        (traceHead + offset) % ADAPT_BT_OUTPUT_TRACE_DEPTH);
    if (traceEntries[index].trace_id == traceId) return &traceEntries[index];
  }
  return nullptr;
}

void markTraceStageLocked(
    uint32_t traceId, uint8_t flag, uint64_t timestampUs) {
  if (!traceEnabled || traceId == 0) return;
  AdaptBtOutputTraceEntry* entry = findTraceLocked(traceId);
  if (entry == nullptr || (entry->flags & flag) != 0) return;
  entry->flags |= flag;
  switch (flag) {
    case ADAPT_BT_OUTPUT_TRACE_SET_FRAME:
      entry->set_frame_us = timestampUs;
      break;
    case ADAPT_BT_OUTPUT_TRACE_QUEUED:
      entry->queued_us = timestampUs;
      break;
    case ADAPT_BT_OUTPUT_TRACE_DEQUEUED:
      entry->dequeued_us = timestampUs;
      break;
    case ADAPT_BT_OUTPUT_TRACE_PRE_VHCI:
      entry->pre_vhci_us = timestampUs;
      break;
    case ADAPT_BT_OUTPUT_TRACE_POST_VHCI:
      entry->post_vhci_us = timestampUs;
      break;
    case ADAPT_BT_OUTPUT_TRACE_COMPLETED:
      entry->completed_us = timestampUs;
      break;
    default:
      break;
  }
}

uint32_t allocateTraceLocked(
    uint32_t revision, uint32_t generation, uint8_t sequence,
    uint32_t buttons, uint64_t timestampUs) {
  if (!traceEnabled) return 0;
  do {
    ++traceSerial;
  } while (traceSerial == 0);
  uint8_t index = 0;
  if (traceCount < ADAPT_BT_OUTPUT_TRACE_DEPTH) {
    index = static_cast<uint8_t>(
        (traceHead + traceCount) % ADAPT_BT_OUTPUT_TRACE_DEPTH);
    ++traceCount;
  } else {
    index = traceHead;
    traceHead = static_cast<uint8_t>(
        (traceHead + 1u) % ADAPT_BT_OUTPUT_TRACE_DEPTH);
    ++traceOverwritten;
  }
  AdaptBtOutputTraceEntry& entry = traceEntries[index];
  entry = {};
  entry.trace_id = traceSerial;
  entry.connection_generation = generation;
  entry.frame_revision = revision;
  entry.buttons = buttons;
  entry.frame_sequence = sequence;
  markTraceStageLocked(
      entry.trace_id, ADAPT_BT_OUTPUT_TRACE_SET_FRAME, timestampUs);
  return entry.trace_id;
}

void setTraceCompletionTargetLocked(uint32_t traceId, uint32_t target) {
  AdaptBtOutputTraceEntry* entry = findTraceLocked(traceId);
  if (entry != nullptr) entry->hci_completion_target = target;
}

void clearNotificationPendingLocked() {
  notificationPending = false;
  notificationPendingHandle = 0;
  notificationPendingCid = 0;
  notificationPendingSequence = 0;
  notificationPendingReport = {};
  notificationPendingAtMs = 0;
  notificationPendingGeneration = 0;
  pendingRevision = 0;
  notificationPendingTraceId = 0;
}

void clearNotificationSubmittingLocked() {
  notificationSubmitting = false;
  notificationSubmittingGeneration = 0;
  notificationSubmittingSequence = 0;
  notificationSubmittingPacket = {};
  notificationSubmittingTraceId = 0;
}

void clearNotificationInFlightLocked() {
  memset(notificationCompletionTargets, 0,
         sizeof(notificationCompletionTargets));
  memset(notificationCompletionTraceIds, 0,
         sizeof(notificationCompletionTraceIds));
  notificationCompletionHead = 0;
  notificationCompletionCount = 0;
}

void clearHciSubmissionReservationLocked() {
  hciSubmissionReserved = false;
  hciReservedSendStarted = false;
  hciReservedIsNotification = false;
  hciReservedHandle = 0;
  hciReservedConnectionGeneration = 0;
  hciReservedToken = 0;
  hciReservedTarget = 0;
  hciReservedNotificationSequence = 0;
  hciReservedTraceId = 0;
}

void clearHciCompletionLedgerLocked() {
  memset(hciCompletionLedger, 0, sizeof(hciCompletionLedger));
  hciCompletionLedgerCount = 0;
}

bool appendHciCompletionLedgerLocked(
    uint16_t handle, uint32_t generation, uint32_t reservationToken) {
  if (hciCompletionLedgerCount >= kHciCompletionLedgerDepth) return false;
  HciAclEpochEntry& entry =
      hciCompletionLedger[hciCompletionLedgerCount++];
  entry.connection_generation = generation;
  entry.reservation_token = reservationToken;
  entry.handle = handle;
  return true;
}

bool removeHciCompletionLedgerTokenLocked(uint32_t reservationToken) {
  for (uint16_t index = 0; index < hciCompletionLedgerCount; ++index) {
    if (hciCompletionLedger[index].reservation_token != reservationToken) {
      continue;
    }
    if (index + 1u < hciCompletionLedgerCount) {
      memmove(&hciCompletionLedger[index],
              &hciCompletionLedger[index + 1u],
              static_cast<size_t>(hciCompletionLedgerCount - index - 1u) *
                  sizeof(hciCompletionLedger[0]));
    }
    --hciCompletionLedgerCount;
    hciCompletionLedger[hciCompletionLedgerCount] = {};
    return true;
  }
  return false;
}

bool consumeHciCompletionLedgerLocked(
    uint16_t handle, HciAclEpochEntry* completed) {
  if (completed == nullptr) return false;
  for (uint16_t index = 0; index < hciCompletionLedgerCount; ++index) {
    if (hciCompletionLedger[index].handle != handle) continue;
    *completed = hciCompletionLedger[index];
    if (index + 1u < hciCompletionLedgerCount) {
      memmove(&hciCompletionLedger[index],
              &hciCompletionLedger[index + 1u],
              static_cast<size_t>(hciCompletionLedgerCount - index - 1u) *
                  sizeof(hciCompletionLedger[0]));
    }
    --hciCompletionLedgerCount;
    hciCompletionLedger[hciCompletionLedgerCount] = {};
    return true;
  }
  return false;
}

void clearNotificationFlowLocked() {
  clearNotificationPendingLocked();
  clearNotificationSubmittingLocked();
  clearNotificationInFlightLocked();
}

void resetHciConnectionFlowLocked() {
  clearNotificationFlowLocked();
  clearHciSubmissionReservationLocked();
  hciConnectionSubmittedCount = 0;
  hciConnectionCompletedCount = 0;
  hciAclOutstandingCount = 0;
  hciOutstandingSinceMs = 0;
  hciCreditStallDisconnectPending = false;
  latestTraceId = 0;
}

bool notificationFlowBusyLocked() {
  return notificationPending || notificationSubmitting ||
      notificationCompletionCount != 0;
}

bool completionTargetReachedLocked(uint32_t target) {
  return static_cast<int32_t>(
      hciConnectionCompletedCount - target) >= 0;
}

uint32_t hciConnectionOutstandingLocked() {
  const uint32_t submittedOrReserved =
      hciConnectionSubmittedCount + (hciSubmissionReserved ? 1u : 0u);
  return submittedOrReserved - hciConnectionCompletedCount;
}

uint32_t hciCompletableOutstandingLocked() {
  const uint32_t submittedOrStarted = hciConnectionSubmittedCount +
      (hciSubmissionReserved && hciReservedSendStarted ? 1u : 0u);
  return submittedOrStarted - hciConnectionCompletedCount;
}

uint8_t effectiveNotificationWindowLocked() {
  const uint16_t capacityWindow = std::max<uint16_t>(
      1u, hciAclCapacity > 1u ? hciAclCapacity - 1u : 1u);
  return static_cast<uint8_t>(std::min<uint16_t>(
      notificationWindowRequested, capacityWindow));
}

bool notificationCreditAvailableLocked() {
  const uint8_t window = effectiveNotificationWindowLocked();
  return notificationCompletionCount < window &&
         hciConnectionOutstandingLocked() < window;
}

bool releaseCompletedNotificationLocked() {
  bool released = false;
  while (notificationCompletionCount != 0) {
    const uint32_t target =
        notificationCompletionTargets[notificationCompletionHead];
    if (!completionTargetReachedLocked(target)) break;
    const uint32_t traceId =
        notificationCompletionTraceIds[notificationCompletionHead];
    if (traceId != 0) {
      markTraceStageLocked(
          traceId, ADAPT_BT_OUTPUT_TRACE_COMPLETED,
          static_cast<uint64_t>(esp_timer_get_time()));
    }
    notificationCompletionTraceIds[notificationCompletionHead] = 0;
    notificationCompletionTargets[notificationCompletionHead] = 0;
    notificationCompletionHead = static_cast<uint8_t>(
        (notificationCompletionHead + 1u) % kMaxNotificationWindow);
    --notificationCompletionCount;
    released = true;
  }
  if (released) lastNotifyAtUs = 0;
  return released;
}

void advanceConnectionGenerationLocked() {
  ++connectionGeneration;
  if (connectionGeneration == 0) ++connectionGeneration;
}

void resetRadioDiagnosticsLocked() {
  radioDiagnostics = {};
  radioDiagnostics.rssi_status = 0xFF;
  radioDiagnostics.channel_map_status = 0xFF;
}

void resetAllChannelsLocked() {
  for (size_t i = 0; i < kSdpChannelCount; ++i) {
    resetL2capChannel(
        sdpChannels[i], static_cast<uint16_t>(kSdpScidBase + i));
  }
  nextSdpRecycleIndex = 0;
  resetL2capChannel(hidCtrlChan, kHidCtrlScid);
  resetL2capChannel(hidIntrChan, kHidIntrScid);
  l2capTxIdent = 0;
}

void refreshHidReadyLocked() {
  const bool ready = channelReady(hidCtrlChan) && channelReady(hidIntrChan) &&
      hidIntrChan.peerMtu >= kInputReportL2capLength;
  if (ready && !notifyEnabled) {
    forceNotify = true;
    if (!qosSetupRequested) {
      qosSetupRequested = true;
      qosSetupPending = true;
    }
  }
  if (!ready && notifyEnabled) {
    clearNotificationFlowLocked();
  }
  notifyEnabled = ready;
}

void resetLinkDiagnosticsLocked() {
  resetHciConnectionFlowLocked();
  resetRadioDiagnosticsLocked();
  lastSentAtMs = 0;
  lastSentSequence = 0;
  frameRevision = 1;
  lastQueuedRevision = 0;
  connectionOpenedAtMs = 0;
  lastConnectionMs = 0;
  connectionParamsValid = false;
  initialConnectionInterval = 0;
  initialConnectionLatency = 0;
  initialSupervisionTimeout = 0;
  currentConnectionInterval = 0;
  currentConnectionLatency = 0;
  currentSupervisionTimeout = 0;
  lastDisconnectStatus = 0;
  lastDisconnectReason = 0;
  connectionCount = 0;
  disconnectCount = 0;
  frameUpdateCount = 0;
  notifyAttemptCount = 0;
  notifyEnqueuedCount = 0;
  notifySentCount = 0;
  notifyBackpressureCount = 0;
  notifyCoalescedCount = 0;
  notifyBackpressureSeen = false;
  hciAclSubmittedCount = 0;
  hciAclCompletedCount = 0;
  hciCompletionEventCount = 0;
  hciAclOutstandingCount = 0;
  hciAclMaxOutstandingCount = 0;
  lastHciCompletionAtMs = 0;
}

bool storedBondMatchesAddressLocked(const uint8_t peer[6]) {
  return storedBondValid && storedBond.is_classic != 0 && peer != nullptr &&
      memcmp(storedBond.peer_addr, peer, sizeof(storedBond.peer_addr)) == 0;
}

bool storedBondMatchesCurrentPeerLocked() {
  return storedBondValid && storedBond.is_classic != 0 &&
      (currentPeerUsesStoredBond ||
       memcmp(storedBond.peer_addr, peerAddress,
              sizeof(storedBond.peer_addr)) == 0);
}

uint8_t hatFromButtons(uint32_t buttons) {
  const bool up = (buttons & kDpadUp) != 0;
  const bool down = (buttons & kDpadDown) != 0;
  const bool left = (buttons & kDpadLeft) != 0;
  const bool right = (buttons & kDpadRight) != 0;
  if (up && right) return 1;
  if (down && right) return 3;
  if (down && left) return 5;
  if (up && left) return 7;
  if (up && !down) return 0;
  if (right && !left) return 2;
  if (down && !up) return 4;
  if (left && !right) return 6;
  return 8;
}

HidGamepadInputReport reportFromFrame(const Esp32SpiBtOutputFrame& frame) {
  HidGamepadInputReport report{};
  report.hat = 8;
  if (!frame.connected) return report;
  report.buttons = frame.digital_buttons & 0x0FFFFFFFu;
  report.hat = hatFromButtons(frame.digital_buttons);
  report.lx = frame.lx;
  report.ly = frame.ly;
  report.rx = frame.rx;
  report.ry = frame.ry;
  report.l2 = frame.analog_l2;
  report.r2 = frame.analog_r2;
  return report;
}

uint8_t nextL2capTxIdentLocked() {
  ++l2capTxIdent;
  if (l2capTxIdent == 0) ++l2capTxIdent;
  return l2capTxIdent;
}

bool sendAclPayload(uint16_t handle, uint16_t cid,
                    const void* payload, size_t length) {
  if (handle == 0 || cid == 0 || payload == nullptr ||
      length > kMaxControlL2capPayload) {
    return false;
  }
  uint8_t packet[BT_HCI_H4_HDR_SIZE + BT_HCI_ACL_HDR_SIZE +
                 sizeof(bt_l2cap_hdr) + kMaxControlL2capPayload] = {};
  const uint16_t aclLen =
      static_cast<uint16_t>(sizeof(bt_l2cap_hdr) + length);
  const uint16_t packedHandle =
      bt_acl_handle_pack(handle, BT_ACL_START);
  packet[0] = BT_HCI_H4_TYPE_ACL;
  writeLe16(packet + 1, packedHandle);
  writeLe16(packet + 3, aclLen);
  writeLe16(packet + 5, static_cast<uint16_t>(length));
  writeLe16(packet + 7, cid);
  if (length != 0) {
    memcpy(packet + 9, payload, length);
  }
  return bt_host_txq_add(
      packet, static_cast<uint32_t>(9u + length)) == 0;
}

void sendL2capSignaling(uint16_t handle, uint8_t code, uint8_t ident,
                        const void* data, size_t dataLength) {
  if (sizeof(bt_l2cap_sig_hdr) + dataLength > kMaxControlL2capPayload) return;
  uint8_t buffer[kMaxControlL2capPayload] = {};
  buffer[0] = code;
  buffer[1] = ident;
  writeLe16(buffer + 2, static_cast<uint16_t>(dataLength));
  if (data != nullptr && dataLength != 0) {
    memcpy(buffer + sizeof(bt_l2cap_sig_hdr), data, dataLength);
  }
  (void)sendAclPayload(
      handle, BT_L2CAP_CID_BR_SIG, buffer,
      sizeof(bt_l2cap_sig_hdr) + dataLength);
}

void sendL2capConnRsp(uint16_t handle, uint8_t ident, uint16_t dcid,
                      uint16_t scid, uint16_t result, uint16_t status) {
  uint8_t payload[8] = {};
  writeLe16(payload + 0, dcid);
  writeLe16(payload + 2, scid);
  writeLe16(payload + 4, result);
  writeLe16(payload + 6, status);
  sendL2capSignaling(handle, BT_L2CAP_CONN_RSP, ident,
                     payload, sizeof(payload));
}

void sendL2capConnReq(uint16_t handle, uint8_t ident,
                      uint16_t psm, uint16_t scid) {
  uint8_t payload[4] = {};
  writeLe16(payload + 0, psm);
  writeLe16(payload + 2, scid);
  sendL2capSignaling(handle, BT_L2CAP_CONN_REQ, ident,
                     payload, sizeof(payload));
}

void sendL2capConfReq(uint16_t handle, uint8_t ident, uint16_t dcid) {
  uint8_t payload[8] = {};
  writeLe16(payload + 0, dcid);
  writeLe16(payload + 2, 0);
  payload[4] = BT_L2CAP_CONF_OPT_MTU;
  payload[5] = sizeof(uint16_t);
  writeLe16(payload + 6, kDefaultL2capMtu);
  sendL2capSignaling(handle, BT_L2CAP_CONF_REQ, ident,
                     payload, sizeof(payload));
}

void sendL2capConfRsp(uint16_t handle, uint8_t ident, uint16_t scid,
                      uint16_t flags, uint16_t result,
                      bool includeMtu, uint16_t mtu) {
  uint8_t payload[10] = {};
  writeLe16(payload + 0, scid);
  writeLe16(payload + 2, flags);
  writeLe16(payload + 4, result);
  size_t length = 6;
  if (includeMtu) {
    payload[6] = BT_L2CAP_CONF_OPT_MTU;
    payload[7] = sizeof(uint16_t);
    writeLe16(payload + 8, mtu);
    length = 10;
  }
  sendL2capSignaling(handle, BT_L2CAP_CONF_RSP, ident, payload, length);
}

void sendL2capDisconnRsp(uint16_t handle, uint8_t ident,
                         uint16_t dcid, uint16_t scid) {
  uint8_t payload[4] = {};
  writeLe16(payload + 0, dcid);
  writeLe16(payload + 2, scid);
  sendL2capSignaling(handle, BT_L2CAP_DISCONN_RSP, ident,
                     payload, sizeof(payload));
}

L2capChannel* findChannelByScidLocked(uint16_t scid) {
  for (size_t i = 0; i < kSdpChannelCount; ++i) {
    if (sdpChannels[i].scid == scid) return &sdpChannels[i];
  }
  if (hidCtrlChan.scid == scid) return &hidCtrlChan;
  if (hidIntrChan.scid == scid) return &hidIntrChan;
  return nullptr;
}

L2capChannel* findOpenSdpChannelByScidLocked(uint16_t scid) {
  for (size_t i = 0; i < kSdpChannelCount; ++i) {
    if (sdpChannels[i].open && sdpChannels[i].scid == scid) {
      return &sdpChannels[i];
    }
  }
  return nullptr;
}

// ---- SDP Server -------------------------------------------------------------

constexpr uint8_t kBtBaseUuidSuffix[12] = {
    0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0x80, 0x5F, 0x9B, 0x34, 0xFB};

struct SdpAttrRange {
  uint16_t start;
  uint16_t end;
};

constexpr size_t kSdpMaxPatternUuids = 12;
constexpr size_t kSdpMaxAttrRanges = 32;
constexpr size_t kSdpBuildCapacity = 768;

struct SdpWriter {
  uint8_t* data;
  size_t capacity;
  size_t len;
  bool overflow;

  void init(uint8_t* buffer, size_t bufferCapacity) {
    data = buffer;
    capacity = bufferCapacity;
    len = 0;
    overflow = false;
  }

  void writeU8(uint8_t value) {
    if (overflow || len + 1u > capacity) {
      overflow = true;
      return;
    }
    data[len++] = value;
  }

  void writeBe16(uint16_t value) {
    if (overflow || len + 2u > capacity) {
      overflow = true;
      return;
    }
    ::writeBe16(data + len, value);
    len += 2u;
  }

  void writeBe32(uint32_t value) {
    if (overflow || len + 4u > capacity) {
      overflow = true;
      return;
    }
    ::writeBe32(data + len, value);
    len += 4u;
  }

  void writeBytes(const uint8_t* bytes, size_t count) {
    if (overflow || count > capacity - len) {
      overflow = true;
      return;
    }
    if (count != 0 && bytes != nullptr) {
      memcpy(data + len, bytes, count);
      len += count;
    }
  }

  void writeElemUint8(uint8_t value) {
    writeU8(BT_SDP_UINT8);
    writeU8(value);
  }

  void writeElemUint16(uint16_t value) {
    writeU8(BT_SDP_UINT16);
    writeBe16(value);
  }

  void writeElemUint32(uint32_t value) {
    writeU8(BT_SDP_UINT32);
    writeBe32(value);
  }

  void writeElemBool(bool value) {
    writeU8(BT_SDP_BOOL);
    writeU8(value ? 1u : 0u);
  }

  void writeElemUuid16(uint16_t uuid) {
    writeU8(BT_SDP_UUID16);
    writeBe16(uuid);
  }

  void writeElemTextStr(const uint8_t* text, size_t textLen) {
    if (textLen <= 255u) {
      writeU8(BT_SDP_TEXT_STR8);
      writeU8(static_cast<uint8_t>(textLen));
    } else {
      writeU8(BT_SDP_TEXT_STR16);
      writeBe16(static_cast<uint16_t>(textLen));
    }
    writeBytes(text, textLen);
  }

  void writeElemTextCStr(const char* text) {
    const size_t textLen = text != nullptr ? strlen(text) : 0u;
    writeElemTextStr(reinterpret_cast<const uint8_t*>(text), textLen);
  }

  void writeSeq(const uint8_t* payload, size_t payloadLen) {
    if (payloadLen <= 255u) {
      writeU8(BT_SDP_SEQ8);
      writeU8(static_cast<uint8_t>(payloadLen));
    } else {
      writeU8(BT_SDP_SEQ16);
      writeBe16(static_cast<uint16_t>(payloadLen));
    }
    writeBytes(payload, payloadLen);
  }
};

struct SdpSeqScope {
  SdpWriter* parent;
  size_t reserveOffset;
  SdpSeqScope(SdpWriter& writer)
      : parent(&writer), reserveOffset(writer.len) {
    parent->writeU8(BT_SDP_SEQ16);
    parent->writeBe16(0);
  }
  void finish() {
    if (parent->overflow || parent->len < reserveOffset + 3u) return;
    const size_t payloadLen = parent->len - (reserveOffset + 3u);
    if (payloadLen <= 255u) {
      parent->data[reserveOffset] = BT_SDP_SEQ8;
      parent->data[reserveOffset + 1u] = static_cast<uint8_t>(payloadLen);
      memmove(parent->data + reserveOffset + 2u,
              parent->data + reserveOffset + 3u, payloadLen);
      parent->len -= 1u;
    } else {
      writeBe16(parent->data + reserveOffset + 1u,
                static_cast<uint16_t>(payloadLen));
    }
  }
};

bool attrInRanges(uint16_t attrId, const SdpAttrRange* ranges,
                  size_t rangeCount) {
  for (size_t i = 0; i < rangeCount; ++i) {
    if (attrId >= ranges[i].start && attrId <= ranges[i].end) return true;
  }
  return false;
}

template <typename EmitFn>
bool emitAttrIfSelected(SdpWriter& out, uint16_t attrId,
                        const SdpAttrRange* ranges, size_t rangeCount,
                        EmitFn emitValue) {
  if (!attrInRanges(attrId, ranges, rangeCount)) return false;
  out.writeElemUint16(attrId);
  emitValue(out);
  return true;
}

void writeProtocolDescriptorL2capHidp(SdpWriter& out, uint16_t psm) {
  SdpSeqScope list(out);
  {
    SdpSeqScope l2cap(out);
    l2cap.parent->writeElemUuid16(0x0100);
    l2cap.parent->writeElemUint16(psm);
    l2cap.finish();
  }
  {
    SdpSeqScope hidp(out);
    hidp.parent->writeElemUuid16(0x0011);
    hidp.finish();
  }
  list.finish();
}

bool buildHidRecordAttrList(SdpWriter& out, uint8_t persona,
                            const SdpAttrRange* ranges, size_t rangeCount) {
  SdpSeqScope record(out);
  bool emittedAny = false;
  const char* serviceName = persona == kPersonaGenericHid
      ? "Generic BT Pad"
      : "Adapt Modern";
  const char* providerName = persona == kPersonaGenericHid
      ? "Generic"
      : "MiSTer Addons";

  emittedAny |= emitAttrIfSelected(out, BT_SDP_ATTR_RECORD_HANDLE, ranges, rangeCount,
                     [](SdpWriter& w) { w.writeElemUint32(kHidServiceHandle); });
  emittedAny |= emitAttrIfSelected(out, BT_SDP_ATTR_SVCLASS_ID_LIST, ranges, rangeCount,
                     [](SdpWriter& w) {
                       SdpSeqScope seq(w);
                       w.writeElemUuid16(BT_SDP_HID_SVCLASS);
                       seq.finish();
                     });
  emittedAny |= emitAttrIfSelected(out, BT_SDP_ATTR_PROTO_DESC_LIST, ranges, rangeCount,
                     [](SdpWriter& w) {
                       writeProtocolDescriptorL2capHidp(w, BT_L2CAP_PSM_HID_CTRL);
                     });
  emittedAny |= emitAttrIfSelected(out, BT_SDP_ATTR_BROWSE_GRP_LIST, ranges, rangeCount,
                     [](SdpWriter& w) {
                       SdpSeqScope seq(w);
                       w.writeElemUuid16(BT_SDP_PUBLIC_BROWSE_GROUP);
                       seq.finish();
                     });
  emittedAny |= emitAttrIfSelected(out, BT_SDP_ATTR_LANG_BASE_ATTR_ID_LIST, ranges, rangeCount,
                     [](SdpWriter& w) {
                       SdpSeqScope seq(w);
                       w.writeElemUint16(0x656Eu);
                       w.writeElemUint16(0x006Au);
                       w.writeElemUint16(BT_SDP_PRIMARY_LANG_BASE);
                       seq.finish();
                     });
  emittedAny |= emitAttrIfSelected(out, BT_SDP_ATTR_PROFILE_DESC_LIST, ranges, rangeCount,
                     [](SdpWriter& w) {
                       SdpSeqScope outer(w);
                       SdpSeqScope inner(w);
                       w.writeElemUuid16(BT_SDP_HID_SVCLASS);
                       w.writeElemUint16(0x0100u);
                       inner.finish();
                       outer.finish();
                     });
  emittedAny |= emitAttrIfSelected(out, BT_SDP_ATTR_ADD_PROTO_DESC_LIST, ranges, rangeCount,
                     [](SdpWriter& w) {
                       SdpSeqScope outer(w);
                       writeProtocolDescriptorL2capHidp(w, BT_L2CAP_PSM_HID_INTR);
                       outer.finish();
                     });
  emittedAny |= emitAttrIfSelected(out, BT_SDP_ATTR_SVCNAME_PRIMARY, ranges, rangeCount,
                     [serviceName](SdpWriter& w) { w.writeElemTextCStr(serviceName); });
  emittedAny |= emitAttrIfSelected(out, BT_SDP_ATTR_SVCDESC_PRIMARY, ranges, rangeCount,
                     [](SdpWriter& w) { w.writeElemTextCStr("Gamepad"); });
  emittedAny |= emitAttrIfSelected(out, BT_SDP_ATTR_PROVNAME_PRIMARY, ranges, rangeCount,
                     [providerName](SdpWriter& w) { w.writeElemTextCStr(providerName); });
  emittedAny |= emitAttrIfSelected(out, BT_SDP_ATTR_HID_DEVICE_RELEASE_NUMBER, ranges, rangeCount,
                     [](SdpWriter& w) { w.writeElemUint16(0x0100u); });
  emittedAny |= emitAttrIfSelected(out, BT_SDP_ATTR_HID_PARSER_VERSION, ranges, rangeCount,
                     [](SdpWriter& w) { w.writeElemUint16(0x0111u); });
  emittedAny |= emitAttrIfSelected(out, BT_SDP_ATTR_HID_DEVICE_SUBCLASS, ranges, rangeCount,
                     [](SdpWriter& w) { w.writeElemUint8(0x08u); });
  emittedAny |= emitAttrIfSelected(out, BT_SDP_ATTR_HID_COUNTRY_CODE, ranges, rangeCount,
                     [](SdpWriter& w) { w.writeElemUint8(0x00u); });
  emittedAny |= emitAttrIfSelected(out, BT_SDP_ATTR_HID_VIRTUAL_CABLE, ranges, rangeCount,
                     [](SdpWriter& w) { w.writeElemBool(true); });
  emittedAny |= emitAttrIfSelected(out, BT_SDP_ATTR_HID_RECONNECT_INITIATE, ranges, rangeCount,
                     [](SdpWriter& w) { w.writeElemBool(true); });
  emittedAny |= emitAttrIfSelected(out, BT_SDP_ATTR_HID_DESCRIPTOR_LIST, ranges, rangeCount,
                     [](SdpWriter& w) {
                       SdpSeqScope outer(w);
                       SdpSeqScope entry(w);
                       w.writeElemUint8(0x22u);
                       w.writeElemTextStr(kReportMap, sizeof(kReportMap));
                       entry.finish();
                       outer.finish();
                     });
  emittedAny |= emitAttrIfSelected(out, BT_SDP_ATTR_HID_LANG_ID_BASE_LIST, ranges, rangeCount,
                     [](SdpWriter& w) {
                       SdpSeqScope outer(w);
                       SdpSeqScope entry(w);
                       w.writeElemUint16(0x0409u);
                       w.writeElemUint16(BT_SDP_PRIMARY_LANG_BASE);
                       entry.finish();
                       outer.finish();
                     });
  emittedAny |= emitAttrIfSelected(out, BT_SDP_ATTR_HID_BATTERY_POWER, ranges, rangeCount,
                     [](SdpWriter& w) { w.writeElemBool(false); });
  emittedAny |= emitAttrIfSelected(out, BT_SDP_ATTR_HID_REMOTE_WAKEUP, ranges, rangeCount,
                     [](SdpWriter& w) { w.writeElemBool(true); });
  emittedAny |= emitAttrIfSelected(out, BT_SDP_ATTR_HID_PROFILE_VERSION, ranges, rangeCount,
                     [](SdpWriter& w) { w.writeElemUint16(0x0100u); });
  emittedAny |= emitAttrIfSelected(out, BT_SDP_ATTR_HID_SUPERVISION_TIMEOUT, ranges, rangeCount,
                     [](SdpWriter& w) { w.writeElemUint16(0x1F40u); });
  emittedAny |= emitAttrIfSelected(out, BT_SDP_ATTR_HID_NORMALLY_CONNECTABLE, ranges, rangeCount,
                     [](SdpWriter& w) { w.writeElemBool(true); });
  emittedAny |= emitAttrIfSelected(out, BT_SDP_ATTR_HID_BOOT_DEVICE, ranges, rangeCount,
                     [](SdpWriter& w) { w.writeElemBool(false); });
  emittedAny |= emitAttrIfSelected(out, kSdpAttrHidSsrHostMaxLatency, ranges, rangeCount,
                     [](SdpWriter& w) { w.writeElemUint16(0x0000u); });
  emittedAny |= emitAttrIfSelected(out, kSdpAttrHidSsrHostMinTimeout, ranges, rangeCount,
                     [](SdpWriter& w) { w.writeElemUint16(0x0000u); });

  record.finish();
  return emittedAny;
}

bool buildPnpRecordAttrList(SdpWriter& out, uint8_t persona,
                            const SdpAttrRange* ranges, size_t rangeCount) {
  SdpSeqScope record(out);
  bool emittedAny = false;
  const uint16_t version = persona == kPersonaGenericHid ? 0x0101u : 0x0100u;

  emittedAny |= emitAttrIfSelected(out, BT_SDP_ATTR_RECORD_HANDLE, ranges, rangeCount,
                     [](SdpWriter& w) { w.writeElemUint32(kPnpServiceHandle); });
  emittedAny |= emitAttrIfSelected(out, BT_SDP_ATTR_SVCLASS_ID_LIST, ranges, rangeCount,
                     [](SdpWriter& w) {
                       SdpSeqScope seq(w);
                       w.writeElemUuid16(BT_SDP_PNP_INFO_SVCLASS);
                       seq.finish();
                     });
  emittedAny |= emitAttrIfSelected(out, BT_SDP_ATTR_PROTO_DESC_LIST, ranges, rangeCount,
                     [](SdpWriter& w) {
                       SdpSeqScope list(w);
                       {
                         SdpSeqScope l2cap(w);
                         w.writeElemUuid16(0x0100u);
                         w.writeElemUint16(BT_L2CAP_PSM_SDP);
                         l2cap.finish();
                       }
                       {
                         SdpSeqScope sdp(w);
                         w.writeElemUuid16(0x0001u);
                         sdp.finish();
                       }
                       list.finish();
                     });
  emittedAny |= emitAttrIfSelected(out, BT_SDP_ATTR_BROWSE_GRP_LIST, ranges, rangeCount,
                     [](SdpWriter& w) {
                       SdpSeqScope seq(w);
                       w.writeElemUuid16(BT_SDP_PUBLIC_BROWSE_GROUP);
                       seq.finish();
                     });
  emittedAny |= emitAttrIfSelected(out, BT_SDP_ATTR_SPECIFICATION_ID, ranges, rangeCount,
                     [](SdpWriter& w) { w.writeElemUint16(0x0103u); });
  emittedAny |= emitAttrIfSelected(out, BT_SDP_ATTR_VENDOR_ID, ranges, rangeCount,
                     [](SdpWriter& w) { w.writeElemUint16(0x16D0u); });
  emittedAny |= emitAttrIfSelected(out, BT_SDP_ATTR_PRODUCT_ID, ranges, rangeCount,
                     [](SdpWriter& w) { w.writeElemUint16(0x1460u); });
  emittedAny |= emitAttrIfSelected(out, BT_SDP_ATTR_VERSION, ranges, rangeCount,
                     [version](SdpWriter& w) { w.writeElemUint16(version); });
  emittedAny |= emitAttrIfSelected(out, BT_SDP_ATTR_PRIMARY_RECORD, ranges, rangeCount,
                     [](SdpWriter& w) { w.writeElemBool(true); });
  emittedAny |= emitAttrIfSelected(out, BT_SDP_ATTR_VENDOR_ID_SOURCE, ranges, rangeCount,
                     [](SdpWriter& w) { w.writeElemUint16(0x0002u); });

  record.finish();
  return emittedAny;
}

bool sdpReadDataElemHeader(const uint8_t*& cursor, const uint8_t* end,
                           uint8_t* typeOut, size_t* payloadLenOut) {
  if (cursor == nullptr || cursor >= end) return false;
  const uint8_t descriptor = *cursor++;
  const uint8_t type = static_cast<uint8_t>(descriptor >> 3);
  const uint8_t sizeDesc = static_cast<uint8_t>(descriptor & 0x07u);
  size_t length = 0;

  if (type == 0) {  // NIL
    if (sizeDesc != 0) return false;
    length = 0;
  } else if (type == 1 || type == 2 || type == 3 || type == 5) {
    // UINT, INT, UUID, BOOL
    if (sizeDesc > 4) return false;
    length = static_cast<size_t>(1u) << sizeDesc;
    if (type == 5 && sizeDesc != 0) return false;
  } else if (type == 4 || type == 6 || type == 7 || type == 8) {
    // TEXT_STR, SEQ, ALT, URL_STR
    if (sizeDesc == 5) {
      if (end - cursor < 1) return false;
      length = *cursor++;
    } else if (sizeDesc == 6) {
      if (end - cursor < 2) return false;
      length = readBe16(cursor);
      cursor += 2;
    } else if (sizeDesc == 7) {
      if (end - cursor < 4) return false;
      length = readBe32(cursor);
      cursor += 4;
    } else {
      return false;
    }
  } else {
    return false;
  }

  if (length > static_cast<size_t>(end - cursor)) return false;
  *typeOut = type;
  *payloadLenOut = length;
  return true;
}

bool sdpParseSearchPattern(const uint8_t*& cursor, const uint8_t* end,
                           uint16_t uuids[kSdpMaxPatternUuids],
                           bool matchedFlags[kSdpMaxPatternUuids],
                           size_t* uuidCount) {
  uint8_t seqType = 0;
  size_t seqLen = 0;
  if (!sdpReadDataElemHeader(cursor, end, &seqType, &seqLen) ||
      seqType != 6u) {
    return false;
  }
  const uint8_t* seqEnd = cursor + seqLen;
  size_t count = 0;
  while (cursor < seqEnd) {
    if (count >= kSdpMaxPatternUuids) return false;
    uint8_t elemType = 0;
    size_t elemLen = 0;
    if (!sdpReadDataElemHeader(cursor, seqEnd, &elemType, &elemLen) ||
        elemType != 3u) {
      return false;
    }
    bool standardUuid16 = false;
    uint16_t uuid16 = 0;
    if (elemLen == 2u) {
      uuid16 = readBe16(cursor);
      standardUuid16 = true;
    } else if (elemLen == 4u) {
      const uint32_t uuid32 = readBe32(cursor);
      if ((uuid32 >> 16) == 0u) {
        uuid16 = static_cast<uint16_t>(uuid32);
        standardUuid16 = true;
      }
    } else if (elemLen == 16u) {
      if (cursor[0] == 0x00 && cursor[1] == 0x00 &&
          memcmp(cursor + 4, kBtBaseUuidSuffix,
                 sizeof(kBtBaseUuidSuffix)) == 0) {
        uuid16 = readBe16(cursor + 2);
        standardUuid16 = true;
      }
    } else {
      return false;
    }
    uuids[count] = uuid16;
    matchedFlags[count] = standardUuid16;
    ++count;
    cursor += elemLen;
  }
  if (count == 0) return false;
  *uuidCount = count;
  return true;
}

bool sdpParseAttrIdList(const uint8_t*& cursor, const uint8_t* end,
                        SdpAttrRange ranges[kSdpMaxAttrRanges],
                        size_t* rangeCount) {
  uint8_t seqType = 0;
  size_t seqLen = 0;
  if (!sdpReadDataElemHeader(cursor, end, &seqType, &seqLen) ||
      seqType != 6u) {
    return false;
  }
  const uint8_t* seqEnd = cursor + seqLen;
  size_t count = 0;
  while (cursor < seqEnd) {
    if (count >= kSdpMaxAttrRanges) return false;
    uint8_t elemType = 0;
    size_t elemLen = 0;
    if (!sdpReadDataElemHeader(cursor, seqEnd, &elemType, &elemLen) ||
        elemType != 1u) {
      return false;
    }
    if (elemLen == 2u) {
      const uint16_t id = readBe16(cursor);
      ranges[count++] = {id, id};
    } else if (elemLen == 4u) {
      const uint16_t start = readBe16(cursor);
      const uint16_t finish = readBe16(cursor + 2);
      if (start > finish) return false;
      ranges[count++] = {start, finish};
    } else {
      return false;
    }
    cursor += elemLen;
  }
  if (count == 0) return false;
  *rangeCount = count;
  return true;
}

bool sdpParseContinuationState(const uint8_t* cursor, const uint8_t* end,
                               uint8_t* cstateLen, uint16_t* cstateOffset) {
  if (cursor >= end) return false;
  const uint8_t len = *cursor++;
  if (len > BT_SDP_MAX_PDU_CSTATE_LEN ||
      static_cast<size_t>(end - cursor) != len) {
    return false;
  }
  *cstateLen = len;
  *cstateOffset = len == 2u ? readBe16(cursor) : 0u;
  return true;
}

bool sdpRecordMatchesPattern(uint32_t handle, const uint16_t* uuids,
                             const bool* validUuid16, size_t uuidCount) {
  static constexpr uint16_t kHidUuids[] = {
      BT_SDP_HID_SVCLASS, 0x0100u, 0x0011u, BT_SDP_PUBLIC_BROWSE_GROUP};
  static constexpr uint16_t kPnpUuids[] = {
      BT_SDP_PNP_INFO_SVCLASS, 0x0100u, 0x0001u, BT_SDP_PUBLIC_BROWSE_GROUP};
  const uint16_t* table = handle == kHidServiceHandle ? kHidUuids : kPnpUuids;
  const size_t tableLen = handle == kHidServiceHandle
      ? (sizeof(kHidUuids) / sizeof(kHidUuids[0]))
      : (sizeof(kPnpUuids) / sizeof(kPnpUuids[0]));

  for (size_t i = 0; i < uuidCount; ++i) {
    if (!validUuid16[i]) return false;
    bool found = false;
    for (size_t j = 0; j < tableLen; ++j) {
      if (table[j] == uuids[i]) {
        found = true;
        break;
      }
    }
    if (!found) return false;
  }
  return true;
}

void sendSdpPdu(uint16_t handle, uint16_t dcid, uint8_t opCode, uint16_t tid,
                const uint8_t* params, size_t paramLen) {
  if (sizeof(bt_sdp_hdr) + paramLen > kMaxControlL2capPayload) return;
  uint8_t buffer[kMaxControlL2capPayload] = {};
  buffer[0] = opCode;
  writeBe16(buffer + 1, tid);
  writeBe16(buffer + 3, static_cast<uint16_t>(paramLen));
  if (params != nullptr && paramLen != 0) {
    memcpy(buffer + sizeof(bt_sdp_hdr), params, paramLen);
  }
  (void)sendAclPayload(handle, dcid, buffer, sizeof(bt_sdp_hdr) + paramLen);
}

void sendSdpError(uint16_t handle, uint16_t dcid, uint16_t tid,
                  uint16_t errorCode) {
  uint8_t payload[2] = {};
  writeBe16(payload, errorCode);
  sendSdpPdu(handle, dcid, BT_SDP_ERROR_RSP, tid, payload, sizeof(payload));
}

void sendSdpAttributeSlice(uint16_t handle, uint16_t dcid, uint16_t peerMtu,
                           uint8_t opCode, uint16_t tid,
                           uint16_t maxAttrByteCount, uint8_t cstateLen,
                           uint16_t cstateOffset, const uint8_t* fullData,
                           size_t fullLen) {
  if (cstateLen != 0 && (cstateLen != 2u || cstateOffset == 0 ||
                         cstateOffset >= fullLen)) {
    sendSdpError(handle, dcid, tid, BT_SDP_INVALID_CSTATE);
    return;
  }
  const size_t offset = cstateLen == 0 ? 0u : static_cast<size_t>(cstateOffset);
  const size_t cappedMtu = std::min<size_t>(
      std::max<size_t>(peerMtu, kMinL2capMtu), kMaxControlL2capPayload);
  const size_t overhead = sizeof(bt_sdp_hdr) + sizeof(bt_sdp_att_rsp) + 3u;
  if (cappedMtu <= overhead) {
    sendSdpError(handle, dcid, tid, BT_SDP_INVALID_PDU_SIZE);
    return;
  }
  const size_t maxL2capAttrChunk = cappedMtu - overhead;
  const size_t remaining = fullLen - offset;
  const size_t chunkLen = std::min<size_t>(
      remaining, std::min<size_t>(maxAttrByteCount, maxL2capAttrChunk));

  uint8_t params[kMaxControlL2capPayload] = {};
  writeBe16(params, static_cast<uint16_t>(chunkLen));
  if (chunkLen != 0) {
    memcpy(params + sizeof(bt_sdp_att_rsp), fullData + offset, chunkLen);
  }
  const size_t nextOffset = offset + chunkLen;
  size_t cstateBytes = 1u;
  if (nextOffset < fullLen) {
    params[sizeof(bt_sdp_att_rsp) + chunkLen] = 2u;
    writeBe16(params + sizeof(bt_sdp_att_rsp) + chunkLen + 1u,
              static_cast<uint16_t>(nextOffset));
    cstateBytes = 3u;
  } else {
    params[sizeof(bt_sdp_att_rsp) + chunkLen] = 0u;
  }
  sendSdpPdu(handle, dcid, opCode, tid, params,
             sizeof(bt_sdp_att_rsp) + chunkLen + cstateBytes);
}

void handleSdpPdu(uint16_t handle, uint16_t dcid, uint16_t peerMtu,
                  uint8_t persona, const uint8_t* sdu, size_t sduLen) {
  if (sduLen < sizeof(bt_sdp_hdr)) return;
  const uint8_t opCode = sdu[0];
  const uint16_t tid = readBe16(sdu + 1);
  const uint16_t paramLen = readBe16(sdu + 3);
  if (sizeof(bt_sdp_hdr) + paramLen != sduLen) {
    sendSdpError(handle, dcid, tid, BT_SDP_INVALID_PDU_SIZE);
    return;
  }
  const uint8_t* cursor = sdu + sizeof(bt_sdp_hdr);
  const uint8_t* end = cursor + paramLen;

  switch (opCode) {
    case BT_SDP_SVC_SEARCH_REQ: {
      uint16_t uuids[kSdpMaxPatternUuids] = {};
      bool validUuid16[kSdpMaxPatternUuids] = {};
      size_t uuidCount = 0;
      if (!sdpParseSearchPattern(cursor, end, uuids, validUuid16,
                                 &uuidCount) ||
          end - cursor < 3) {
        sendSdpError(handle, dcid, tid, BT_SDP_INVALID_SYNTAX);
        return;
      }
      const uint16_t maxRecords = readBe16(cursor);
      cursor += 2;
      uint8_t cstateLen = 0;
      uint16_t cstateOffset = 0;
      if (!sdpParseContinuationState(cursor, end, &cstateLen, &cstateOffset)) {
        sendSdpError(handle, dcid, tid, BT_SDP_INVALID_SYNTAX);
        return;
      }
      if (maxRecords == 0) {
        sendSdpError(handle, dcid, tid, BT_SDP_INVALID_SYNTAX);
        return;
      }
      if (cstateLen != 0) {
        sendSdpError(handle, dcid, tid, BT_SDP_INVALID_CSTATE);
        return;
      }
      uint32_t matches[2] = {};
      uint16_t matchCount = 0;
      for (uint32_t svcHandle : {kHidServiceHandle, kPnpServiceHandle}) {
        if (sdpRecordMatchesPattern(svcHandle, uuids, validUuid16, uuidCount)) {
          matches[matchCount++] = svcHandle;
        }
      }
      const uint16_t returnedCount = std::min(matchCount, maxRecords);
      uint8_t params[4 + 2 * 4 + 1] = {};
      writeBe16(params + 0, matchCount);
      writeBe16(params + 2, returnedCount);
      for (uint16_t i = 0; i < returnedCount; ++i) {
        writeBe32(params + 4u + i * 4u, matches[i]);
      }
      params[4u + returnedCount * 4u] = 0u;
      sendSdpPdu(handle, dcid, BT_SDP_SVC_SEARCH_RSP, tid, params,
                 5u + returnedCount * 4u);
      break;
    }
    case BT_SDP_SVC_ATTR_REQ: {
      if (end - cursor < 6) {
        sendSdpError(handle, dcid, tid, BT_SDP_INVALID_SYNTAX);
        return;
      }
      const uint32_t recordHandle = readBe32(cursor);
      cursor += 4;
      const uint16_t maxAttrBytes = readBe16(cursor);
      cursor += 2;
      if (maxAttrBytes < 7u) {
        sendSdpError(handle, dcid, tid, BT_SDP_INVALID_PDU_SIZE);
        return;
      }
      SdpAttrRange ranges[kSdpMaxAttrRanges] = {};
      size_t rangeCount = 0;
      uint8_t cstateLen = 0;
      uint16_t cstateOffset = 0;
      if (!sdpParseAttrIdList(cursor, end, ranges, &rangeCount) ||
          !sdpParseContinuationState(cursor, end, &cstateLen, &cstateOffset)) {
        sendSdpError(handle, dcid, tid, BT_SDP_INVALID_SYNTAX);
        return;
      }
      if (recordHandle != kHidServiceHandle &&
          recordHandle != kPnpServiceHandle) {
        sendSdpError(handle, dcid, tid, BT_SDP_INVALID_RECORD_HANDLE);
        return;
      }
      uint8_t buffer[kSdpBuildCapacity] = {};
      SdpWriter writer{};
      writer.init(buffer, sizeof(buffer));
      if (recordHandle == kHidServiceHandle) {
        buildHidRecordAttrList(writer, persona, ranges, rangeCount);
      } else {
        buildPnpRecordAttrList(writer, persona, ranges, rangeCount);
      }
      if (writer.overflow) {
        sendSdpError(handle, dcid, tid, BT_SDP_INVALID_PDU_SIZE);
        return;
      }
      sendSdpAttributeSlice(handle, dcid, peerMtu, BT_SDP_SVC_ATTR_RSP, tid,
                            maxAttrBytes, cstateLen, cstateOffset,
                            writer.data, writer.len);
      break;
    }
    case BT_SDP_SVC_SEARCH_ATTR_REQ: {
      uint16_t uuids[kSdpMaxPatternUuids] = {};
      bool validUuid16[kSdpMaxPatternUuids] = {};
      size_t uuidCount = 0;
      if (!sdpParseSearchPattern(cursor, end, uuids, validUuid16,
                                 &uuidCount) ||
          end - cursor < 2) {
        sendSdpError(handle, dcid, tid, BT_SDP_INVALID_SYNTAX);
        return;
      }
      const uint16_t maxAttrBytes = readBe16(cursor);
      cursor += 2;
      if (maxAttrBytes < 7u) {
        sendSdpError(handle, dcid, tid, BT_SDP_INVALID_PDU_SIZE);
        return;
      }
      SdpAttrRange ranges[kSdpMaxAttrRanges] = {};
      size_t rangeCount = 0;
      uint8_t cstateLen = 0;
      uint16_t cstateOffset = 0;
      if (!sdpParseAttrIdList(cursor, end, ranges, &rangeCount) ||
          !sdpParseContinuationState(cursor, end, &cstateLen, &cstateOffset)) {
        sendSdpError(handle, dcid, tid, BT_SDP_INVALID_SYNTAX);
        return;
      }
      uint8_t buffer[kSdpBuildCapacity] = {};
      SdpWriter writer{};
      writer.init(buffer, sizeof(buffer));
      {
        SdpSeqScope outer(writer);
        if (sdpRecordMatchesPattern(kHidServiceHandle, uuids, validUuid16,
                                    uuidCount)) {
          const size_t beforeHid = writer.len;
          if (!buildHidRecordAttrList(writer, persona, ranges, rangeCount) &&
              !writer.overflow) {
            writer.len = beforeHid;
          }
        }
        if (sdpRecordMatchesPattern(kPnpServiceHandle, uuids, validUuid16,
                                    uuidCount)) {
          const size_t beforePnp = writer.len;
          if (!buildPnpRecordAttrList(writer, persona, ranges, rangeCount) &&
              !writer.overflow) {
            writer.len = beforePnp;
          }
        }
        outer.finish();
      }
      if (writer.overflow) {
        sendSdpError(handle, dcid, tid, BT_SDP_INVALID_PDU_SIZE);
        return;
      }
      sendSdpAttributeSlice(handle, dcid, peerMtu, BT_SDP_SVC_SEARCH_ATTR_RSP,
                            tid, maxAttrBytes, cstateLen, cstateOffset,
                            writer.data, writer.len);
      break;
    }
    default:
      sendSdpError(handle, dcid, tid, BT_SDP_INVALID_SYNTAX);
      break;
  }
}

// ---- HIDP Server ------------------------------------------------------------

void sendHidpHandshake(uint16_t handle, uint16_t ctrlDcid, uint8_t result) {
  if (ctrlDcid == 0) return;
  const uint8_t payload = static_cast<uint8_t>(
      (kHidpTransHandshake << 4) | (result & 0x0Fu));
  (void)sendAclPayload(handle, ctrlDcid, &payload, sizeof(payload));
}

void handleHidControlPdu(uint16_t handle, uint16_t ctrlDcid,
                         const uint8_t* sdu, size_t sduLen) {
  if (sduLen < 1u || ctrlDcid == 0) return;
  const uint8_t header = sdu[0];
  const uint8_t transaction = static_cast<uint8_t>(header >> 4);
  const uint8_t param = static_cast<uint8_t>(header & 0x0Fu);

  switch (transaction) {
    case kHidpTransControl:
      if (param == kHidpCtrlHardReset || param == kHidpCtrlSoftReset) {
        portENTER_CRITICAL(&stateMux);
        if (handle == connectionHandle) {
          protocolMode = 1;
          idleRate = 0;
          rumbleLeft = 0;
          rumbleRight = 0;
          ++statusSequence;
        }
        portEXIT_CRITICAL(&stateMux);
      } else if (param == kHidpCtrlVirtualCableUnplug) {
        portENTER_CRITICAL(&stateMux);
        if (handle == connectionHandle) {
          resetL2capChannel(hidCtrlChan, kHidCtrlScid);
          resetL2capChannel(hidIntrChan, kHidIntrScid);
          refreshHidReadyLocked();
          ++statusSequence;
        }
        portEXIT_CRITICAL(&stateMux);
      } else if (param != kHidpCtrlNop && param != kHidpCtrlSuspend &&
                 param != kHidpCtrlExitSuspend) {
        sendHidpHandshake(handle, ctrlDcid, kHidpHandshakeErrInvalidParameter);
      }
      break;

    case kHidpTransGetReport: {
      bool secure = false;
      HidGamepadInputReport inputCopy{};
      uint8_t outL = 0;
      uint8_t outR = 0;
      portENTER_CRITICAL(&stateMux);
      secure = encrypted && handle == connectionHandle;
      inputCopy = latestReport;
      outL = rumbleLeft;
      outR = rumbleRight;
      portEXIT_CRITICAL(&stateMux);
      if (!secure) {
        sendHidpHandshake(handle, ctrlDcid, kHidpHandshakeErrFatal);
        return;
      }
      const bool hasSize = (param & 0x08u) != 0;
      const uint8_t reportType = static_cast<uint8_t>(param & 0x03u);
      uint16_t maxBytes = UINT16_MAX;
      uint8_t reportId =
          reportType == 2u ? kReportIdOutput : kReportIdInput;
      if (hasSize) {
        if (sduLen >= 4u) {
          reportId = sdu[1];
          maxBytes = readLe16(sdu + 2);
        } else if (sduLen == 3u) {
          maxBytes = readLe16(sdu + 1);
        } else {
          sendHidpHandshake(handle, ctrlDcid, kHidpHandshakeErrInvalidParameter);
          return;
        }
      } else if (sduLen >= 2u) {
        reportId = sdu[1];
      }
      if (reportType == 1u && reportId == kReportIdInput) {
        uint8_t reply[2 + sizeof(HidGamepadInputReport)] = {};
        reply[0] = BT_HIDP_DATA_IN;
        reply[1] = kReportIdInput;
        memcpy(reply + 2, &inputCopy, sizeof(inputCopy));
        const size_t totalPayload =
            std::min<size_t>(sizeof(reply) - 1u, maxBytes);
        (void)sendAclPayload(handle, ctrlDcid, reply, 1u + totalPayload);
      } else if (reportType == 2u && reportId == kReportIdOutput) {
        uint8_t reply[4] = {BT_HIDP_DATA_OUT, kReportIdOutput, outL, outR};
        const size_t totalPayload =
            std::min<size_t>(sizeof(reply) - 1u, maxBytes);
        (void)sendAclPayload(handle, ctrlDcid, reply, 1u + totalPayload);
      } else {
        sendHidpHandshake(handle, ctrlDcid, kHidpHandshakeErrInvalidReportId);
      }
      break;
    }

    case kHidpTransSetReport: {
      bool secure = false;
      portENTER_CRITICAL(&stateMux);
      secure = encrypted && handle == connectionHandle;
      portEXIT_CRITICAL(&stateMux);
      if (!secure) {
        sendHidpHandshake(handle, ctrlDcid, kHidpHandshakeErrFatal);
        return;
      }
      const uint8_t reportType = static_cast<uint8_t>(param & 0x03u);
      if (reportType != 2u || sduLen < 4u || sdu[1] != kReportIdOutput) {
        sendHidpHandshake(
            handle, ctrlDcid,
            (sduLen >= 2u && sdu[1] != kReportIdOutput)
                ? kHidpHandshakeErrInvalidReportId
                : kHidpHandshakeErrInvalidParameter);
        return;
      }
      portENTER_CRITICAL(&stateMux);
      if (handle == connectionHandle) {
        rumbleLeft = sdu[2];
        rumbleRight = sdu[3];
        ++statusSequence;
      }
      portEXIT_CRITICAL(&stateMux);
      sendHidpHandshake(handle, ctrlDcid, kHidpHandshakeSuccessful);
      break;
    }

    case kHidpTransGetProtocol: {
      uint8_t mode = 1;
      portENTER_CRITICAL(&stateMux);
      mode = protocolMode;
      portEXIT_CRITICAL(&stateMux);
      const uint8_t reply[2] = {kHidpDataOther, mode};
      (void)sendAclPayload(handle, ctrlDcid, reply, sizeof(reply));
      break;
    }

    case kHidpTransSetProtocol: {
      const uint8_t requested = static_cast<uint8_t>(param & 0x01u);
      portENTER_CRITICAL(&stateMux);
      if (handle == connectionHandle) {
        protocolMode = requested;
        ++statusSequence;
      }
      portEXIT_CRITICAL(&stateMux);
      sendHidpHandshake(handle, ctrlDcid, kHidpHandshakeSuccessful);
      break;
    }

    case kHidpTransGetIdle: {
      uint8_t rate = 0;
      portENTER_CRITICAL(&stateMux);
      rate = idleRate;
      portEXIT_CRITICAL(&stateMux);
      const uint8_t reply[2] = {kHidpDataOther, rate};
      (void)sendAclPayload(handle, ctrlDcid, reply, sizeof(reply));
      break;
    }

    case kHidpTransSetIdle:
      if (sduLen < 2u) {
        sendHidpHandshake(handle, ctrlDcid, kHidpHandshakeErrInvalidParameter);
        return;
      }
      portENTER_CRITICAL(&stateMux);
      if (handle == connectionHandle) {
        idleRate = sdu[1];
      }
      portEXIT_CRITICAL(&stateMux);
      sendHidpHandshake(handle, ctrlDcid, kHidpHandshakeSuccessful);
      break;

    default:
      sendHidpHandshake(handle, ctrlDcid, kHidpHandshakeErrUnsupportedRequest);
      break;
  }
}

void handleHidInterruptPdu(uint16_t handle, const uint8_t* sdu, size_t sduLen) {
  if (sduLen < 4u || sdu[0] != BT_HIDP_DATA_OUT || sdu[1] != kReportIdOutput) {
    return;
  }
  portENTER_CRITICAL(&stateMux);
  if (handle == connectionHandle && encrypted) {
    rumbleLeft = sdu[2];
    rumbleRight = sdu[3];
    ++statusSequence;
  }
  portEXIT_CRITICAL(&stateMux);
}

// ---- L2CAP BR/EDR Signaling Server ------------------------------------------

L2capChannel* allocateSdpChannelLocked(uint16_t dcid) {
  for (size_t i = 0; i < kSdpChannelCount; ++i) {
    if (sdpChannels[i].open && sdpChannels[i].dcid == dcid) {
      resetL2capChannel(
          sdpChannels[i], static_cast<uint16_t>(kSdpScidBase + i));
      return &sdpChannels[i];
    }
  }
  for (size_t i = 0; i < kSdpChannelCount; ++i) {
    if (!sdpChannels[i].open && !sdpChannels[i].connPending) {
      return &sdpChannels[i];
    }
  }
  const size_t recycled = nextSdpRecycleIndex;
  nextSdpRecycleIndex =
      static_cast<uint8_t>((nextSdpRecycleIndex + 1u) % kSdpChannelCount);
  resetL2capChannel(
      sdpChannels[recycled], static_cast<uint16_t>(kSdpScidBase + recycled));
  return &sdpChannels[recycled];
}

void handleL2capSignaling(uint16_t handle, const uint8_t* sdu, size_t sduLen) {
  if (sduLen < sizeof(bt_l2cap_sig_hdr)) return;
  const uint8_t code = sdu[0];
  const uint8_t ident = sdu[1];
  const uint16_t sigLen = readLe16(sdu + 2);
  if (sizeof(bt_l2cap_sig_hdr) + sigLen > sduLen) return;
  const uint8_t* sigData = sdu + sizeof(bt_l2cap_sig_hdr);

  switch (code) {
    case BT_L2CAP_ECHO_REQ:
      sendL2capSignaling(handle, BT_L2CAP_ECHO_RSP, ident, sigData, sigLen);
      break;

    case BT_L2CAP_INFO_REQ: {
      if (sigLen < sizeof(bt_l2cap_info_req)) return;
      const uint16_t infoType = readLe16(sigData);
      if (infoType == BT_L2CAP_INFO_FEAT_MASK) {
        uint8_t rsp[8] = {};
        writeLe16(rsp + 0, infoType);
        writeLe16(rsp + 2, BT_L2CAP_INFO_SUCCESS);
        sendL2capSignaling(handle, BT_L2CAP_INFO_RSP, ident, rsp, sizeof(rsp));
      } else if (infoType == BT_L2CAP_INFO_FIXED_CHAN) {
        uint8_t rsp[12] = {};
        writeLe16(rsp + 0, infoType);
        writeLe16(rsp + 2, BT_L2CAP_INFO_SUCCESS);
        rsp[4] = 0x02u;  // L2CAP signaling fixed channel 0x0001
        sendL2capSignaling(handle, BT_L2CAP_INFO_RSP, ident, rsp, sizeof(rsp));
      } else {
        uint8_t rsp[4] = {};
        writeLe16(rsp + 0, infoType);
        writeLe16(rsp + 2, BT_L2CAP_INFO_NOTSUPP);
        sendL2capSignaling(handle, BT_L2CAP_INFO_RSP, ident, rsp, sizeof(rsp));
      }
      break;
    }

    case BT_L2CAP_CONN_REQ: {
      if (sigLen < sizeof(bt_l2cap_conn_req)) return;
      const uint16_t psm = readLe16(sigData + 0);
      const uint16_t remoteScid = readLe16(sigData + 2);
      if (remoteScid == 0) {
        sendL2capConnRsp(handle, ident, 0, remoteScid,
                         BT_L2CAP_BR_ERR_INVALID_SCID, BT_L2CAP_CS_NO_INFO);
        return;
      }
      uint16_t localScid = 0;
      uint16_t result = BT_L2CAP_BR_ERR_PSM_NOT_SUPP;
      uint8_t confIdent = 0;
      portENTER_CRITICAL(&stateMux);
      if (enabled && connected && handle == connectionHandle) {
        L2capChannel* ch = nullptr;
        if (psm == BT_L2CAP_PSM_SDP) {
          ch = allocateSdpChannelLocked(remoteScid);
        } else if (psm == BT_L2CAP_PSM_HID_CTRL) {
          resetL2capChannel(hidCtrlChan, kHidCtrlScid);
          ch = &hidCtrlChan;
        } else if (psm == BT_L2CAP_PSM_HID_INTR) {
          resetL2capChannel(hidIntrChan, kHidIntrScid);
          ch = &hidIntrChan;
        }
        if (ch != nullptr) {
          ch->open = true;
          ch->connPending = false;
          ch->confReqSent = true;
          ch->localConfigured = false;
          ch->remoteConfigured = false;
          ch->dcid = remoteScid;
          ch->peerMtu = kDefaultL2capMtu;
          localScid = ch->scid;
          result = BT_L2CAP_BR_SUCCESS;
          confIdent = nextL2capTxIdentLocked();
          refreshHidReadyLocked();
          ++statusSequence;
        }
      }
      portEXIT_CRITICAL(&stateMux);
      sendL2capConnRsp(handle, ident, localScid, remoteScid,
                       result, BT_L2CAP_CS_NO_INFO);
      if (result == BT_L2CAP_BR_SUCCESS) {
        sendL2capConfReq(handle, confIdent, remoteScid);
      }
      break;
    }

    case BT_L2CAP_CONN_RSP: {
      if (sigLen < sizeof(bt_l2cap_conn_rsp)) return;
      const uint16_t dcid = readLe16(sigData + 0);
      const uint16_t scid = readLe16(sigData + 2);
      const uint16_t result = readLe16(sigData + 4);
      bool sendConfReq = false;
      uint16_t confDcid = 0;
      uint8_t confIdent = 0;
      portENTER_CRITICAL(&stateMux);
      if (enabled && connected && handle == connectionHandle) {
        L2capChannel* ch = findChannelByScidLocked(scid);
        if (ch != nullptr && ch->connPending) {
          if (result == BT_L2CAP_BR_SUCCESS) {
            ch->open = true;
            ch->connPending = false;
            ch->dcid = dcid;
            if (!ch->confReqSent) {
              ch->confReqSent = true;
              confIdent = nextL2capTxIdentLocked();
              confDcid = dcid;
              sendConfReq = true;
            }
            ++statusSequence;
          } else if (result != BT_L2CAP_BR_PENDING) {
            resetL2capChannel(*ch, scid);
            refreshHidReadyLocked();
            ++statusSequence;
          }
        }
      }
      portEXIT_CRITICAL(&stateMux);
      if (sendConfReq && confDcid != 0) {
        sendL2capConfReq(handle, confIdent, confDcid);
      }
      break;
    }

    case BT_L2CAP_CONF_REQ: {
      if (sigLen < sizeof(bt_l2cap_conf_req)) return;
      const uint16_t dcid = readLe16(sigData + 0);
      const uint16_t flags = readLe16(sigData + 2);
      const uint8_t* opt = sigData + 4;
      size_t remaining = sigLen - 4u;
      bool hasMtu = false;
      uint16_t mtu = kDefaultL2capMtu;
      while (remaining >= 2u) {
        const uint8_t type = opt[0];
        const uint8_t optLen = opt[1];
        if (2u + optLen > remaining) return;
        if ((type & BT_L2CAP_CONF_MASK) == BT_L2CAP_CONF_OPT_MTU &&
            optLen == sizeof(uint16_t)) {
          mtu = std::max<uint16_t>(kMinL2capMtu, readLe16(opt + 2));
          hasMtu = true;
        }
        opt += 2u + optLen;
        remaining -= 2u + optLen;
      }

      uint16_t replyScid = 0;
      bool validChannel = false;
      bool notifyReadyNow = false;
      bool startIntrReq = false;
      uint8_t intrIdent = 0;
      portENTER_CRITICAL(&stateMux);
      if (enabled && connected && handle == connectionHandle) {
        L2capChannel* ch = findChannelByScidLocked(dcid);
        if (ch != nullptr && ch->open && ch->dcid != 0) {
          validChannel = true;
          replyScid = ch->dcid;
          if (hasMtu) ch->peerMtu = mtu;
          if ((flags & 0x0001u) == 0) {
            ch->remoteConfigured = true;
          }
          const bool wasReady = notifyEnabled;
          refreshHidReadyLocked();
          notifyReadyNow = !wasReady && notifyEnabled;
          if (initiatedConnection && ch == &hidCtrlChan &&
              channelReady(hidCtrlChan) && !hidIntrChan.open &&
              !hidIntrChan.connPending && !intrConnInitiated) {
            intrConnInitiated = true;
            hidIntrChan.connPending = true;
            intrIdent = nextL2capTxIdentLocked();
            startIntrReq = true;
          }
          ++statusSequence;
        }
      }
      portEXIT_CRITICAL(&stateMux);
      if (validChannel) {
        sendL2capConfRsp(handle, ident, replyScid,
                         static_cast<uint16_t>(flags & 0x0001u),
                         BT_L2CAP_CONF_SUCCESS, hasMtu, mtu);
      }
      if (startIntrReq) {
        sendL2capConnReq(handle, intrIdent, BT_L2CAP_PSM_HID_INTR,
                         kHidIntrScid);
      }
      if (notifyReadyNow) {
        adapt_bt_output_task();
      }
      break;
    }

    case BT_L2CAP_CONF_RSP: {
      if (sigLen < sizeof(bt_l2cap_conf_rsp)) return;
      const uint16_t scid = readLe16(sigData + 0);
      const uint16_t flags = readLe16(sigData + 2);
      const uint16_t result = readLe16(sigData + 4);
      bool notifyReadyNow = false;
      bool startIntrReq = false;
      uint8_t intrIdent = 0;
      portENTER_CRITICAL(&stateMux);
      if (enabled && connected && handle == connectionHandle) {
        L2capChannel* ch = findChannelByScidLocked(scid);
        if (ch != nullptr && ch->open) {
          if (result == BT_L2CAP_CONF_SUCCESS && (flags & 0x0001u) == 0) {
            ch->localConfigured = true;
            const bool wasReady = notifyEnabled;
            refreshHidReadyLocked();
            notifyReadyNow = !wasReady && notifyEnabled;
            if (initiatedConnection && ch == &hidCtrlChan &&
                channelReady(hidCtrlChan) && !hidIntrChan.open &&
                !hidIntrChan.connPending && !intrConnInitiated) {
              intrConnInitiated = true;
              hidIntrChan.connPending = true;
              intrIdent = nextL2capTxIdentLocked();
              startIntrReq = true;
            }
            ++statusSequence;
          } else if (result != BT_L2CAP_CONF_SUCCESS &&
                     result != kL2capConfPending) {
            resetL2capChannel(*ch, ch->scid);
            refreshHidReadyLocked();
            ++statusSequence;
          }
        }
      }
      portEXIT_CRITICAL(&stateMux);
      if (startIntrReq) {
        sendL2capConnReq(handle, intrIdent, BT_L2CAP_PSM_HID_INTR,
                         kHidIntrScid);
      }
      if (notifyReadyNow) {
        adapt_bt_output_task();
      }
      break;
    }

    case BT_L2CAP_DISCONN_REQ: {
      if (sigLen < sizeof(bt_l2cap_disconn_req)) return;
      const uint16_t dcid = readLe16(sigData + 0);
      const uint16_t scid = readLe16(sigData + 2);
      bool matched = false;
      portENTER_CRITICAL(&stateMux);
      if (enabled && connected && handle == connectionHandle) {
        L2capChannel* ch = findChannelByScidLocked(dcid);
        if (ch != nullptr && (ch->open || ch->connPending) &&
            ch->dcid == scid) {
          matched = true;
          resetL2capChannel(*ch, ch->scid);
          refreshHidReadyLocked();
          ++statusSequence;
        }
      }
      portEXIT_CRITICAL(&stateMux);
      if (matched) {
        sendL2capDisconnRsp(handle, ident, dcid, scid);
      } else {
        uint8_t rej[6] = {};
        writeLe16(rej + 0, BT_L2CAP_REJ_INVALID_CID);
        writeLe16(rej + 2, dcid);
        writeLe16(rej + 4, scid);
        sendL2capSignaling(handle, BT_L2CAP_CMD_REJECT, ident,
                           rej, sizeof(rej));
      }
      break;
    }

    default:
      break;
  }
}

void closeConnectionLocked(uint32_t currentMs) {
  advanceConnectionGenerationLocked();
  resetRadioDiagnosticsLocked();
  resetHciConnectionFlowLocked();
  resetAllChannelsLocked();
  if (connectionOpenedAtMs != 0) {
    lastConnectionMs =
        static_cast<uint32_t>(currentMs - connectionOpenedAtMs);
  }
  connectionOpenedAtMs = 0;
  ++disconnectCount;
  connected = false;
  authenticated = false;
  encrypted = false;
  bonded = storedBondValid && storedBond.is_classic != 0;
  notifyEnabled = false;
  forceNotify = false;
  hciAclOutstandingCount = 0;
  connectionHandle = 0;
  protocolMode = 1;
  idleRate = 0;
  peerAddressType = 0;
  memset(peerAddress, 0, sizeof(peerAddress));
  rumbleLeft = 0;
  rumbleRight = 0;
  advertising = false;
  securityActivityAtMs = 0;
  securityTimedOut = false;
  securityDisconnectPending = false;
  currentPeerUsesStoredBond = false;
  initiatedConnection = false;
  authAttempted = false;
  initiateAuthPending = false;
  initiateEncryptPending = false;
  qosSetupRequested = false;
  qosSetupPending = false;
  ctrlConnInitiated = false;
  intrConnInitiated = false;
  ctrlConnectDueAtMs = 0;
}

}  // namespace

extern "C" bool adapt_bt_output_enabled(void) {
  portENTER_CRITICAL(&stateMux);
  const bool result = enabled;
  portEXIT_CRITICAL(&stateMux);
  return result;
}

extern "C" bool adapt_bt_output_bonded(void) {
  portENTER_CRITICAL(&stateMux);
  const bool result = storedBondValid && storedBond.is_classic != 0;
  portEXIT_CRITICAL(&stateMux);
  return result;
}

extern "C" void adapt_bt_output_set_enabled(bool value) {
  if (value) {
    ensureNotifyPacingTimer();
  } else {
    stopNotifyPacingTimer();
  }
  AdaptBtOutputBond loadedBond{};
  const bool loaded = value && adapt_bt_output_bond_load(&loadedBond) &&
      loadedBond.is_classic != 0;
  portENTER_CRITICAL(&stateMux);
  const bool starting = value && !enabled;
  const bool lifecycleChange = value != enabled;
  if (lifecycleChange) {
    advanceConnectionGenerationLocked();
    resetHciConnectionFlowLocked();
    resetAllChannelsLocked();
  }
  enabled = value;
  if (starting) {
    resetLinkDiagnosticsLocked();
    lastNotifiedSequence = 0;
    reconnectAttempted = false;
    qosSetupRequested = false;
    qosSetupPending = false;
  }
  // READY remains false until HCI confirms scan enable, reconnect page, or an
  // active Classic ACL connection.
  advertising = false;
  reconnectActive = false;
  if (value) {
    storedBond = loaded ? loadedBond : AdaptBtOutputBond{};
    storedBondValid = loaded;
    bonded = loaded;
    reconnectPending = loaded && !reconnectAttempted;
    reconnectDueAtMs = 0;
  }
  if (!value) {
    connected = false;
    authenticated = false;
    encrypted = false;
    bonded = storedBondValid && storedBond.is_classic != 0;
    notifyEnabled = false;
    connectionHandle = 0;
    protocolMode = 1;
    idleRate = 0;
    peerAddressType = 0;
    memset(peerAddress, 0, sizeof(peerAddress));
    rumbleLeft = 0;
    rumbleRight = 0;
    securityActivityAtMs = 0;
    securityTimedOut = false;
    securityDisconnectPending = false;
    currentPeerUsesStoredBond = false;
    connectionOpenedAtMs = 0;
    connectionParamsValid = false;
    initiatedConnection = false;
    authAttempted = false;
    initiateAuthPending = false;
    initiateEncryptPending = false;
    qosSetupRequested = false;
    qosSetupPending = false;
    ctrlConnInitiated = false;
    intrConnInitiated = false;
    ctrlConnectDueAtMs = 0;
    reconnectPending = false;
    reconnectDueAtMs = 0;
    reconnectAttempted = false;
  }
  ++statusSequence;
  portEXIT_CRITICAL(&stateMux);
}

extern "C" bool adapt_bt_output_ready(void) {
  portENTER_CRITICAL(&stateMux);
  const bool result = enabled && (advertising || connected || reconnectActive);
  portEXIT_CRITICAL(&stateMux);
  return result;
}

extern "C" void adapt_bt_output_set_advertising(bool value) {
  const uint32_t currentMs = nowMs();
  portENTER_CRITICAL(&stateMux);
  advertising = value;
  if (value && enabled && !connected && storedBondValid &&
      storedBond.is_classic != 0 && !reconnectAttempted && reconnectPending &&
      reconnectDueAtMs == 0) {
    reconnectDueAtMs = currentMs + kReconnectDelayMs;
  }
  ++statusSequence;
  portEXIT_CRITICAL(&stateMux);
}

extern "C" void adapt_bt_output_connection_open(
    bt_dev* device, uint16_t handle, const uint8_t peer[6],
    uint16_t interval, uint16_t latency,
    uint16_t supervisionTimeout) {
  if (device == nullptr) return;
  device->acl_handle = handle;
  atomic_set_bit(&device->flags, BT_DEV_DEVICE_FOUND);
  atomic_clear_bit(&device->flags, BT_DEV_IS_BLE);
  const uint32_t currentMs = nowMs();
  portENTER_CRITICAL(&stateMux);
  connected = true;
  advertising = false;
  reconnectPending = false;
  reconnectActive = false;
  authenticated = false;
  encrypted = false;
  advanceConnectionGenerationLocked();
  resetRadioDiagnosticsLocked();
  resetHciConnectionFlowLocked();
  resetAllChannelsLocked();
  connectionHandle = handle;
  protocolMode = 1;
  idleRate = 0;
  connectionOpenedAtMs = currentMs;
  lastSentAtMs = 0;
  lastSentSequence = 0;
  lastNotifyAtUs = 0;
  lastNotifiedSequence = 0;
  hciAclOutstandingCount = 0;
  lastHciCompletionAtMs = 0;
  initialConnectionInterval = interval != 0 ? interval : 1u;
  initialConnectionLatency = latency;
  initialSupervisionTimeout =
      supervisionTimeout != 0 ? supervisionTimeout : 600u;
  currentConnectionInterval = initialConnectionInterval;
  currentConnectionLatency = initialConnectionLatency;
  currentSupervisionTimeout = initialSupervisionTimeout;
  connectionParamsValid = true;
  ++connectionCount;
  if (peer != nullptr) memcpy(peerAddress, peer, sizeof(peerAddress));
  currentPeerUsesStoredBond = false;
  const bool matchingBond = storedBondMatchesCurrentPeerLocked();
  peerAddressType = matchingBond ? storedBond.peer_addr_type : 0u;
  bonded = matchingBond;
  notifyEnabled = false;
  forceNotify = false;
  securityActivityAtMs = currentMs != 0 ? currentMs : 1u;
  securityTimedOut = false;
  securityDisconnectPending = false;
  initiatedConnection = false;
  authAttempted = false;
  initiateAuthPending = false;
  initiateEncryptPending = false;
  qosSetupRequested = false;
  qosSetupPending = false;
  ctrlConnInitiated = false;
  intrConnInitiated = false;
  ctrlConnectDueAtMs = 0;
  ++statusSequence;
  portEXIT_CRITICAL(&stateMux);
}

extern "C" void adapt_bt_output_connection_event(
    uint16_t handle, uint8_t status, uint8_t reason) {
  const uint32_t currentMs = nowMs();
  bool closed = false;
  portENTER_CRITICAL(&stateMux);
  if (handle == connectionHandle) {
    lastDisconnectStatus = status;
    lastDisconnectReason = reason;
    if (status == 0) {
      closeConnectionLocked(currentMs);
      closed = true;
    }
    ++statusSequence;
  }
  portEXIT_CRITICAL(&stateMux);
  if (closed) stopNotifyPacingTimer();
}

extern "C" void adapt_bt_output_connection_close(uint16_t handle) {
  const uint32_t currentMs = nowMs();
  bool closed = false;
  portENTER_CRITICAL(&stateMux);
  if (handle == connectionHandle) {
    lastDisconnectStatus = 0xFF;
    lastDisconnectReason = 0xFF;
    closeConnectionLocked(currentMs);
    closed = true;
    ++statusSequence;
  }
  portEXIT_CRITICAL(&stateMux);
  if (closed) stopNotifyPacingTimer();
}

extern "C" uint16_t adapt_bt_output_connection_handle(void) {
  portENTER_CRITICAL(&stateMux);
  const uint16_t handle = connectionHandle;
  portEXIT_CRITICAL(&stateMux);
  return handle;
}

extern "C" bool adapt_bt_output_radio_query_context(
    uint16_t* handle, uint32_t* generation) {
  if (handle == nullptr || generation == nullptr) return false;
  bool ready = false;
  portENTER_CRITICAL(&stateMux);
  ready = enabled && connected && encrypted;
  if (ready) {
    *handle = connectionHandle;
    *generation = connectionGeneration;
  }
  portEXIT_CRITICAL(&stateMux);
  return ready;
}

extern "C" bool adapt_bt_output_connection_matches(
    uint16_t handle, uint32_t generation) {
  portENTER_CRITICAL(&stateMux);
  const bool matches = enabled && connected &&
      handle == connectionHandle && generation == connectionGeneration;
  portEXIT_CRITICAL(&stateMux);
  return matches;
}

extern "C" void adapt_bt_output_radio_set_pending(
    uint16_t handle, uint32_t generation,
    bool rssiPending, bool channelMapPending) {
  portENTER_CRITICAL(&stateMux);
  if (enabled && connected && handle == connectionHandle &&
      generation == connectionGeneration) {
    radioDiagnostics.flags &= static_cast<uint8_t>(
        ~(ESP32_SPI_BT_OUTPUT_RADIO_RSSI_PENDING |
          ESP32_SPI_BT_OUTPUT_RADIO_CHANNEL_MAP_PENDING));
    if (rssiPending) {
      radioDiagnostics.flags |= ESP32_SPI_BT_OUTPUT_RADIO_RSSI_PENDING;
    }
    if (channelMapPending) {
      radioDiagnostics.flags |=
          ESP32_SPI_BT_OUTPUT_RADIO_CHANNEL_MAP_PENDING;
    }
    ++statusSequence;
  }
  portEXIT_CRITICAL(&stateMux);
}

extern "C" void adapt_bt_output_radio_rssi_result(
    uint16_t handle, uint32_t generation,
    uint8_t status, int8_t rssiDbm) {
  portENTER_CRITICAL(&stateMux);
  if (enabled && connected && handle == connectionHandle &&
      generation == connectionGeneration) {
    radioDiagnostics.flags &= static_cast<uint8_t>(
        ~ESP32_SPI_BT_OUTPUT_RADIO_RSSI_PENDING);
    const bool rssiAvailable = status == 0 && rssiDbm != 0x7F;
    radioDiagnostics.rssi_status =
        rssiAvailable || status != 0 ? status : 0xFF;
    if (rssiAvailable) {
      radioDiagnostics.flags |= ESP32_SPI_BT_OUTPUT_RADIO_RSSI_VALID;
      radioDiagnostics.rssi_dbm = rssiDbm;
    } else {
      radioDiagnostics.flags &= static_cast<uint8_t>(
          ~ESP32_SPI_BT_OUTPUT_RADIO_RSSI_VALID);
      radioDiagnostics.rssi_dbm = 0;
    }
    ++statusSequence;
  }
  portEXIT_CRITICAL(&stateMux);
}

extern "C" void adapt_bt_output_radio_channel_map_result(
    uint16_t handle, uint32_t generation, uint8_t status,
    const uint8_t channelMap[5], uint16_t queryDurationMs) {
  portENTER_CRITICAL(&stateMux);
  if (enabled && connected && handle == connectionHandle &&
      generation == connectionGeneration) {
    radioDiagnostics.flags &= static_cast<uint8_t>(
        ~ESP32_SPI_BT_OUTPUT_RADIO_CHANNEL_MAP_PENDING);
    radioDiagnostics.channel_map_status = status;
    if (status == 0 && channelMap != nullptr) {
      radioDiagnostics.flags |=
          ESP32_SPI_BT_OUTPUT_RADIO_CHANNEL_MAP_VALID;
      memcpy(radioDiagnostics.channel_map, channelMap,
             sizeof(radioDiagnostics.channel_map));
    } else {
      radioDiagnostics.flags &= static_cast<uint8_t>(
          ~ESP32_SPI_BT_OUTPUT_RADIO_CHANNEL_MAP_VALID);
      memset(radioDiagnostics.channel_map, 0,
             sizeof(radioDiagnostics.channel_map));
    }
    radioDiagnostics.query_duration_ms = queryDurationMs;
    radioDiagnostics.flags |= ESP32_SPI_BT_OUTPUT_RADIO_SAMPLE_VALID;
    ++radioDiagnostics.sample_sequence;
    ++statusSequence;
  }
  portEXIT_CRITICAL(&stateMux);
}

extern "C" void adapt_bt_output_set_encrypted(uint16_t handle, bool value) {
  const uint32_t currentMs = nowMs();
  bool triggerNotify = false;
  portENTER_CRITICAL(&stateMux);
  if (handle == connectionHandle) {
    encrypted = value;
    if (value) {
      authenticated = true;
      securityActivityAtMs = 0;
      securityTimedOut = false;
      securityDisconnectPending = false;
      initiateAuthPending = false;
      initiateEncryptPending = false;
      refreshHidReadyLocked();
      triggerNotify = notifyEnabled;
      if (initiatedConnection && !hidCtrlChan.open &&
          !hidCtrlChan.connPending && !ctrlConnInitiated) {
        ctrlConnectDueAtMs = currentMs + kInitiatedL2capDelayMs;
      }
    } else {
      notifyEnabled = false;
      forceNotify = false;
      securityActivityAtMs = 0;
      securityTimedOut = true;
      securityDisconnectPending = true;
    }
    ++statusSequence;
  }
  portEXIT_CRITICAL(&stateMux);
  if (triggerNotify) {
    adapt_bt_output_task();
  }
}

extern "C" bool adapt_bt_output_can_accept_peer(const uint8_t peer[6]) {
  if (peer == nullptr) return false;
  portENTER_CRITICAL(&stateMux);
  const bool allowed = enabled &&
      (!storedBondValid || storedBondMatchesAddressLocked(peer));
  portEXIT_CRITICAL(&stateMux);
  return allowed;
}

extern "C" bool adapt_bt_output_can_pair(const uint8_t peer[6]) {
  if (peer == nullptr) return false;
  const uint32_t currentMs = nowMs();
  portENTER_CRITICAL(&stateMux);
  const bool allowed = enabled && connected &&
      memcmp(peer, peerAddress, sizeof(peerAddress)) == 0 &&
      (!storedBondValid || storedBondMatchesAddressLocked(peer));
  if (allowed && !encrypted && !securityTimedOut) {
    securityActivityAtMs = currentMs != 0 ? currentMs : 1u;
  }
  portEXIT_CRITICAL(&stateMux);
  return allowed;
}

extern "C" bool adapt_bt_output_link_key_request(
    const uint8_t peer[6], uint8_t linkKey[16]) {
  if (peer == nullptr || linkKey == nullptr) return false;
  const uint32_t currentMs = nowMs();
  bool matched = false;
  portENTER_CRITICAL(&stateMux);
  if (enabled && connected &&
      memcmp(peer, peerAddress, sizeof(peerAddress)) == 0 &&
      storedBondMatchesAddressLocked(peer)) {
    memcpy(linkKey, storedBond.ltk, sizeof(storedBond.ltk));
    currentPeerUsesStoredBond = true;
    bonded = true;
    if (!encrypted && !securityTimedOut) {
      securityActivityAtMs = currentMs != 0 ? currentMs : 1u;
    }
    ++statusSequence;
    matched = true;
  }
  portEXIT_CRITICAL(&stateMux);
  return matched;
}

extern "C" bool adapt_bt_output_store_link_key(
    const uint8_t peer[6], const uint8_t linkKey[16], uint8_t keyType) {
  if (peer == nullptr || linkKey == nullptr) return false;
  portENTER_CRITICAL(&stateMux);
  const bool canStore = enabled && connected &&
      memcmp(peer, peerAddress, sizeof(peerAddress)) == 0 &&
      (!storedBondValid || storedBondMatchesAddressLocked(peer));
  const uint32_t savedGeneration = connectionGeneration;
  portEXIT_CRITICAL(&stateMux);
  if (!canStore) return false;

  AdaptBtOutputBond nextBond{};
  nextBond.peer_addr_type = keyType;
  memcpy(nextBond.peer_addr, peer, sizeof(nextBond.peer_addr));
  memcpy(nextBond.ltk, linkKey, sizeof(nextBond.ltk));
  nextBond.input_notify_enabled = 1;
  nextBond.is_classic = 1;
  if (!adapt_bt_output_bond_save(&nextBond)) {
    return false;
  }

  portENTER_CRITICAL(&stateMux);
  if (enabled && connected && connectionGeneration == savedGeneration &&
      memcmp(peer, peerAddress, sizeof(peerAddress)) == 0) {
    storedBond = nextBond;
    storedBondValid = true;
    bonded = true;
    currentPeerUsesStoredBond = true;
    peerAddressType = keyType;
    ++statusSequence;
  }
  portEXIT_CRITICAL(&stateMux);
  return true;
}

extern "C" void adapt_bt_output_auth_complete(uint16_t handle, uint8_t status) {
  const uint32_t currentMs = nowMs();
  portENTER_CRITICAL(&stateMux);
  if (enabled && connected && handle == connectionHandle) {
    if (status == 0) {
      authenticated = true;
      if (!encrypted && !securityTimedOut) {
        securityActivityAtMs = currentMs != 0 ? currentMs : 1u;
        if (initiatedConnection) {
          initiateEncryptPending = true;
        }
      }
    } else {
      // Transient link-key/authentication failure must preserve storedBond
      // while disconnecting an unauthenticated link so the host can retry.
      authenticated = false;
      securityActivityAtMs = 0;
      securityTimedOut = true;
      securityDisconnectPending = true;
    }
    ++statusSequence;
  }
  portEXIT_CRITICAL(&stateMux);
}

extern "C" void adapt_bt_output_ssp_complete(
    const uint8_t peer[6], uint8_t status) {
  if (peer == nullptr) return;
  const uint32_t currentMs = nowMs();
  portENTER_CRITICAL(&stateMux);
  if (enabled && connected &&
      memcmp(peer, peerAddress, sizeof(peerAddress)) == 0) {
    if (status == 0) {
      authenticated = true;
      if (!encrypted && !securityTimedOut) {
        securityActivityAtMs = currentMs != 0 ? currentMs : 1u;
      }
    } else {
      authenticated = false;
      securityActivityAtMs = 0;
      securityTimedOut = true;
      securityDisconnectPending = true;
    }
    ++statusSequence;
  }
  portEXIT_CRITICAL(&stateMux);
}

extern "C" void adapt_bt_output_mode_change(
    uint16_t handle, uint8_t status, uint8_t mode, uint16_t interval) {
  portENTER_CRITICAL(&stateMux);
  if (enabled && connected && handle == connectionHandle && status == 0) {
    currentConnectionLatency = (mode == 2 /* BT_MODE_SNIFF */) ? interval : 0u;
    currentConnectionInterval = 1u;
    connectionParamsValid = true;
    ++statusSequence;
  }
  portEXIT_CRITICAL(&stateMux);
}

extern "C" bool adapt_bt_output_take_reconnect_target(uint8_t peer[6]) {
  if (peer == nullptr) return false;
  const uint32_t currentMs = nowMs();
  bool start = false;
  portENTER_CRITICAL(&stateMux);
  if (enabled && !connected && advertising && reconnectPending &&
      !reconnectAttempted && storedBondValid && storedBond.is_classic != 0 &&
      reconnectDueAtMs != 0 &&
      static_cast<int32_t>(currentMs - reconnectDueAtMs) >= 0) {
    memcpy(peer, storedBond.peer_addr, sizeof(storedBond.peer_addr));
    reconnectPending = false;
    reconnectAttempted = true;
    reconnectActive = true;
    start = true;
  }
  portEXIT_CRITICAL(&stateMux);
  return start;
}

extern "C" void adapt_bt_output_set_reconnect_active(bool active) {
  portENTER_CRITICAL(&stateMux);
  if (reconnectActive != active) {
    reconnectActive = active;
    ++statusSequence;
  }
  portEXIT_CRITICAL(&stateMux);
}

extern "C" void adapt_bt_output_note_initiated_connection(bool initiated) {
  portENTER_CRITICAL(&stateMux);
  if (connected) {
    initiatedConnection = initiated;
  }
  portEXIT_CRITICAL(&stateMux);
}

extern "C" bool adapt_bt_output_take_initiate_auth(uint16_t* handle) {
  if (handle == nullptr) return false;
  bool take = false;
  portENTER_CRITICAL(&stateMux);
  if (enabled && connected && !authenticated && !encrypted &&
      initiateAuthPending && connectionHandle != 0) {
    *handle = connectionHandle;
    initiateAuthPending = false;
    take = true;
  }
  portEXIT_CRITICAL(&stateMux);
  return take;
}

extern "C" bool adapt_bt_output_take_initiate_encrypt(uint16_t* handle) {
  if (handle == nullptr) return false;
  bool take = false;
  portENTER_CRITICAL(&stateMux);
  if (enabled && connected && authenticated && !encrypted &&
      initiateEncryptPending && connectionHandle != 0) {
    *handle = connectionHandle;
    initiateEncryptPending = false;
    take = true;
  }
  portEXIT_CRITICAL(&stateMux);
  return take;
}

extern "C" bool adapt_bt_output_take_qos_setup(uint16_t* handle) {
  if (handle == nullptr) return false;
  bool take = false;
  portENTER_CRITICAL(&stateMux);
  if (enabled && connected && encrypted && notifyEnabled &&
      qosSetupPending && connectionHandle != 0) {
    *handle = connectionHandle;
    qosSetupPending = false;
    take = true;
  }
  portEXIT_CRITICAL(&stateMux);
  return take;
}

extern "C" bool adapt_bt_output_take_security_disconnect(uint16_t* handle) {
  if (handle == nullptr) return false;
  bool pending = false;
  portENTER_CRITICAL(&stateMux);
  const bool securityRecovery = securityDisconnectPending && !encrypted;
  const bool creditRecovery = hciCreditStallDisconnectPending;
  if ((securityRecovery || creditRecovery) &&
      connected && connectionHandle != 0) {
    *handle = connectionHandle;
    securityDisconnectPending = false;
    hciCreditStallDisconnectPending = false;
    // A lost Controller completion cannot be repaired by reusing the same
    // numeric ACL handle. Reset HCI after this disconnect completes.
    if (creditRecovery) hciControllerResetRequired = true;
    pending = true;
  }
  portEXIT_CRITICAL(&stateMux);
  return pending;
}

extern "C" bool adapt_bt_output_forget_bond(void) {
  const bool forgotten = adapt_bt_output_bond_forget();
  if (!forgotten) return false;
  portENTER_CRITICAL(&stateMux);
  storedBond = {};
  storedBondValid = false;
  bonded = false;
  notifyEnabled = false;
  forceNotify = false;
  reconnectPending = false;
  reconnectAttempted = true;
  advanceConnectionGenerationLocked();
  resetHciConnectionFlowLocked();
  currentPeerUsesStoredBond = false;
  ++statusSequence;
  portEXIT_CRITICAL(&stateMux);
  return forgotten;
}

extern "C" bool adapt_bt_output_set_persona(uint8_t persona) {
  bool changed = false;
  portENTER_CRITICAL(&stateMux);
  const uint8_t sanitized =
      persona < kPersonaCount ? persona : kPersonaReflex;
  changed = outputPersona != sanitized;
  if (changed) {
    outputPersona = sanitized;
    ++statusSequence;
  }
  portEXIT_CRITICAL(&stateMux);
  return changed;
}

extern "C" const char* adapt_bt_output_device_name(void) {
  portENTER_CRITICAL(&stateMux);
  const uint8_t persona = outputPersona;
  portEXIT_CRITICAL(&stateMux);
  return persona == kPersonaGenericHid
      ? "Generic BT Pad"
      : "Adapt Modern";
}

extern "C" void adapt_bt_output_acl_handler(
    bt_dev* device, bt_hci_pkt* packet, uint32_t len) {
  if (device == nullptr || packet == nullptr) return;
  constexpr size_t kL2capHeaders =
      BT_HCI_H4_HDR_SIZE + BT_HCI_ACL_HDR_SIZE + sizeof(bt_l2cap_hdr);
  if (len < kL2capHeaders) return;
  const uint16_t handle = bt_acl_handle(packet->acl_hdr.handle);
  const uint16_t cid = packet->l2cap_hdr.cid;
  const uint16_t sduLen = packet->l2cap_hdr.len;
  if (static_cast<size_t>(sduLen) > len - kL2capHeaders) return;
  const uint8_t* sdu = reinterpret_cast<const uint8_t*>(packet) + kL2capHeaders;

  if (cid == BT_L2CAP_CID_BR_SIG) {
    handleL2capSignaling(handle, sdu, sduLen);
    return;
  }

  uint16_t sdpDcid = 0;
  uint16_t sdpMtu = kDefaultL2capMtu;
  bool isSdp = false;
  bool isHidCtrl = false;
  uint16_t hidCtrlDcid = 0;
  bool isHidIntr = false;
  uint8_t persona = kPersonaReflex;
  portENTER_CRITICAL(&stateMux);
  if (enabled && connected && handle == connectionHandle) {
    persona = outputPersona;
    L2capChannel* sdpChan = findOpenSdpChannelByScidLocked(cid);
    if (sdpChan != nullptr) {
      isSdp = true;
      sdpDcid = sdpChan->dcid;
      sdpMtu = sdpChan->peerMtu;
    } else if (hidCtrlChan.open && cid == hidCtrlChan.scid) {
      isHidCtrl = true;
      hidCtrlDcid = hidCtrlChan.dcid;
    } else if (hidIntrChan.open && cid == hidIntrChan.scid) {
      isHidIntr = true;
    }
  }
  portEXIT_CRITICAL(&stateMux);

  if (isSdp && sdpDcid != 0) {
    handleSdpPdu(handle, sdpDcid, sdpMtu, persona, sdu, sduLen);
  } else if (isHidCtrl) {
    handleHidControlPdu(handle, hidCtrlDcid, sdu, sduLen);
  } else if (isHidIntr) {
    handleHidInterruptPdu(handle, sdu, sduLen);
  }
}

extern "C" void adapt_bt_output_set_frame(
    const Esp32SpiBtOutputFrame* frame) {
  if (frame == nullptr) return;
  const HidGamepadInputReport report = reportFromFrame(*frame);
  const uint32_t currentMs = nowMs();
  portENTER_CRITICAL(&stateMux);
  const bool changed =
      frame->connected != latestFrame.connected ||
      memcmp(&report, &latestReport, sizeof(report)) != 0;
  if (changed) {
    if (notificationFlowBusyLocked()) ++notifyCoalescedCount;
    ++frameRevision;
    ++frameUpdateCount;
    if (traceEnabled) {
      latestTraceId = allocateTraceLocked(
          frameRevision, connectionGeneration, frame->sequence,
          frame->digital_buttons,
          static_cast<uint64_t>(esp_timer_get_time()));
    }
  }
  latestFrame = *frame;
  latestReport = report;
  lastFrameAtMs = currentMs;
  watchdogNeutralSent = false;
  portEXIT_CRITICAL(&stateMux);
  if (changed) adapt_bt_output_task();
}

extern "C" void adapt_bt_output_copy_status(
    Esp32SpiBtOutputStatus* status) {
  if (status == nullptr) return;
  *status = {};
  portENTER_CRITICAL(&stateMux);
  status->magic = ESP32_SPI_BT_OUTPUT_STATUS_MAGIC;
  status->version = ESP32_SPI_BRIDGE_VERSION;
  status->sequence = statusSequence;
  status->reserved = ESP32_SPI_BT_OUTPUT_STATUS_CAP_RADIO_V1;
  if (advertising) status->flags |= ESP32_SPI_BT_OUTPUT_STATUS_ADVERTISING;
  if (enabled && (advertising || connected || reconnectActive)) {
    status->flags |= ESP32_SPI_BT_OUTPUT_STATUS_READY;
  }
  if (encrypted) status->flags |= ESP32_SPI_BT_OUTPUT_STATUS_ENCRYPTED;
  if (bonded) status->flags |= ESP32_SPI_BT_OUTPUT_STATUS_BONDED;
  if (notifyEnabled) {
    status->flags |= ESP32_SPI_BT_OUTPUT_STATUS_NOTIFY_ENABLED;
  }
  status->rumble_left = rumbleLeft;
  status->rumble_right = rumbleRight;
  memcpy(status->peer_addr, peerAddress, sizeof(status->peer_addr));
  portEXIT_CRITICAL(&stateMux);
}

extern "C" void adapt_bt_output_copy_diagnostics(
    Esp32SpiBtOutputDiagnostics* diagnostics) {
  if (diagnostics == nullptr) return;
  const uint32_t currentMs = nowMs();
  *diagnostics = {};
  portENTER_CRITICAL(&stateMux);
  diagnostics->magic = ESP32_SPI_BT_OUTPUT_DIAGNOSTICS_MAGIC;
  diagnostics->version = ESP32_SPI_BT_OUTPUT_DIAGNOSTICS_VERSION;
  diagnostics->sequence = statusSequence;
  if (connectionParamsValid) {
    diagnostics->flags |= ESP32_SPI_BT_OUTPUT_DIAG_PARAMS_VALID;
  }
  if (notificationPending) {
    diagnostics->flags |= ESP32_SPI_BT_OUTPUT_DIAG_NOTIFY_PENDING;
  }
  if (notificationSubmitting) {
    diagnostics->flags |= ESP32_SPI_BT_OUTPUT_DIAG_NOTIFY_SUBMITTING;
  }
  if (notificationCompletionCount != 0) {
    diagnostics->flags |= ESP32_SPI_BT_OUTPUT_DIAG_NOTIFY_IN_FLIGHT;
  }
  if (notifyBackpressureSeen) {
    diagnostics->flags |= ESP32_SPI_BT_OUTPUT_DIAG_BACKPRESSURE;
  }
  diagnostics->last_disconnect_status = lastDisconnectStatus;
  diagnostics->last_disconnect_reason = lastDisconnectReason;
  diagnostics->last_frame_sequence = latestFrame.sequence;
  diagnostics->last_queued_sequence = lastNotifiedSequence;
  diagnostics->last_sent_sequence = lastSentSequence;
  diagnostics->initial_interval = initialConnectionInterval;
  diagnostics->initial_latency = initialConnectionLatency;
  diagnostics->initial_supervision_timeout = initialSupervisionTimeout;
  diagnostics->current_interval = currentConnectionInterval;
  diagnostics->current_latency = currentConnectionLatency;
  diagnostics->current_supervision_timeout = currentSupervisionTimeout;
  diagnostics->connection_count = connectionCount;
  diagnostics->disconnect_count = disconnectCount;
  diagnostics->active_connection_ms =
      connected && connectionOpenedAtMs != 0
          ? static_cast<uint32_t>(currentMs - connectionOpenedAtMs) : 0;
  diagnostics->last_connection_ms = lastConnectionMs;
  diagnostics->frame_updates = frameUpdateCount;
  diagnostics->notify_attempts = notifyAttemptCount;
  diagnostics->notify_enqueued = notifyEnqueuedCount;
  diagnostics->notify_sent = notifySentCount;
  diagnostics->notify_backpressure = notifyBackpressureCount;
  diagnostics->notify_coalesced = notifyCoalescedCount;
  diagnostics->last_frame_age_ms = lastFrameAtMs != 0
      ? static_cast<uint32_t>(currentMs - lastFrameAtMs) : 0xFFFFFFFFu;
  diagnostics->last_sent_age_ms = lastSentAtMs != 0
      ? static_cast<uint32_t>(currentMs - lastSentAtMs) : 0xFFFFFFFFu;
  diagnostics->pending_age_ms =
      notificationPending && notificationPendingAtMs != 0
          ? static_cast<uint32_t>(currentMs - notificationPendingAtMs) : 0;
  diagnostics->hci_acl_submitted = hciAclSubmittedCount;
  diagnostics->hci_acl_completed = hciAclCompletedCount;
  diagnostics->hci_completion_events = hciCompletionEventCount;
  diagnostics->hci_acl_outstanding = hciAclOutstandingCount;
  diagnostics->hci_acl_max_outstanding = hciAclMaxOutstandingCount;
  diagnostics->last_hci_completion_age_ms =
      lastHciCompletionAtMs != 0
          ? static_cast<uint32_t>(currentMs - lastHciCompletionAtMs)
          : 0xFFFFFFFFu;
  diagnostics->hci_acl_capacity = static_cast<uint8_t>(hciAclCapacity);
  diagnostics->notification_window_requested = notificationWindowRequested;
  diagnostics->notification_window_effective = effectiveNotificationWindowLocked();
  diagnostics->notification_in_flight = notificationCompletionCount;
  portEXIT_CRITICAL(&stateMux);
}

extern "C" void adapt_bt_output_copy_radio_diagnostics(
    Esp32SpiBtOutputRadioDiagnostics* diagnostics) {
  if (diagnostics == nullptr) return;
  portENTER_CRITICAL(&stateMux);
  *diagnostics = radioDiagnostics;
  portEXIT_CRITICAL(&stateMux);
}

extern "C" void adapt_bt_output_set_hci_acl_capacity(uint16_t packetCount) {
  const uint16_t sanitized = std::max<uint16_t>(
      kFallbackAclCapacity,
      std::min<uint16_t>(packetCount, kMaxAclCapacity));
  portENTER_CRITICAL(&stateMux);
  hciAclCapacity = sanitized;
  ++statusSequence;
  portEXIT_CRITICAL(&stateMux);
  adapt_bt_output_task();
}

extern "C" void adapt_bt_output_set_notification_window(uint8_t packetCount) {
  if (packetCount < 1u || packetCount > kMaxNotificationWindow) return;
  portENTER_CRITICAL(&stateMux);
  notificationWindowRequested = packetCount;
  ++statusSequence;
  portEXIT_CRITICAL(&stateMux);
  adapt_bt_output_task();
}

extern "C" void adapt_bt_output_trace_configure(
    bool traceShouldBeEnabled, bool clear) {
  portENTER_CRITICAL(&stateMux);
  if (clear) {
    memset(traceEntries, 0, sizeof(traceEntries));
    traceHead = 0;
    traceCount = 0;
    traceOverwritten = 0;
    latestTraceId = 0;
    notificationPendingTraceId = 0;
    notificationSubmittingTraceId = 0;
    hciReservedTraceId = 0;
    memset(notificationCompletionTraceIds, 0,
           sizeof(notificationCompletionTraceIds));
  }
  traceEnabled = traceShouldBeEnabled;
  portEXIT_CRITICAL(&stateMux);
}

extern "C" size_t adapt_bt_output_copy_trace(
    AdaptBtOutputTraceEntry* entries, size_t entryCount,
    bool* traceIsEnabled, uint32_t* overwritten) {
  size_t copied = 0;
  portENTER_CRITICAL(&stateMux);
  if (traceIsEnabled != nullptr) *traceIsEnabled = traceEnabled;
  if (overwritten != nullptr) *overwritten = traceOverwritten;
  if (entries != nullptr) {
    copied = std::min<size_t>(entryCount, traceCount);
    const uint8_t firstOffset = static_cast<uint8_t>(traceCount - copied);
    for (size_t offset = 0; offset < copied; ++offset) {
      const uint8_t index = static_cast<uint8_t>(
          (traceHead + firstOffset + offset) % ADAPT_BT_OUTPUT_TRACE_DEPTH);
      entries[offset] = traceEntries[index];
    }
  }
  portEXIT_CRITICAL(&stateMux);
  return copied;
}

extern "C" bool adapt_bt_output_tx_dequeued(
    const uint8_t* packetData, uint32_t packetLength,
    uint32_t packetGeneration) {
  HidpInputReportPacket packet{};
  if (!parseInputNotificationPacket(
          packetData, packetLength, &packet)) return false;
  const uint16_t handle = bt_acl_handle(packet.acl_hdr.handle);
  bool sendPacket = false;
  bool trackedPacket = false;
  portENTER_CRITICAL(&stateMux);
  trackedPacket = notificationPending && !notificationSubmitting &&
      notificationPendingGeneration == packetGeneration &&
      notificationPendingHandle == handle &&
      notificationPendingCid == packet.l2cap_hdr.cid &&
      memcmp(&packet.report, &notificationPendingReport,
             sizeof(packet.report)) == 0;
  if (trackedPacket) {
    sendPacket = enabled && connected && encrypted && notifyEnabled &&
        hidCtrlChan.open && hidIntrChan.open &&
        packet.l2cap_hdr.cid == hidIntrChan.dcid &&
        packetGeneration == connectionGeneration &&
        handle == connectionHandle;
    if (sendPacket) {
      notificationSubmitting = true;
      notificationSubmittingGeneration = packetGeneration;
      notificationSubmittingSequence = notificationPendingSequence;
      notificationSubmittingPacket = packet;
      notificationSubmittingTraceId = notificationPendingTraceId;
      if (notificationSubmittingTraceId != 0) {
        markTraceStageLocked(
            notificationSubmittingTraceId, ADAPT_BT_OUTPUT_TRACE_DEQUEUED,
            static_cast<uint64_t>(esp_timer_get_time()));
      }
    }
    clearNotificationPendingLocked();
  }
  portEXIT_CRITICAL(&stateMux);
  if (trackedPacket && !sendPacket) adapt_bt_output_task();
  return sendPacket;
}

extern "C" uint32_t adapt_bt_output_hci_acl_reserve(
    const uint8_t* packetData, uint32_t packetLength,
    uint32_t packetGeneration) {
  if (packetData == nullptr ||
      packetLength < sizeof(bt_hci_h4_hdr) + sizeof(bt_hci_acl_hdr)) {
    return ADAPT_BT_OUTPUT_HCI_ACL_UNTRACKED;
  }
  bt_hci_h4_hdr h4{};
  bt_hci_acl_hdr acl{};
  memcpy(&h4, packetData, sizeof(h4));
  memcpy(&acl, packetData + sizeof(h4), sizeof(acl));
  if (h4.type != BT_HCI_H4_TYPE_ACL) {
    return ADAPT_BT_OUTPUT_HCI_ACL_UNTRACKED;
  }
  if (packetLength != sizeof(h4) + sizeof(acl) + acl.len) {
    return ADAPT_BT_OUTPUT_HCI_ACL_DROP;
  }
  HidpInputReportPacket notification{};
  const bool taggedNotification = packetGeneration != 0 &&
      parseInputNotificationPacket(
          packetData, packetLength, &notification);
  const uint16_t handle = bt_acl_handle(acl.handle);
  uint32_t token = ADAPT_BT_OUTPUT_HCI_ACL_UNTRACKED;
  portENTER_CRITICAL(&stateMux);
  const bool trackedSubmission = packetGeneration != 0 &&
      notificationSubmitting &&
      notificationSubmittingGeneration == packetGeneration;
  const bool trackedNotification = taggedNotification &&
      trackedSubmission;
  const bool matchingNotification = trackedNotification &&
      enabled && connected && encrypted && notifyEnabled &&
      hidCtrlChan.open && hidIntrChan.open &&
      notification.l2cap_hdr.cid == hidIntrChan.dcid &&
      packetGeneration == connectionGeneration &&
      handle == connectionHandle &&
      memcmp(&notification, &notificationSubmittingPacket,
             sizeof(notification)) == 0;
  const bool outputOwnsAcl = enabled;
  const bool activeHandle =
      outputOwnsAcl && connected && handle == connectionHandle;
  const uint32_t outstanding =
      activeHandle ? hciConnectionOutstandingLocked() : 0;
  const bool controllerCreditAvailable =
      activeHandle && outstanding < hciAclCapacity;
  const bool notificationWindowAvailable =
      matchingNotification && notificationCreditAvailableLocked();

  if (!outputOwnsAcl) {
    token = ADAPT_BT_OUTPUT_HCI_ACL_UNTRACKED;
  } else if (!activeHandle ||
             (packetGeneration != 0 && !matchingNotification)) {
    token = ADAPT_BT_OUTPUT_HCI_ACL_DROP;
    if (trackedSubmission) clearNotificationSubmittingLocked();
  } else if (hciCreditStallDisconnectPending) {
    token = ADAPT_BT_OUTPUT_HCI_ACL_DROP;
    if (trackedSubmission) clearNotificationSubmittingLocked();
  } else if (hciSubmissionReserved || !controllerCreditAvailable ||
             (matchingNotification && !notificationWindowAvailable)) {
    token = ADAPT_BT_OUTPUT_HCI_ACL_DEFER;
    if (trackedSubmission) {
      clearNotificationSubmittingLocked();
      forceNotify = true;
      lastNotifyAtUs = 0;
    }
    const uint32_t currentMs = nowMs();
    if (hciConnectionOutstandingLocked() != 0 &&
        hciOutstandingSinceMs != 0 &&
        static_cast<uint32_t>(currentMs - hciOutstandingSinceMs) >=
            kHciCreditStallMs) {
      hciCreditStallDisconnectPending = true;
    }
  } else {
    do {
      ++hciReservationSerial;
    } while (hciReservationSerial == ADAPT_BT_OUTPUT_HCI_ACL_UNTRACKED ||
             hciReservationSerial == ADAPT_BT_OUTPUT_HCI_ACL_DROP ||
             hciReservationSerial == ADAPT_BT_OUTPUT_HCI_ACL_DEFER);
    hciSubmissionReserved = true;
    hciReservedIsNotification = matchingNotification;
    hciReservedHandle = handle;
    hciReservedConnectionGeneration = connectionGeneration;
    hciReservedToken = hciReservationSerial;
    hciReservedTarget = hciConnectionSubmittedCount + 1u;
    token = hciReservedToken;
    if (matchingNotification) {
      hciReservedNotificationSequence = notificationSubmittingSequence;
      hciReservedTraceId = notificationSubmittingTraceId;
      setTraceCompletionTargetLocked(hciReservedTraceId, hciReservedTarget);
    }
  }
  portEXIT_CRITICAL(&stateMux);
  return token;
}

extern "C" void adapt_bt_output_hci_acl_cancel(uint32_t reservationToken) {
  bool serviceLatest = false;
  portENTER_CRITICAL(&stateMux);
  if (hciSubmissionReserved && reservationToken == hciReservedToken) {
    if (hciReservedIsNotification) {
      if (hciReservedSendStarted && notificationCompletionCount != 0) {
        const uint8_t tail = static_cast<uint8_t>(
            (notificationCompletionHead + notificationCompletionCount - 1u) %
            kMaxNotificationWindow);
        if (notificationCompletionTargets[tail] == hciReservedTarget) {
          notificationCompletionTargets[tail] = 0;
          notificationCompletionTraceIds[tail] = 0;
          --notificationCompletionCount;
        }
      }
      clearNotificationSubmittingLocked();
      forceNotify = true;
      lastNotifyAtUs = 0;
      serviceLatest = true;
    }
    if (hciReservedSendStarted) {
      (void)removeHciCompletionLedgerTokenLocked(reservationToken);
    }
    clearHciSubmissionReservationLocked();
    hciAclOutstandingCount =
        hciConnectionSubmittedCount - hciConnectionCompletedCount;
  }
  portEXIT_CRITICAL(&stateMux);
  if (serviceLatest) adapt_bt_output_task();
}

extern "C" bool adapt_bt_output_hci_acl_will_send(
    const uint8_t* packetData, uint32_t packetLength,
    uint32_t packetGeneration, uint32_t reservationToken) {
  if (reservationToken == ADAPT_BT_OUTPUT_HCI_ACL_UNTRACKED) return true;
  if (reservationToken == ADAPT_BT_OUTPUT_HCI_ACL_DROP ||
      reservationToken == ADAPT_BT_OUTPUT_HCI_ACL_DEFER ||
      packetData == nullptr ||
      packetLength < sizeof(bt_hci_h4_hdr) + sizeof(bt_hci_acl_hdr)) {
    adapt_bt_output_hci_acl_cancel(reservationToken);
    return false;
  }

  bt_hci_h4_hdr h4{};
  bt_hci_acl_hdr acl{};
  memcpy(&h4, packetData, sizeof(h4));
  memcpy(&acl, packetData + sizeof(h4), sizeof(acl));
  if (h4.type != BT_HCI_H4_TYPE_ACL ||
      packetLength != sizeof(h4) + sizeof(acl) + acl.len) {
    adapt_bt_output_hci_acl_cancel(reservationToken);
    return false;
  }

  HidpInputReportPacket notification{};
  const bool parsedNotification = packetGeneration != 0 &&
      parseInputNotificationPacket(packetData, packetLength, &notification);
  const uint16_t handle = bt_acl_handle(acl.handle);
  bool valid = false;
  bool serviceLatest = false;
  portENTER_CRITICAL(&stateMux);
  const bool reservationMatches =
      hciSubmissionReserved &&
      reservationToken == hciReservedToken &&
      hciReservedConnectionGeneration == connectionGeneration &&
      handle == hciReservedHandle && handle == connectionHandle;
  const bool notificationMatches = !hciReservedIsNotification ||
      (parsedNotification && packetGeneration == connectionGeneration &&
       enabled && connected && encrypted && notifyEnabled &&
       hidCtrlChan.open && hidIntrChan.open &&
       notification.l2cap_hdr.cid == hidIntrChan.dcid &&
       (hciReservedSendStarted ||
        (notificationSubmitting &&
         notificationSubmittingGeneration == packetGeneration &&
         memcmp(&notification, &notificationSubmittingPacket,
                sizeof(notification)) == 0)));
  const bool controlMatches = hciReservedIsNotification ||
      packetGeneration == 0 ||
      packetGeneration == hciReservedConnectionGeneration;
  valid = reservationMatches && enabled && connected &&
      notificationMatches && controlMatches;
  if (valid && !hciReservedSendStarted &&
      !appendHciCompletionLedgerLocked(
          handle, connectionGeneration, reservationToken)) {
    valid = false;
    hciCreditStallDisconnectPending = true;
  }
  if (valid && !hciReservedSendStarted) {
    hciReservedSendStarted = true;
    if (hciReservedIsNotification) {
      const uint8_t targetIndex = static_cast<uint8_t>(
          (notificationCompletionHead + notificationCompletionCount) %
          kMaxNotificationWindow);
      notificationCompletionTargets[targetIndex] = hciReservedTarget;
      notificationCompletionTraceIds[targetIndex] = hciReservedTraceId;
      ++notificationCompletionCount;
      clearNotificationSubmittingLocked();
    }
    hciAclOutstandingCount = hciCompletableOutstandingLocked();
    hciAclMaxOutstandingCount = std::max(
        hciAclMaxOutstandingCount, hciAclOutstandingCount);
  } else if (hciSubmissionReserved &&
             reservationToken == hciReservedToken) {
    if (hciReservedIsNotification) {
      clearNotificationSubmittingLocked();
      forceNotify = true;
      lastNotifyAtUs = 0;
      serviceLatest = true;
    }
    clearHciSubmissionReservationLocked();
  }
  portEXIT_CRITICAL(&stateMux);
  if (serviceLatest) adapt_bt_output_task();
  return valid;
}

extern "C" void adapt_bt_output_hci_acl_pre_send(
    uint32_t reservationToken) {
  if (reservationToken == ADAPT_BT_OUTPUT_HCI_ACL_UNTRACKED ||
      reservationToken == ADAPT_BT_OUTPUT_HCI_ACL_DROP ||
      reservationToken == ADAPT_BT_OUTPUT_HCI_ACL_DEFER) return;
  portENTER_CRITICAL(&stateMux);
  if (hciSubmissionReserved && hciReservedSendStarted &&
      reservationToken == hciReservedToken && hciReservedIsNotification &&
      hciReservedTraceId != 0) {
    markTraceStageLocked(
        hciReservedTraceId, ADAPT_BT_OUTPUT_TRACE_PRE_VHCI,
        static_cast<uint64_t>(esp_timer_get_time()));
  }
  portEXIT_CRITICAL(&stateMux);
}

extern "C" void adapt_bt_output_hci_acl_submitted(
    const uint8_t* packetData, uint32_t packetLength,
    uint32_t packetGeneration, uint32_t reservationToken) {
  if (reservationToken == ADAPT_BT_OUTPUT_HCI_ACL_UNTRACKED ||
      reservationToken == ADAPT_BT_OUTPUT_HCI_ACL_DROP ||
      reservationToken == ADAPT_BT_OUTPUT_HCI_ACL_DEFER ||
      packetData == nullptr ||
      packetLength < sizeof(bt_hci_h4_hdr) + sizeof(bt_hci_acl_hdr)) {
    return;
  }
  bt_hci_h4_hdr h4{};
  bt_hci_acl_hdr acl{};
  memcpy(&h4, packetData, sizeof(h4));
  memcpy(&acl, packetData + sizeof(h4), sizeof(acl));
  if (h4.type != BT_HCI_H4_TYPE_ACL ||
      packetLength != sizeof(h4) + sizeof(acl) + acl.len) {
    return;
  }
  const uint16_t handle = bt_acl_handle(acl.handle);
  const uint32_t currentMs = nowMs();
  bool serviceLatest = false;
  portENTER_CRITICAL(&stateMux);
  if (hciSubmissionReserved &&
      hciReservedSendStarted &&
      reservationToken == hciReservedToken &&
      hciReservedConnectionGeneration == connectionGeneration &&
      handle == hciReservedHandle && handle == connectionHandle &&
      (packetGeneration == 0 ||
       packetGeneration == hciReservedConnectionGeneration)) {
    const bool submittedNotification = hciReservedIsNotification;
    const uint8_t submittedSequence = hciReservedNotificationSequence;
    if (submittedNotification && hciReservedTraceId != 0) {
      markTraceStageLocked(
          hciReservedTraceId, ADAPT_BT_OUTPUT_TRACE_POST_VHCI,
          static_cast<uint64_t>(esp_timer_get_time()));
    }
    hciConnectionSubmittedCount = hciReservedTarget;
    ++hciAclSubmittedCount;
    if (submittedNotification) {
      lastSentSequence = submittedSequence;
      lastSentAtMs = currentMs;
      ++notifySentCount;
    }
    clearHciSubmissionReservationLocked();
    hciAclOutstandingCount = hciConnectionOutstandingLocked();
    if (hciAclOutstandingCount != 0 && hciOutstandingSinceMs == 0) {
      hciOutstandingSinceMs = currentMs;
    } else if (hciAclOutstandingCount == 0) {
      hciOutstandingSinceMs = 0;
    }
    (void)releaseCompletedNotificationLocked();
    serviceLatest = true;
  }
  portEXIT_CRITICAL(&stateMux);
  if (serviceLatest) adapt_bt_output_task();
}

extern "C" void adapt_bt_output_hci_acl_completed(
    uint16_t handle, uint16_t completedPackets) {
  if (completedPackets == 0) return;
  const uint32_t currentMs = nowMs();
  const uint16_t normalizedHandle = bt_acl_handle(handle);
  bool serviceLatest = false;
  portENTER_CRITICAL(&stateMux);
  const bool activeConnection = enabled && connected &&
      normalizedHandle == connectionHandle;
  if (activeConnection) ++hciCompletionEventCount;

  uint32_t credited = 0;
  for (uint16_t packet = 0; packet < completedPackets; ++packet) {
    HciAclEpochEntry completed{};
    if (!consumeHciCompletionLedgerLocked(
            normalizedHandle, &completed)) {
      break;
    }
    if (activeConnection &&
        completed.connection_generation == connectionGeneration &&
        hciCompletableOutstandingLocked() != 0) {
      ++hciConnectionCompletedCount;
      ++credited;
    }
  }

  if (activeConnection) {
    hciAclCompletedCount += credited;
    hciAclOutstandingCount = hciConnectionOutstandingLocked();
    if (credited != 0) {
      lastHciCompletionAtMs = currentMs;
      hciCreditStallDisconnectPending = false;
      hciOutstandingSinceMs =
          hciAclOutstandingCount != 0 ? currentMs : 0;
    } else if (hciAclOutstandingCount == 0) {
      hciOutstandingSinceMs = 0;
    }
    (void)releaseCompletedNotificationLocked();
    serviceLatest = credited != 0;
  }
  portEXIT_CRITICAL(&stateMux);
  if (serviceLatest) bt_host_tx_wake();
  if (serviceLatest) adapt_bt_output_task();
}

extern "C" bool adapt_bt_output_hci_reset_required(void) {
  portENTER_CRITICAL(&stateMux);
  const bool required = hciControllerResetRequired;
  portEXIT_CRITICAL(&stateMux);
  return required;
}

extern "C" void adapt_bt_output_hci_reset_epoch(void) {
  const uint32_t currentMs = nowMs();
  bool closed = false;
  portENTER_CRITICAL(&stateMux);
  clearHciCompletionLedgerLocked();
  hciControllerResetRequired = false;
  if (connected) {
    closeConnectionLocked(currentMs);
    closed = true;
  } else {
    advanceConnectionGenerationLocked();
    resetHciConnectionFlowLocked();
    resetAllChannelsLocked();
  }
  ++statusSequence;
  portEXIT_CRITICAL(&stateMux);
  if (closed) stopNotifyPacingTimer();
}

extern "C" void adapt_bt_output_task(void) {
  uint16_t handle = 0;
  uint16_t intrDcid = 0;
  uint8_t frameSequence = 0;
  uint32_t revision = 0;
  uint32_t generation = 0;
  uint32_t traceId = 0;
  uint8_t previousNotifiedSequence = 0;
  uint32_t previousQueuedRevision = 0;
  uint64_t previousNotifyAtUs = 0;
  uint64_t retryDelayUs = 0;
  bool shouldNotify = false;
  bool forcedNotification = false;
  bool clearedForcedNotification = false;
  bool startCtrlConn = false;
  uint16_t ctrlConnHandle = 0;
  uint8_t ctrlConnIdent = 0;
  HidGamepadInputReport report{};
  const uint32_t currentMs = nowMs();
  const uint64_t nowUs = static_cast<uint64_t>(esp_timer_get_time());
  portENTER_CRITICAL(&stateMux);
  if (enabled && connected && !encrypted && !securityTimedOut &&
      securityActivityAtMs != 0 &&
      static_cast<uint32_t>(currentMs - securityActivityAtMs) >=
          kSecurityTimeoutMs) {
    securityActivityAtMs = 0;
    securityTimedOut = true;
    securityDisconnectPending = true;
  }
  if (enabled && connected && initiatedConnection) {
    if (!authenticated && !encrypted && !authAttempted &&
        connectionOpenedAtMs != 0 &&
        static_cast<uint32_t>(currentMs - connectionOpenedAtMs) >=
            kInitiatedAuthDelayMs) {
      authAttempted = true;
      initiateAuthPending = true;
    }
    if (encrypted && !hidCtrlChan.open && !hidCtrlChan.connPending &&
        !ctrlConnInitiated && ctrlConnectDueAtMs != 0 &&
        static_cast<int32_t>(currentMs - ctrlConnectDueAtMs) >= 0) {
      ctrlConnInitiated = true;
      hidCtrlChan.connPending = true;
      ctrlConnHandle = connectionHandle;
      ctrlConnIdent = nextL2capTxIdentLocked();
      startCtrlConn = true;
    }
  }
  if (enabled && lastFrameAtMs != 0 && !watchdogNeutralSent &&
      static_cast<uint32_t>(currentMs - lastFrameAtMs) >= kFrameWatchdogMs) {
    if (notificationFlowBusyLocked()) ++notifyCoalescedCount;
    ++frameRevision;
    ++frameUpdateCount;
    latestFrame.connected = 0;
    latestFrame.sequence = static_cast<uint8_t>(latestFrame.sequence + 1u);
    if (latestFrame.sequence == 0) latestFrame.sequence = 1;
    latestReport = reportFromFrame(latestFrame);
    latestTraceId = allocateTraceLocked(
        frameRevision, connectionGeneration, latestFrame.sequence,
        latestFrame.digital_buttons, nowUs);
    watchdogNeutralSent = true;
    forceNotify = true;
  }
  frameSequence = latestFrame.sequence;
  revision = frameRevision;
  forcedNotification = forceNotify;
  if (enabled && connected && hciConnectionOutstandingLocked() != 0 &&
      hciOutstandingSinceMs != 0 &&
      static_cast<uint32_t>(currentMs - hciOutstandingSinceMs) >=
          kHciCreditStallMs) {
    hciCreditStallDisconnectPending = true;
  }

  const bool readyToEnqueue =
      enabled && connected && encrypted && notifyEnabled &&
      hidCtrlChan.open && hidIntrChan.open && hidIntrChan.dcid != 0 &&
      !notificationPending && !notificationSubmitting &&
      notificationCreditAvailableLocked() &&
      (forcedNotification || revision != lastQueuedRevision);
  const bool pacingElapsed =
      forcedNotification || nowUs - lastNotifyAtUs >= kClassicPacingIntervalUs;
  shouldNotify = readyToEnqueue && pacingElapsed;
  if (readyToEnqueue && !pacingElapsed) {
    retryDelayUs = kClassicPacingIntervalUs - (nowUs - lastNotifyAtUs);
  }
  if (shouldNotify) {
    handle = connectionHandle;
    intrDcid = hidIntrChan.dcid;
    report = latestReport;
    notificationPending = true;
    notificationPendingHandle = handle;
    notificationPendingCid = intrDcid;
    notificationPendingSequence = frameSequence;
    notificationPendingReport = report;
    notificationPendingAtMs = currentMs;
    generation = connectionGeneration;
    notificationPendingGeneration = generation;
    pendingRevision = revision;
    traceId = latestTraceId;
    notificationPendingTraceId = traceId;
    previousNotifiedSequence = lastNotifiedSequence;
    previousQueuedRevision = lastQueuedRevision;
    previousNotifyAtUs = lastNotifyAtUs;
    lastNotifiedSequence = frameSequence;
    lastQueuedRevision = revision;
    lastNotifyAtUs = nowUs;
    if (forcedNotification && frameRevision == revision) {
      forceNotify = false;
      clearedForcedNotification = true;
    }
    ++notifyAttemptCount;
  }
  portEXIT_CRITICAL(&stateMux);

  if (startCtrlConn && ctrlConnHandle != 0) {
    sendL2capConnReq(ctrlConnHandle, ctrlConnIdent,
                     BT_L2CAP_PSM_HID_CTRL, kHidCtrlScid);
  }

  if (!shouldNotify) {
    if (retryDelayUs != 0) scheduleNotifyPacingRetry(retryDelayUs);
    return;
  }

  TaggedHidpInputReportPacket queuedPacket{};
  queuedPacket.queue_tag = BT_HOST_TXQ_ADAPT_OUTPUT_TAG;
  queuedPacket.connection_generation = generation;
  HidpInputReportPacket& packet = queuedPacket.packet;
  packet.h4_hdr.type = BT_HCI_H4_TYPE_ACL;
  packet.acl_hdr.handle = bt_acl_handle_pack(handle, BT_ACL_START);
  packet.acl_hdr.len = kInputReportAclLength;
  packet.l2cap_hdr.len = kInputReportL2capLength;
  packet.l2cap_hdr.cid = intrDcid;
  packet.hidp_hdr = BT_HIDP_DATA_IN;
  packet.report_id = kReportIdInput;
  packet.report = report;
  const bool enqueued = bt_host_txq_try_add(
      reinterpret_cast<uint8_t*>(&queuedPacket), sizeof(queuedPacket)) == 0;
  portENTER_CRITICAL(&stateMux);
  if (enqueued) {
    ++notifyEnqueuedCount;
    markTraceStageLocked(
        traceId, ADAPT_BT_OUTPUT_TRACE_QUEUED, nowUs);
  } else {
    ++notifyBackpressureCount;
    notifyBackpressureSeen = true;
    if (notificationPending &&
        notificationPendingHandle == handle &&
        notificationPendingCid == intrDcid &&
        pendingRevision == revision &&
        notificationPendingGeneration == generation &&
        memcmp(&notificationPendingReport, &report,
               sizeof(report)) == 0) {
      if (handle == connectionHandle &&
          generation == connectionGeneration &&
          lastQueuedRevision == revision &&
          lastNotifiedSequence == frameSequence &&
          lastNotifyAtUs == nowUs) {
        lastNotifiedSequence = previousNotifiedSequence;
        lastQueuedRevision = previousQueuedRevision;
        lastNotifyAtUs = previousNotifyAtUs;
        if (clearedForcedNotification) forceNotify = true;
      }
      clearNotificationPendingLocked();
    }
  }
  portEXIT_CRITICAL(&stateMux);
}
