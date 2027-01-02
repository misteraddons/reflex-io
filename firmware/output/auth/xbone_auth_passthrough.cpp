#include "../../product_config.h"

#include "xbone_auth_passthrough.h"

#if defined(ENABLE_EXPERIMENTAL_XBOXONE_OUTPUT) && defined(ENABLE_USB_AUTH_SIDECAR)

#include <Arduino.h>
#include <string.h>
#include <tusb.h>
#include "pico/mutex.h"

#include "../../input/usb_host/usb_xinput_host.h"
#include "../../input/usb_host/xboxone_host_init_packets.h"
#include "../output_runtime_state.h"
#include "../xboxone/out_xboxone.h"
#include "../xboxone/xgip_protocol.h"

namespace {

auto_init_recursive_mutex(xbone_auth_state_mutex);

bool authDonorOutputActive() {
  return canonicalizeOutputMode(get_effective_output_mode()) ==
             OUTPUT_XBOXONE &&
         !xboxone_windows_multi_enabled();
}

class XboneAuthStateGuard {
 public:
  XboneAuthStateGuard() {
    recursive_mutex_enter_blocking(&xbone_auth_state_mutex);
  }
  ~XboneAuthStateGuard() {
    recursive_mutex_exit(&xbone_auth_state_mutex);
  }
  XboneAuthStateGuard(const XboneAuthStateGuard&) = delete;
  XboneAuthStateGuard& operator=(const XboneAuthStateGuard&) = delete;
};

enum XboneAuthState : uint8_t {
  XBONE_AUTH_IDLE = 0,
  XBONE_AUTH_SEND_CONSOLE_TO_DONGLE = 1,
  XBONE_AUTH_WAIT_CONSOLE_TO_DONGLE = 2,
};

struct QueuedReport {
  uint8_t data[64];
  uint16_t len;
};

constexpr uint8_t kReportQueueSize = 12;
constexpr uint8_t kAuthPacketQueueSize = 4;
constexpr uint32_t kReportQueueIntervalMs = 15;
constexpr uint8_t kXboxOneHostType = 2;
constexpr uint8_t kMaxAuthDonorCandidates = 4;

struct AuthDonorCandidate {
  bool mounted;
  uint8_t dev_addr;
  uint8_t instance;
  uint16_t vid;
  uint16_t pid;
};

constexpr uint8_t kPowerOn[] = {
  0x06, 0x62, 0x45, 0xb8, 0x77, 0x26, 0x2c, 0x55,
  0x53, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1f
};
constexpr uint8_t kPowerOnSingle[] = {0x00};
constexpr uint8_t kPowerReset[] = {0x07};
constexpr uint8_t kLedOn[] = {0x00, 0x01, 0x14};
constexpr uint8_t kRumbleOn[] = {0x00, 0x0f, 0x00, 0x00, 0x00, 0x00, 0xff, 0x00, 0xeb};

// Report compile-time availability even before a donor is mounted. Provider
// readiness remains false until the wired Xbox One/Series controller completes
// its descriptor exchange.
XboxOneAuthSidecarStatus status = {true};
XboxOneAuthPacket consolePacket = {};
XboxOneAuthPacket donglePackets[kAuthPacketQueueSize] = {};
volatile bool consolePacketValid = false;
volatile uint8_t consolePacketState = XBONE_AUTH_IDLE;
volatile uint8_t donglePacketHead = 0;
volatile uint8_t donglePacketTail = 0;
bool dongleReceivePaused = false;
bool descriptorlessDonorAlive = false;
bool sessionRestarted = false;
bool donorPowerResetAttempted = false;
bool donorPowerResetPending = false;
uint32_t sessionDongleReplyCount = 0;
XGIPProtocol incoming;
XGIPProtocol interleavedIncoming;
XGIPProtocol outgoing;
QueuedReport reportQueue[kReportQueueSize] = {};
uint8_t queueHead = 0;
uint8_t queueTail = 0;
uint32_t lastQueueSendMs = 0;
uint8_t wakeSequence = 0x40;
AuthDonorCandidate donorCandidates[kMaxAuthDonorCandidates] = {};

constexpr uint8_t kAuthTraceSize = 64;
XboxOneAuthTraceEntry authTrace[kAuthTraceSize] = {};
uint8_t authTraceHead = 0;
uint8_t authTraceCount = 0;

bool isAuthTraceCommand(uint8_t command) {
  return command == GIP_ACK_RESPONSE || command == GIP_AUTH ||
         command == GIP_FINAL_AUTH;
}

void recordAuthTraceUnlocked(uint8_t stage, const uint8_t* wire,
                             uint16_t wireLen, uint8_t command,
                             uint8_t sequence, const uint8_t* data,
                             uint16_t dataLen) {
  if (!isAuthTraceCommand(command)) {
    return;
  }
  XboxOneAuthTraceEntry& entry = authTrace[authTraceHead];
  memset(&entry, 0, sizeof(entry));
  entry.timestamp_ms = millis();
  entry.stage = stage;
  entry.command = command;
  entry.sequence = sequence;
  entry.flags = wire != nullptr && wireLen > 1 ? wire[1] : 0;
  entry.wire_length = wireLen;
  entry.data_length = dataLen;
  const uint8_t* source = wire != nullptr ? wire : data;
  const uint16_t sourceLength = wire != nullptr ? wireLen : dataLen;
  if (source != nullptr && sourceLength != 0) {
    const uint16_t copyLength =
        sourceLength < sizeof(entry.head) ? sourceLength : sizeof(entry.head);
    memcpy(entry.head, source, copyLength);
  }
  authTraceHead = static_cast<uint8_t>((authTraceHead + 1) % kAuthTraceSize);
  if (authTraceCount < kAuthTraceSize) {
    authTraceCount++;
  }
}
bool queueEmpty() {
  return queueHead == queueTail;
}

bool queueFull() {
  return static_cast<uint8_t>((queueHead + 1) % kReportQueueSize) == queueTail;
}
uint8_t queueFreeSlots() {
  const uint8_t used = static_cast<uint8_t>(
      (queueHead + kReportQueueSize - queueTail) % kReportQueueSize);
  return static_cast<uint8_t>((kReportQueueSize - 1) - used);
}


bool queueHostReport(const uint8_t* report, uint16_t len) {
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
  queueHead = static_cast<uint8_t>((queueHead + 1) % kReportQueueSize);
  status.queue_count++;
  return true;
}

void clearQueue() {
  queueHead = queueTail = 0;
  memset(reportQueue, 0, sizeof(reportQueue));
}

// generatePacket() sets the length, so it has to run before the length is read.
bool queuePacket(XGIPProtocol& packet) {
  const uint8_t* bytes = packet.generatePacket();
  return queueHostReport(bytes, packet.getPacketLength());
}

void setPacket(XboxOneAuthPacket& packet, uint8_t command, uint8_t sequence, const uint8_t* data, uint16_t len) {
  packet.command = command;
  packet.sequence = sequence;
  packet.length = (len > sizeof(packet.data)) ? sizeof(packet.data) : len;
  if (packet.length != 0 && data != nullptr) {
    memcpy(packet.data, data, packet.length);
  }
}
uint8_t donglePacketQueueDepth() {
  return static_cast<uint8_t>(
      (donglePacketHead + kAuthPacketQueueSize - donglePacketTail) %
      kAuthPacketQueueSize);
}

bool donglePacketQueueFull() {
  return static_cast<uint8_t>((donglePacketHead + 1) % kAuthPacketQueueSize) ==
      donglePacketTail;
}

bool queueCompletedDonglePacket() {
  if (donglePacketQueueFull()) {
    return false;
  }
  recordAuthTraceUnlocked(XBONE_TRACE_DONOR_AGGREGATE, nullptr, 0,
                          incoming.getCommand(), incoming.getSequence(),
                          incoming.getData(), incoming.getDataLength());
  setPacket(donglePackets[donglePacketHead],
            incoming.getCommand(), incoming.getSequence(), incoming.getData(),
            incoming.getDataLength());
  donglePacketHead = static_cast<uint8_t>(
      (donglePacketHead + 1) % kAuthPacketQueueSize);
  status.donor_queue_depth = donglePacketQueueDepth();
  if (status.donor_queue_depth > status.donor_queue_high_water) {
    status.donor_queue_high_water = status.donor_queue_depth;
  }
  status.dongle_to_console_count++;
  sessionDongleReplyCount++;
  return true;
}


void processReportQueue() {
  if (!status.mounted) {
    return;
  }
  if (queueEmpty()) {
    if (descriptorlessDonorAlive && !status.dongle_ready) {
      status.dongle_ready = true;
    }
    return;
  }

  const uint32_t now = millis();
  if (lastQueueSendMs != 0 && (now - lastQueueSendMs) < kReportQueueIntervalMs) {
    return;
  }

  QueuedReport& report = reportQueue[queueTail];
  if (usb_xinput_host_send_report(status.dev_addr, status.instance, report.data, report.len)) {
    queueTail = static_cast<uint8_t>((queueTail + 1) % kReportQueueSize);
    lastQueueSendMs = now;
    if (descriptorlessDonorAlive && !status.dongle_ready && queueEmpty()) {
      status.dongle_ready = true;
    }
  }
}

bool queueSimpleXgip(uint8_t command, uint8_t sequence, uint8_t internal, const uint8_t* data = nullptr, uint16_t len = 0) {
  if (queueFull()) {
    return false;
  }
  outgoing.reset();
  outgoing.setAttributes(command, sequence, internal, 0, 0);
  outgoing.setData(data, len);
  return queuePacket(outgoing);
}

bool queueDonorWakePacket() {
  if (!status.mounted) {
    status.wake_fail_count++;
    return false;
  }
  const uint8_t sequence = wakeSequence;
  wakeSequence++;
  if (wakeSequence == 0) {
    wakeSequence = 1;
  }
  // Keep this packet independent of `outgoing`, which may be assembling a
  // chunked console authentication request when a manual wake is requested.
  XGIPProtocol wakePacket;
  wakePacket.setAttributes(GIP_POWER_MODE_DEVICE_CONFIG, sequence, 1, 0, 0);
  wakePacket.setData(kPowerOnSingle, sizeof(kPowerOnSingle));
  if (!queuePacket(wakePacket)) {
    status.wake_fail_count++;
    return false;
  }
  status.wake_queue_count++;
  return true;
}

bool queueDonorPowerResetPacket() {
  if (!status.mounted) {
    return false;
  }
  const uint8_t sequence = wakeSequence++;
  if (wakeSequence == 0) {
    wakeSequence = 1;
  }
  // Keep this packet independent of `outgoing` just like queueDonorWakePacket().
  // Official Microsoft Xbox One/Series pads that stayed powered across a warm
  // host reboot after completing a prior auth refuse a second HOST_HELLO with
  // GIP ACK only; GIP_PWR_RESET (0x07) resets the controller so it remounts
  // with a fresh auth session without requiring a 5V VBUS power drop.
  XGIPProtocol resetPacket;
  resetPacket.setAttributes(GIP_POWER_MODE_DEVICE_CONFIG, sequence, 1, 0, 0);
  resetPacket.setData(kPowerReset, sizeof(kPowerReset));
  return queuePacket(resetPacket);
}

bool queueDonorStartupPackets() {
  if (!status.mounted) {
    status.wake_fail_count++;
    return false;
  }
  const uint8_t packetCount =
      xboxone_host_init::authDonorPacketCount(status.vid, status.pid);
  for (uint8_t ordinal = 0; ordinal < packetCount; ++ordinal) {
    uint8_t report[64] = {};
    uint8_t len = 0;
    const uint8_t sequence = wakeSequence++;
    if (wakeSequence == 0) {
      wakeSequence = 1;
    }
    if (!xboxone_host_init::authDonorPacketAt(
            status.vid, status.pid, ordinal, sequence, report,
            sizeof(report), &len) ||
        !queueHostReport(report, len)) {
      status.wake_fail_count++;
      return false;
    }
    if (report[0] == GIP_POWER_MODE_DEVICE_CONFIG && len == 5 &&
        report[3] == 1 && report[4] == 0) {
      status.wake_queue_count++;
    }
  }
  return true;
}

bool markDongleReadyIfDescriptorComplete() {
  if ((incoming.getChunked() && !incoming.endOfChunk()) || status.dongle_ready) {
    return true;
  }
  if (queueFreeSlots() < 4) {
    return false;
  }

  queueSimpleXgip(GIP_POWER_MODE_DEVICE_CONFIG, 2, 1, kPowerOn, sizeof(kPowerOn));
  queueSimpleXgip(GIP_POWER_MODE_DEVICE_CONFIG, 3, 1, kPowerOnSingle, sizeof(kPowerOnSingle));
  queueSimpleXgip(GIP_CMD_LED_ON, 1, 0, kLedOn, sizeof(kLedOn));
  queueSimpleXgip(GIP_CMD_RUMBLE, 1, 0, kRumbleOn, sizeof(kRumbleOn));
  status.dongle_ready = true;
  return true;
}

bool markDescriptorlessDongleReady() {
  if (status.dongle_ready) {
    return true;
  }

  // Official Xbox Series controllers and GIP auth dongles (e.g. PowerA /
  // BooterX) do not necessarily repeat ANNOUNCE or provide a device descriptor
  // after a warm host attach. RetroZord treats them as usable after its
  // ordered power/wired-mode startup train. Latching a valid keepalive or
  // input packet here and promoting once the queue drains (including any ACK
  // just queued for that packet) proves the donor is awake without weakening
  // the gate to a merely mounted USB interface.
  descriptorlessDonorAlive = true;
  if (queueEmpty()) {
    status.dongle_ready = true;
  }
  return true;
}

bool dongleAckQueued = false;
bool interleavedReportPending = false;
bool processInterleavedDongleReport() {
  if (interleavedIncoming.ackRequired() && !dongleAckQueued) {
    if (queueFull()) {
      return false;
    }
    const uint8_t* ack = interleavedIncoming.generateAckPacket();
    const uint16_t ackLength = interleavedIncoming.getPacketLength();
    recordAuthTraceUnlocked(XBONE_TRACE_TO_DONOR_RAW, ack, ackLength,
                            GIP_ACK_RESPONSE,
                            interleavedIncoming.getSequence(), nullptr, 0);
    if (!queueHostReport(ack, ackLength)) {
      return false;
    }
    dongleAckQueued = true;
  }
  dongleAckQueued = false;
  return true;
}
bool processIncomingDongleReport() {
  if (incoming.ackRequired() && !dongleAckQueued) {
    if (queueFull()) {
      return false;
    }
    const uint8_t* ack = incoming.generateAckPacket();
    const uint16_t ackLength = incoming.getPacketLength();
    recordAuthTraceUnlocked(XBONE_TRACE_TO_DONOR_RAW, ack, ackLength,
                            GIP_ACK_RESPONSE, incoming.getSequence(),
                            nullptr, 0);
    if (!queueHostReport(ack, ackLength)) {
      return false;
    }
    dongleAckQueued = true;
  }

  bool processed = true;
  switch (incoming.getCommand()) {
    case GIP_ANNOUNCE:
      processed = queueSimpleXgip(GIP_DEVICE_DESCRIPTOR, 1, 1);
      break;
    case GIP_DEVICE_DESCRIPTOR:
      processed = markDongleReadyIfDescriptorComplete();
      break;
    case GIP_KEEPALIVE:
    case GIP_INPUT_REPORT:
    case GIP_VIRTUAL_KEYCODE:
    case GIP_HID_REPORT:
      processed = markDescriptorlessDongleReady();
      break;
    case GIP_AUTH:
    case GIP_FINAL_AUTH:
      if (!incoming.getChunked() || incoming.endOfChunk()) {
        processed = queueCompletedDonglePacket();
        if (processed) {
          incoming.reset();
        }
      }
      break;
    default:
      break;
  }
  if (processed) {
    dongleAckQueued = false;
  }
  return processed;
}

void processConsolePacket() {
  if (consolePacketState == XBONE_AUTH_SEND_CONSOLE_TO_DONGLE && consolePacketValid) {
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    const bool isChunked = consolePacket.length > XGIP_MAX_CHUNK_SIZE;
    const bool needsAck = consolePacket.length > 2;
    outgoing.reset();
    outgoing.setAttributes(consolePacket.command, consolePacket.sequence, 1, isChunked, needsAck);
    outgoing.setData(consolePacket.data, consolePacket.length);
    consolePacketValid = false;
    consolePacketState = XBONE_AUTH_WAIT_CONSOLE_TO_DONGLE;
    status.state = XBONE_AUTH_WAIT_CONSOLE_TO_DONGLE;
  }

  if (consolePacketState == XBONE_AUTH_WAIT_CONSOLE_TO_DONGLE) {
    // generatePacket() advances the chunk cursor. Never generate until the
    // bounded host queue has room or a retry would silently skip a chunk.
    if (queueFull()) {
      return;
    }
    const uint8_t* packet = outgoing.generatePacket();
    const uint16_t packetLength = outgoing.getPacketLength();
    recordAuthTraceUnlocked(XBONE_TRACE_TO_DONOR_RAW, packet, packetLength,
                            outgoing.getCommand(), outgoing.getSequence(),
                            nullptr, 0);
    queueHostReport(packet, packetLength);
    if (!outgoing.getChunked() || outgoing.endOfChunk()) {
      consolePacketState = XBONE_AUTH_IDLE;
      status.state = XBONE_AUTH_IDLE;
    }
  }
}

int8_t findDonorCandidate(uint8_t dev_addr, uint8_t instance) {
  for (uint8_t index = 0; index < kMaxAuthDonorCandidates; ++index) {
    if (donorCandidates[index].mounted &&
        donorCandidates[index].dev_addr == dev_addr &&
        donorCandidates[index].instance == instance) {
      return static_cast<int8_t>(index);
    }
  }
  return -1;
}

uint8_t donorCandidateCount() {
  uint8_t count = 0;
  for (const AuthDonorCandidate& candidate : donorCandidates) {
    if (candidate.mounted) {
      count++;
    }
  }
  return count;
}

AuthDonorCandidate* firstDonorCandidate() {
  for (AuthDonorCandidate& candidate : donorCandidates) {
    if (candidate.mounted) {
      return &candidate;
    }
  }
  return nullptr;
}

bool registerDonorCandidate(uint8_t dev_addr, uint8_t instance) {
  if (findDonorCandidate(dev_addr, instance) >= 0) {
    return true;
  }
  for (AuthDonorCandidate& candidate : donorCandidates) {
    if (candidate.mounted) {
      continue;
    }
    candidate.mounted = true;
    candidate.dev_addr = dev_addr;
    candidate.instance = instance;
    tuh_vid_pid_get(dev_addr, &candidate.vid, &candidate.pid);
    return true;
  }
  return false;
}

void removeDonorCandidate(uint8_t dev_addr, uint8_t instance) {
  const int8_t index = findDonorCandidate(dev_addr, instance);
  if (index >= 0) {
    memset(&donorCandidates[index], 0, sizeof(donorCandidates[index]));
  }
}

void clearSessionBuffersUnlocked() {
  consolePacketValid = false;
  consolePacketState = XBONE_AUTH_IDLE;
  status.state = XBONE_AUTH_IDLE;
  donglePacketHead = 0;
  donglePacketTail = 0;
  status.donor_queue_depth = 0;
  dongleReceivePaused = false;
  dongleAckQueued = false;
  interleavedReportPending = false;
  sessionDongleReplyCount = 0;
  incoming.reset();
  interleavedIncoming.reset();
  outgoing.reset();
  clearQueue();
}

void clearDonorTransportUnlocked(bool preserveCompletedSession) {
  const XboxOneAuthSidecarStatus previous = status;
  const uint32_t mountCount = status.mount_count;
  memset(&status, 0, sizeof(status));
  status.supported = true;
  status.mount_count = mountCount;
  if (preserveCompletedSession) {
    status = previous;
    status.mounted = false;
    status.dongle_ready = false;
    status.donor_removable = true;
    status.dev_addr = 0;
    status.instance = 0;
    status.state = XBONE_AUTH_IDLE;
    status.vid = 0;
    status.pid = 0;
  }
  status.candidate_count = donorCandidateCount();
  descriptorlessDonorAlive = false;
  sessionRestarted = false;
  donorPowerResetPending = false;
  memset(&consolePacket, 0, sizeof(consolePacket));
  memset(donglePackets, 0, sizeof(donglePackets));
  clearSessionBuffersUnlocked();
  lastQueueSendMs = 0;
  wakeSequence = 0x40;
}

void activateDonorCandidate(const AuthDonorCandidate& candidate) {
  status.mounted = true;
  status.dongle_ready = false;
  descriptorlessDonorAlive = false;
  sessionRestarted = false;
  donorPowerResetPending = false;
  sessionDongleReplyCount = 0;
  status.donor_removable = false;
  status.dev_addr = candidate.dev_addr;
  status.instance = candidate.instance;
  status.vid = candidate.vid;
  status.pid = candidate.pid;
  status.mount_count++;
  status.candidate_count = donorCandidateCount();
  queueDonorStartupPackets();
}

}  // namespace

void xbone_auth_passthrough_reset() {
  XboneAuthStateGuard guard;
  memset(donorCandidates, 0, sizeof(donorCandidates));
  donorPowerResetAttempted = false;
  clearDonorTransportUnlocked(false);
}

void xbone_auth_passthrough_task() {
  XboneAuthStateGuard guard;
  if (!authDonorOutputActive()) {
    if (status.mounted || donorCandidateCount() != 0) {
      memset(donorCandidates, 0, sizeof(donorCandidates));
      donorPowerResetAttempted = false;
      clearDonorTransportUnlocked(false);
    }
    return;
  }
  processConsolePacket();
  if (donorPowerResetPending && consolePacketState == XBONE_AUTH_IDLE &&
      queueDonorPowerResetPacket()) {
    donorPowerResetPending = false;
  }
  processReportQueue();
}

void xbone_auth_passthrough_mount(uint8_t dev_addr, uint8_t instance, uint8_t controller_type, uint8_t subtype) {
  XboneAuthStateGuard guard;
  (void)subtype;
  // Only native Xbox One console output needs a physical authentication
  // donor. Every other output personality must leave this pad available as
  // ordinary input, including DInput, XInput, Switch, and Windows multi-GIP.
  if (!authDonorOutputActive()) {
    return;
  }
  // Donor qualification is the Xbox One/Series GIP interface type established
  // from FF/47/D0 descriptors. VID/PID is retained only for controller-specific
  // startup quirks, never as an authentication allowlist.
  if (controller_type != kXboxOneHostType || status.auth_completed) {
    return;
  }
  if (!registerDonorCandidate(dev_addr, instance)) {
    return;
  }
  status.candidate_count = donorCandidateCount();
  if (status.mounted) {
    return;
  }

  clearDonorTransportUnlocked(false);
  AuthDonorCandidate* candidate = firstDonorCandidate();
  if (candidate == nullptr) {
    return;
  }
  // Activation sends the ordered controller-specific startup train needed to
  // wake a genuine wired donor after a warm RP2040 reboot.
  activateDonorCandidate(*candidate);
}

void xbone_auth_passthrough_umount(uint8_t dev_addr, uint8_t instance) {
  XboneAuthStateGuard guard;
  const bool active = status.mounted && status.dev_addr == dev_addr &&
                      status.instance == instance;
  removeDonorCandidate(dev_addr, instance);
  status.candidate_count = donorCandidateCount();
  if (!active) {
    return;
  }

  // Xbox One/Series authenticates once for the current console session. Once
  // the terminal response is accepted, donor presence is no longer required;
  // preserve that latch and release the port for a gameplay controller.
  const bool authenticated = status.auth_completed;
  if (authenticated) {
    memset(donorCandidates, 0, sizeof(donorCandidates));
  }
  clearDonorTransportUnlocked(authenticated);
  if (!authenticated) {
    AuthDonorCandidate* replacement = firstDonorCandidate();
    if (replacement != nullptr) {
      activateDonorCandidate(*replacement);
    }
  }
}

bool xbone_auth_passthrough_claims(uint8_t dev_addr, uint8_t instance) {
  XboneAuthStateGuard guard;
  return authDonorOutputActive() && status.mounted &&
         status.dev_addr == dev_addr &&
         status.instance == instance;
}

bool xbone_auth_passthrough_report_received(uint8_t dev_addr, uint8_t instance, const uint8_t* report, uint16_t len) {
  XboneAuthStateGuard guard;
  if (!status.mounted || status.dev_addr != dev_addr || status.instance != instance ||
      report == nullptr || len == 0) {
    return true;
  }
  if (dongleReceivePaused) {
    return false;
  }

  status.input_count++;
  status.last_length = len;
  const bool chunkAssemblyActive =
      incoming.getChunked() && !incoming.endOfChunk();
  const bool useInterleavedParser =
      chunkAssemblyActive && report[0] != incoming.getCommand();
  XGIPProtocol& parser = useInterleavedParser
      ? interleavedIncoming
      : incoming;
  if (useInterleavedParser) {
    interleavedIncoming.reset();
  }
  parser.parse(report, len);
  if (!parser.validate()) {
    status.invalid_count++;
    status.last_invalid_length = len;
    memset(status.last_invalid_head, 0, sizeof(status.last_invalid_head));
    const uint16_t invalidSnapshotLength =
        len < sizeof(status.last_invalid_head)
            ? len
            : static_cast<uint16_t>(sizeof(status.last_invalid_head));
    memcpy(status.last_invalid_head, report, invalidSnapshotLength);
    parser.reset();
    return true;
  }

  status.last_command = parser.getCommand();
  status.last_sequence = parser.getSequence();
  recordAuthTraceUnlocked(XBONE_TRACE_DONOR_RAW, report, len,
                          parser.getCommand(), parser.getSequence(),
                          nullptr, 0);

  dongleAckQueued = false;
  interleavedReportPending = useInterleavedParser;
  const bool processed = useInterleavedParser
      ? processInterleavedDongleReport()
      : processIncomingDongleReport();
  if (!processed) {
    // Retain the parsed report and leave donor IN unarmed until every required
    // ACK/setup/auth response can be queued without loss.
    dongleReceivePaused = true;
    status.donor_backpressure_count++;
    return false;
  }
  interleavedReportPending = false;
  if (useInterleavedParser) {
    interleavedIncoming.reset();
  }
  return true;
}

void xbone_auth_passthrough_report_sent(uint8_t dev_addr, uint8_t instance, const uint8_t* report, uint16_t len) {
  XboneAuthStateGuard guard;
  (void)report;
  (void)len;
  if (!status.mounted || status.dev_addr != dev_addr || status.instance != instance) {
    return;
  }
  status.sent_count++;
  if (report != nullptr && len >= 5 &&
      report[0] == GIP_POWER_MODE_DEVICE_CONFIG && report[2] >= 0x40 &&
      report[3] == 1 && report[4] == 0) {
    status.wake_send_count++;
  }
}

bool xbone_auth_passthrough_wake() {
  XboneAuthStateGuard guard;
  return queueDonorWakePacket();
}

bool xbone_auth_passthrough_submit_rumble(const uint8_t* report, uint16_t len) {
  XboneAuthStateGuard guard;
  return status.mounted && status.dongle_ready && status.auth_completed &&
         report != nullptr && len == 13 && report[0] == GIP_CMD_RUMBLE &&
         queueHostReport(report, len);
}

bool xbone_auth_passthrough_ready() {
  XboneAuthStateGuard guard;
  return status.mounted && status.dongle_ready;
}

bool xbone_auth_passthrough_authenticated() {
  XboneAuthStateGuard guard;
  return status.auth_completed;
}

void xbone_auth_passthrough_mark_authenticated() {
  XboneAuthStateGuard guard;
  status.auth_completed = true;
  status.donor_removable = true;
  sessionRestarted = false;
  donorPowerResetAttempted = false;
  donorPowerResetPending = false;
  // Authentication makes every standby candidate inert; only the mounted
  // donor remains claimed until it is removed.
  status.candidate_count = status.mounted ? 1 : 0;
}

void xbone_auth_passthrough_restart_session() {
  XboneAuthStateGuard guard;
  if (!status.auth_completed) {
    return;
  }
  // A donor that is still plugged in stays ready. Nothing left over from the
  // last sign-in may reach the new one.
  status.auth_completed = false;
  status.donor_removable = false;
  sessionRestarted = true;
  donorPowerResetAttempted = false;
  donorPowerResetPending = false;
  status.candidate_count = donorCandidateCount();
  clearSessionBuffersUnlocked();
}

bool xbone_auth_passthrough_submit_console_packet(uint8_t command, uint8_t sequence, const uint8_t* data, uint16_t len) {
  XboneAuthStateGuard guard;
  if (!status.mounted || len > sizeof(consolePacket.data)) {
    return false;
  }
  if (consolePacketValid || consolePacketState != XBONE_AUTH_IDLE) {
    status.console_backpressure_count++;
    return false;
  }
  if (command == GIP_AUTH && len == 2 && data != nullptr &&
      data[0] == 0x01 && data[1] == 0x01 &&
      (descriptorlessDonorAlive || sessionRestarted) &&
      !donorPowerResetAttempted && sessionDongleReplyCount == 0) {
    donorPowerResetAttempted = true;
    donorPowerResetPending = true;
  }
  setPacket(consolePacket, command, sequence, data, len);
  recordAuthTraceUnlocked(XBONE_TRACE_CONSOLE_AGGREGATE, nullptr, 0,
                          command, sequence, data, len);
  // Publish only after the complete packet copy is visible to core1.
  __atomic_thread_fence(__ATOMIC_RELEASE);
  consolePacketValid = true;
  consolePacketState = XBONE_AUTH_SEND_CONSOLE_TO_DONGLE;
  status.console_to_dongle_count++;
  status.state = XBONE_AUTH_SEND_CONSOLE_TO_DONGLE;
  return true;
}

bool xbone_auth_passthrough_take_dongle_packet(XboxOneAuthPacket* packet) {
  XboneAuthStateGuard guard;
  if (packet == nullptr || donglePacketHead == donglePacketTail) {
    return false;
  }
  *packet = donglePackets[donglePacketTail];
  donglePacketTail = static_cast<uint8_t>(
      (donglePacketTail + 1) % kAuthPacketQueueSize);
  status.donor_queue_depth = donglePacketQueueDepth();
  return true;
}

bool xbone_auth_passthrough_resume_dongle_receive() {
  XboneAuthStateGuard guard;
  if (!dongleReceivePaused) {
    return true;
  }
  const bool processed = interleavedReportPending
      ? processInterleavedDongleReport()
      : processIncomingDongleReport();
  if (!processed) {
    return false;
  }
  interleavedReportPending = false;
  interleavedIncoming.reset();
  dongleReceivePaused = false;
  status.donor_resume_count++;
  return true;
}

XboxOneAuthSidecarStatus xbone_auth_passthrough_status() {
  XboneAuthStateGuard guard;
  return status;
}

void xbone_auth_trace_record(uint8_t stage, const uint8_t* wire,
                             uint16_t wire_len, uint8_t command,
                             uint8_t sequence, const uint8_t* data,
                             uint16_t data_len) {
  XboneAuthStateGuard guard;
  recordAuthTraceUnlocked(stage, wire, wire_len, command, sequence, data,
                          data_len);
}

uint8_t xbone_auth_trace_count() {
  XboneAuthStateGuard guard;
  return authTraceCount;
}

bool xbone_auth_trace_entry(uint8_t ordinal, XboxOneAuthTraceEntry* entry) {
  XboneAuthStateGuard guard;
  if (entry == nullptr || ordinal >= authTraceCount) {
    return false;
  }
  const uint8_t oldest = static_cast<uint8_t>(
      (authTraceHead + kAuthTraceSize - authTraceCount) % kAuthTraceSize);
  *entry = authTrace[(oldest + ordinal) % kAuthTraceSize];
  return true;
}

uint8_t xbone_auth_trace_snapshot(XboxOneAuthTraceEntry* entries,
                                  uint8_t max_entries) {
  XboneAuthStateGuard guard;
  if (entries == nullptr || max_entries == 0) {
    return 0;
  }
  const uint8_t copyCount =
      authTraceCount < max_entries ? authTraceCount : max_entries;
  const uint8_t oldest = static_cast<uint8_t>(
      (authTraceHead + kAuthTraceSize - authTraceCount) % kAuthTraceSize);
  const uint8_t first = static_cast<uint8_t>(
      (oldest + authTraceCount - copyCount) % kAuthTraceSize);
  for (uint8_t index = 0; index < copyCount; ++index) {
    entries[index] = authTrace[(first + index) % kAuthTraceSize];
  }
  return copyCount;
}

void xbone_auth_trace_clear() {
  XboneAuthStateGuard guard;
  memset(authTrace, 0, sizeof(authTrace));
  authTraceHead = 0;
  authTraceCount = 0;
}

#else

void xbone_auth_passthrough_reset() {}
void xbone_auth_passthrough_task() {}
void xbone_auth_passthrough_mount(uint8_t dev_addr, uint8_t instance, uint8_t controller_type, uint8_t subtype) {
  (void)dev_addr; (void)instance; (void)controller_type; (void)subtype;
}
void xbone_auth_passthrough_umount(uint8_t dev_addr, uint8_t instance) {
  (void)dev_addr; (void)instance;
}
bool xbone_auth_passthrough_claims(uint8_t dev_addr, uint8_t instance) {
  (void)dev_addr; (void)instance;
  return false;
}
bool xbone_auth_passthrough_report_received(uint8_t dev_addr, uint8_t instance, const uint8_t* report, uint16_t len) {
  (void)dev_addr; (void)instance; (void)report; (void)len;
  return true;
}
void xbone_auth_passthrough_report_sent(uint8_t dev_addr, uint8_t instance, const uint8_t* report, uint16_t len) {
  (void)dev_addr; (void)instance; (void)report; (void)len;
}
bool xbone_auth_passthrough_resume_dongle_receive() { return true; }
bool xbone_auth_passthrough_wake() { return false; }
bool xbone_auth_passthrough_submit_rumble(const uint8_t* report, uint16_t len) {
  (void)report; (void)len;
  return false;
}
bool xbone_auth_passthrough_ready() { return false; }
bool xbone_auth_passthrough_authenticated() { return false; }
void xbone_auth_passthrough_mark_authenticated() {}
void xbone_auth_passthrough_restart_session() {}
bool xbone_auth_passthrough_submit_console_packet(uint8_t command, uint8_t sequence, const uint8_t* data, uint16_t len) {
  (void)command; (void)sequence; (void)data; (void)len;
  return false;
}
bool xbone_auth_passthrough_take_dongle_packet(XboxOneAuthPacket* packet) {
  (void)packet;
  return false;
}
XboxOneAuthSidecarStatus xbone_auth_passthrough_status() {
  XboxOneAuthSidecarStatus status = {};
#if defined(ENABLE_EXPERIMENTAL_XBOXONE_OUTPUT)
  status.supported = true;
#endif
  return status;
}
void xbone_auth_trace_record(uint8_t stage, const uint8_t* wire,
                             uint16_t wire_len, uint8_t command,
                             uint8_t sequence, const uint8_t* data,
                             uint16_t data_len) {
  (void)stage; (void)wire; (void)wire_len; (void)command;
  (void)sequence; (void)data; (void)data_len;
}
uint8_t xbone_auth_trace_count() { return 0; }
bool xbone_auth_trace_entry(uint8_t ordinal, XboxOneAuthTraceEntry* entry) {
  (void)ordinal; (void)entry;
  return false;
}
uint8_t xbone_auth_trace_snapshot(XboxOneAuthTraceEntry* entries,
                                  uint8_t max_entries) {
  (void)entries; (void)max_entries;
  return 0;
}
void xbone_auth_trace_clear() {}

#endif
