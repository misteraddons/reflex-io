// The sidecar authentication provider. It is never exported: only products
// with ENABLE_USB_AUTH_SIDECAR include it.

#include <Arduino.h>
#include <stdio.h>
#include <string.h>
#include <tusb.h>
#if defined(ADAPT_FEATURE_PS4_ARCADE_SIDECAR)
#include <atomic>
#endif
#include "pico/mutex.h"

#include "../../platform/usb_host_bridge.h"
#include "../out_report.h"
#include "../output_capabilities.h"
#include "auth_status.h"
#include "mayflash_s5_protocol.h"
#include "ps4_auth_crc.h"

// Defined by the USB host service; false when no onboard hub is fitted.
bool usb_host_service_force_hub_port_reset(uint8_t port);
bool usb_host_service_force_hub_port_bus_reset(uint8_t port);

namespace {
auto_init_recursive_mutex(ps_auth_state_mutex);

class PsAuthStateGuard {
 public:
  PsAuthStateGuard() {
    recursive_mutex_enter_blocking(&ps_auth_state_mutex);
  }
  ~PsAuthStateGuard() {
    recursive_mutex_exit(&ps_auth_state_mutex);
  }
  PsAuthStateGuard(const PsAuthStateGuard&) = delete;
  PsAuthStateGuard& operator=(const PsAuthStateGuard&) = delete;
};

enum DongleAuthState : uint8_t {
  AUTH_IDLE = 0,
  AUTH_SENDING_RESET = 1,
  AUTH_SENDING_NONCE = 2,
  AUTH_WAITING_FOR_SIG = 3,
  AUTH_RECEIVING_SIG = 4,
  AUTH_P5G_SEND_F0 = 16,
  AUTH_P5G_SEND_F0_WAIT = 17,
  AUTH_P5G_RECV_F1 = 18,
  AUTH_P5G_RECV_F1_WAIT = 19,
  AUTH_P5G_RECV_F2_DELAY = 20,
  AUTH_P5G_RECV_F2 = 21,
  AUTH_P5G_RECV_F2_WAIT = 22,
};

enum DongleProtocol : uint8_t {
  AUTH_PROTOCOL_NONE = 0,
  AUTH_PROTOCOL_PS4 = 1,
  AUTH_PROTOCOL_P5GENERAL = 2,
  AUTH_PROTOCOL_MAYFLASH_S5 = 3,
};

enum DongleLastError : uint8_t {
  AUTH_ERR_NONE = 0,
  AUTH_ERR_NOT_READY = 1,
  AUTH_ERR_BAD_LENGTH = 2,
  AUTH_ERR_QUEUE_BUSY = 3,
  AUTH_ERR_TIMEOUT = 4,
  AUTH_ERR_BAD_CRC = 5,
  AUTH_ERR_TRANSFER = 6,
};

constexpr uint8_t kReportF0PayloadSize = 63;
constexpr uint8_t kReportF1PayloadSize = 63;
constexpr uint8_t kReportF2PayloadSize = 15;
constexpr uint8_t kReportF3PayloadSize = 7;
constexpr uint8_t kPsAuthNoncePages = 5;
constexpr uint8_t kPsAuthSignaturePages = 19;
constexpr uint8_t kPsAuthPageBytes = 56;
constexpr uint8_t kP5GeneralReportSize = 64;
constexpr uint8_t kP5GeneralReportSequenceOffset = 12;
constexpr uint8_t kP5GeneralReportHashOffset = 56;

#ifndef PS5_AUTH_REPORT_REPEAT_COUNT
#define PS5_AUTH_REPORT_REPEAT_COUNT 4u
#endif
// With PS_AUTH_S5_PS5_PROVIDER (ps_auth_dongle_runtime.h), a MagicBoots/
// Mayflash S5 on the hub's port 1 signs PS5 reports as a DualSense
// (mayflash_s5_sidecar.inc). Products without an onboard hub never see one
// there, so JVSIO2USB ignores it on J2 either way.
constexpr uint32_t kP5GeneralBusyTimeoutUs = 250000u;
constexpr uint32_t kPs4BusyTimeoutUs = 1000000u;
// Twice USB 2.0's 500 ms limit on a control data stage, so a slow but legal
// dongle transfer is never cut short.
constexpr uint32_t kP5GeneralFeatureTimeoutUs = 1000000u;
constexpr uint8_t kAuthSetReportMaxRetries = 3;

// Donor source of truth:
// Adapt-Dev retains the RetroZord donor ps_auth.cpp snapshot used for this layout.
constexpr uint8_t kOutput03Ps4[] = {
  0x21, 0x27, 0x04, 0x4d, 0x00, 0x2c, 0x56,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x0D, 0x0D, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

// From GP2040-CE's P5General mode (output_0x03, PR #1546). MIT, Copyright (c)
// 2024 OpenStickCommunity; notice in third_party/licenses/GP2040-CE-LICENSE.
constexpr uint8_t kOutput03Ps5[] = {
  0x21, 0x28, 0x03, 0xC3, 0x00, 0x2C, 0x56,
  0x01, 0x00, 0xD0, 0x07, 0x00, 0x80, 0x04, 0x00,
  0x00, 0x80, 0x0D, 0x0D, 0x84, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

constexpr uint8_t kOutputF3[] = {0x00, 0x38, 0x38, 0x00, 0x00, 0x00, 0x00};

uint8_t authDev = 0;
uint8_t authInstance = 0;
uint8_t authRootPort = 0;
bool s5Unlocked = false;
uint16_t authVid = 0;
uint16_t authPid = 0;
uint16_t lastVid = 0;
uint16_t lastPid = 0;
uint16_t lastDescLen = 0;
uint8_t lastReportCount = 0;
bool lastDescriptorCandidate = false;
uint8_t authProtocol = AUTH_PROTOCOL_NONE;
bool authConnected = false;
bool authBusy = false;
uint32_t authBusySinceUs = 0;
bool signatureReady = false;
bool usePs5Identity = false;
#if defined(ADAPT_FEATURE_PS4_ARCADE_SIDECAR)
// Booter5 and some playable pads share an ID. Require the observed right-port
// interface shape as well as the existing PS4 provider descriptor check.
uint8_t arcadeDev = 0;
uint8_t arcadeInstance = 0;
std::atomic<bool> arcadeObserved{false};
enum class Ps4Definition : uint8_t { Unread, Gamepad, Arcade };
Ps4Definition ps4Definition = Ps4Definition::Unread;
bool ps4ArcadeReported = false;
std::atomic<bool> ps4DefinitionChanged{false};

Ps4Definition currentPs4Definition() {
  return arcadeDev != 0 && authConnected && authDev == arcadeDev &&
                 authInstance == arcadeInstance && authProtocol == AUTH_PROTOCOL_PS4
      ? Ps4Definition::Arcade : Ps4Definition::Gamepad;
}

void updatePs4DefinitionChange() {
  ps4DefinitionChanged = ps4Definition != Ps4Definition::Unread &&
                         ps4Definition != currentPs4Definition();
}

bool latchArcadeDefinition() {
  if (ps4Definition == Ps4Definition::Unread) {
    ps4Definition = currentPs4Definition();
  }
  return ps4Definition == Ps4Definition::Arcade;
}
#endif
uint8_t authState = AUTH_IDLE;
uint8_t nonceId = 0;
uint8_t noncePart = 0;
uint8_t noncePagesReceived = 0;
uint8_t signaturePart = 0;
uint8_t authSetReportRetryCount = 0;
union AuthScratchBuffers {
  struct {
    uint8_t nonce[300];
    uint8_t signature[1140];
    uint8_t setBuffer[64];
  } ps4;
  struct {
    uint8_t hashPending[64];
    uint8_t hashInFlight[64];
    uint8_t hashFinish[64];
    uint8_t authBuffer[64];
    uint8_t lastReport[64];
  } ps5;
};

AuthScratchBuffers authScratch = {};
uint8_t p5RepeatCount = 0;
uint8_t p5F1Count = 0;
uint32_t p5AuthF2ReadyAtUs = 0;
uint32_t p5FeatureWaitSinceUs = 0;
bool p5HashPending = false;
bool p5HashInFlight = false;
bool p5HashRetryNeeded = false;
bool p5HashReady = false;
bool p5GeneralObserved = false;
uint8_t p5GeneralObservedDev = 0;
uint8_t p5GeneralObservedInstance = 0;
uint32_t p5ReportSequence = 0;
enum class Ps5HostSession : uint8_t { New, Active, Invalidated, Reconnecting };
Ps5HostSession ps5HostSession = Ps5HostSession::New;
uint32_t p5LastDongleQueueUs = 0;
uint32_t p5LastHostReportUs = 0;
uint32_t p5LastActiveRefreshUs = 0;
uint32_t p5LastDongleInputUs = 0;
uint8_t lastError = AUTH_ERR_NONE;
#ifdef ENABLE_PS4_DONOR_ONLY_BENCH
Ps4RejectedFrame rejectedFrame{};

void recordRejectedFrame(uint8_t id, const uint8_t* report, uint16_t len,
                         uint16_t payloadSize) {
  const char* reason = "LENGTH";
  if (report && len >= 4 && (len == payloadSize || len == payloadSize + 1u)) {
    if (len != payloadSize && report[0] != id) {
      reason = "REPORT_ID";
    } else {
      const uint8_t* tail = report + len - 4;
      reason = (tail[0] | tail[1] | tail[2] | tail[3]) ? "CRC_MISMATCH" : "CRC_ZERO";
    }
  }
  rejectedFrame = {rejectedFrame.count + 1u, len, id, reason};
}
#endif
uint32_t getReportCount = 0;
uint32_t setReportCount = 0;
uint32_t sentReportCount = 0;
uint32_t inputReportCount = 0;
uint32_t p5PrepareCount = 0;
uint32_t p5HostSubmitCount = 0;
uint32_t p5QueueBusyCount = 0;
uint32_t p5LastHostDeltaUs = 0;
uint32_t p5LastDongleDeltaUs = 0;
uint32_t p5HashTimeoutCount = 0;
uint8_t lastHostGetId = 0;
uint8_t lastHostSetId = 0;
uint16_t lastHostGetLen = 0;
uint16_t lastHostSetLen = 0;
uint8_t lastP5F0Command = 0;
uint8_t lastP5F0Detail = 0;
uint8_t lastDongleQueueId = 0;
uint8_t lastDongleQueueType = 0;
uint16_t lastDongleQueueLen = 0;
uint8_t lastDongleGetDoneId = 0;
uint16_t lastDongleGetDoneLen = 0;
uint8_t lastDongleSetDoneId = 0;
uint16_t lastDongleSentLen = 0;
uint16_t lastDongleInputLen = 0;
uint8_t lastP5RawButtons0 = 0;
uint8_t lastP5RawButtons1 = 0;
uint8_t lastP5RawButtons2 = 0;
uint8_t lastP5SignedButtons0 = 0;
uint8_t lastP5SignedButtons1 = 0;
uint8_t lastP5SignedButtons2 = 0;
uint8_t lastP5F2Status0 = 0;
uint8_t lastP5F2Status1 = 0;
uint8_t lastP5F2Status2 = 0;
uint32_t p5HashMismatchCount = 0;

enum AuthTraceCode : uint8_t {
  TRACE_DEV_SEEN = 1,
  TRACE_DEV_ACCEPT = 2,
  TRACE_DEV_IGNORE = 3,
  TRACE_DEV_DISC = 4,
  TRACE_GET_REQ = 5,
  TRACE_SET_REQ = 6,
  TRACE_QUEUE = 7,
  TRACE_GET_DONE = 8,
  TRACE_SET_DONE = 9,
  TRACE_SENT_DONE = 10,
  TRACE_INPUT = 11,
  TRACE_ERROR = 12,
  TRACE_STATE = 13,
};

#ifdef ENABLE_USB_AUTH_SERIAL_TRACE
struct AuthTraceEvent {
  uint32_t ms;
  uint8_t code;
  uint8_t a;
  uint8_t b;
  uint16_t c;
  uint16_t d;
};

constexpr uint8_t kAuthTraceRingSize = 64;
volatile uint8_t authTraceHead = 0;
volatile uint8_t authTraceTail = 0;
AuthTraceEvent authTraceRing[kAuthTraceRingSize] = {};

const __FlashStringHelper* traceCodeName(uint8_t code) {
  switch (code) {
    case TRACE_DEV_SEEN: return F("DEV");
    case TRACE_DEV_ACCEPT: return F("ACCEPT");
    case TRACE_DEV_IGNORE: return F("IGNORE");
    case TRACE_DEV_DISC: return F("DISC");
    case TRACE_GET_REQ: return F("GET_REQ");
    case TRACE_SET_REQ: return F("SET_REQ");
    case TRACE_QUEUE: return F("QUEUE");
    case TRACE_GET_DONE: return F("GET_DONE");
    case TRACE_SET_DONE: return F("SET_DONE");
    case TRACE_SENT_DONE: return F("SENT_DONE");
    case TRACE_INPUT: return F("INPUT");
    case TRACE_ERROR: return F("ERROR");
    case TRACE_STATE: return F("STATE");
    default: return F("EV");
  }
}

void traceEvent(uint8_t code,
                uint8_t a = 0,
                uint8_t b = 0,
                uint16_t c = 0,
                uint16_t d = 0) {
  const uint8_t next = (uint8_t)((authTraceHead + 1) % kAuthTraceRingSize);
  if (next == authTraceTail) {
    authTraceTail = (uint8_t)((authTraceTail + 1) % kAuthTraceRingSize);
  }
  authTraceRing[authTraceHead] = {millis(), code, a, b, c, d};
  authTraceHead = next;
}

void traceState(uint8_t state) {
  traceEvent(TRACE_STATE, state, authBusy ? 1 : 0,
             (uint16_t)((noncePart << 8) | signaturePart),
             (uint16_t)((authProtocol << 8) | lastError));
}
#else
void traceEvent(uint8_t, uint8_t = 0, uint8_t = 0, uint16_t = 0, uint16_t = 0) {}
void traceState(uint8_t) {}
#endif

void setAuthBusy(bool value) {
  authBusy = value;
  authBusySinceUs = value ? micros() : 0;
}

bool handlePs4NonceTransferFailure(uint8_t error) {
  if (usePs5Identity || authProtocol != AUTH_PROTOCOL_PS4 ||
      authState != AUTH_SENDING_NONCE || lastDongleQueueId != 0xF0) {
    return false;
  }

  lastError = error;
  traceEvent(TRACE_ERROR, error, noncePart, authSetReportRetryCount,
             authState);
  if (authSetReportRetryCount < kAuthSetReportMaxRetries) {
    authSetReportRetryCount++;
    return true;
  }

  authState = AUTH_IDLE;
  noncePart = 0;
  signaturePart = 0;
  signatureReady = false;
  authSetReportRetryCount = 0;
  traceState(authState);
  return true;
}

// The P5General state alone says which feature transfer is outstanding:
// signing reports go out between them, so lastDongleQueueId can read 0.
bool handleP5SetReportFailure(uint8_t error) {
  if (!usePs5Identity || authProtocol != AUTH_PROTOCOL_P5GENERAL ||
      authState != AUTH_P5G_SEND_F0_WAIT) {
    return false;
  }

  lastError = error;
  traceEvent(TRACE_ERROR, error, authScratch.ps5.authBuffer[1],
             authSetReportRetryCount, authState);
  if (authSetReportRetryCount < kAuthSetReportMaxRetries) {
    authSetReportRetryCount++;
    authState = AUTH_P5G_SEND_F0;
  } else {
    authSetReportRetryCount = 0;
    authState = AUTH_IDLE;
  }
  traceState(authState);
  return true;
}

// A failed or lost F1/F2 fetch is retried, then abandoned. The console's next
// F0 is accepted only in AUTH_IDLE, so the exchange must never stay waiting.
bool handleP5GetReportFailure(uint8_t error) {
  if (!usePs5Identity || authProtocol != AUTH_PROTOCOL_P5GENERAL ||
      (authState != AUTH_P5G_RECV_F1_WAIT &&
       authState != AUTH_P5G_RECV_F2_WAIT)) {
    return false;
  }

  lastError = error;
  traceEvent(TRACE_ERROR, error,
             authState == AUTH_P5G_RECV_F2_WAIT ? 0xF2 : 0xF1,
             authSetReportRetryCount, authState);
  if (authSetReportRetryCount < kAuthSetReportMaxRetries) {
    authSetReportRetryCount++;
    if (authState == AUTH_P5G_RECV_F1_WAIT) {
      p5F1Count++;  // Queueing the failed fetch used one up.
      authState = AUTH_P5G_RECV_F1;
    } else {
      authState = AUTH_P5G_RECV_F2;
    }
  } else {
    authSetReportRetryCount = 0;
    p5F1Count = 0;
    authState = AUTH_IDLE;
  }
  traceState(authState);
  return true;
}

void recoverStaleAuthBusyIfNeeded() {
  if (!authBusy || authBusySinceUs == 0) {
    return;
  }
  const bool p5General =
      usePs5Identity && authProtocol == AUTH_PROTOCOL_P5GENERAL;
  const uint32_t timeoutUs =
      p5General ? kP5GeneralBusyTimeoutUs : kPs4BusyTimeoutUs;
  if ((uint32_t)(micros() - authBusySinceUs) <= timeoutUs) {
    return;
  }
  traceEvent(TRACE_ERROR, AUTH_ERR_TIMEOUT, lastDongleQueueId,
             lastDongleQueueLen, authState);
  setAuthBusy(false);
  const bool retryingPs4Nonce =
      handlePs4NonceTransferFailure(AUTH_ERR_TIMEOUT);
  // The queue reset below drops a feature transfer still queued behind the
  // stalled one, so a P5General exchange waiting on it retries now.
  const bool retryingP5Feature =
      !retryingPs4Nonce && (handleP5SetReportFailure(AUTH_ERR_TIMEOUT) ||
                            handleP5GetReportFailure(AUTH_ERR_TIMEOUT));
  if (!retryingPs4Nonce && !retryingP5Feature) {
    lastError = AUTH_ERR_TIMEOUT;
  }
  if (p5General) {
    p5HashInFlight = false;
    p5HashRetryNeeded = true;
    p5LastDongleQueueUs = 0;
    p5HashTimeoutCount++;
  } else if (!retryingPs4Nonce) {
    authState = AUTH_IDLE;
    noncePart = 0;
    noncePagesReceived = 0;
    signaturePart = 0;
    signatureReady = false;
  }
  do_reset_out_report_queue();
}

uint8_t ps5RepeatCountDefault() {
  return (PS5_AUTH_REPORT_REPEAT_COUNT > 255u)
    ? 255u
    : (uint8_t)PS5_AUTH_REPORT_REPEAT_COUNT;
}

void queuePs5HashReport(const uint8_t* report) {
  memcpy(authScratch.ps5.hashPending, report, kP5GeneralReportSize);
  memset(authScratch.ps5.hashPending + kP5GeneralReportHashOffset, 0,
         kP5GeneralReportSize - kP5GeneralReportHashOffset);
  const uint32_t sequence = ++p5ReportSequence;
  memcpy(authScratch.ps5.hashPending + kP5GeneralReportSequenceOffset,
         &sequence,
         sizeof(sequence));
  p5HashPending = true;
}

void recoverStaleP5HashIfNeeded() {
  if (!usePs5Identity || authProtocol != AUTH_PROTOCOL_P5GENERAL ||
      !p5HashInFlight || p5LastDongleQueueUs == 0) {
    return;
  }
  const uint32_t ageUs = (uint32_t)(micros() - p5LastDongleQueueUs);
  if (ageUs <= kP5GeneralBusyTimeoutUs) {
    return;
  }

  // A lost signer response must not block every later input release forever.
  // Drop only the correlation state; prepare() retries the newest live frame.
  traceEvent(TRACE_ERROR, AUTH_ERR_TIMEOUT, 0, kP5GeneralReportSize, authState);
  p5HashInFlight = false;
  p5HashRetryNeeded = true;
  p5LastDongleQueueUs = 0;
  p5HashTimeoutCount++;
  lastError = AUTH_ERR_TIMEOUT;
}

bool p5FeatureWaitState(uint8_t state) {
  return state == AUTH_P5G_SEND_F0_WAIT || state == AUTH_P5G_RECV_F1_WAIT ||
         state == AUTH_P5G_RECV_F2_WAIT;
}

// The busy timeout sees a lost feature transfer only while signing reports
// keep authBusy set. With the input idle nothing else would ever end the wait.
void recoverStaleP5FeatureIfNeeded() {
  if (!usePs5Identity || authProtocol != AUTH_PROTOCOL_P5GENERAL ||
      !p5FeatureWaitState(authState) ||
      (uint32_t)(micros() - p5FeatureWaitSinceUs) <=
          kP5GeneralFeatureTimeoutUs) {
    return;
  }
  traceEvent(TRACE_ERROR, AUTH_ERR_TIMEOUT, lastDongleQueueId,
             lastDongleQueueLen, authState);
  setAuthBusy(false);
  if (!handleP5SetReportFailure(AUTH_ERR_TIMEOUT)) {
    (void)handleP5GetReportFailure(AUTH_ERR_TIMEOUT);
  }
  if (p5HashInFlight) {
    // The queue reset can drop the in-flight signing report too.
    p5HashInFlight = false;
    p5HashRetryNeeded = true;
    p5LastDongleQueueUs = 0;
  }
  do_reset_out_report_queue();
}

void storePs5FeatureResponse(uint8_t reportId,
                             const uint8_t* report,
                             uint16_t len,
                             uint8_t payloadLen) {
  memset(authScratch.ps5.authBuffer, 0, sizeof(authScratch.ps5.authBuffer));
  authScratch.ps5.authBuffer[0] = reportId;
  if (report == nullptr || len == 0) {
    return;
  }
  if (report[0] == reportId) {
    memcpy(authScratch.ps5.authBuffer, report,
           min((uint16_t)sizeof(authScratch.ps5.authBuffer), len));
    return;
  }
  memcpy(authScratch.ps5.authBuffer + 1,
         report,
         min((uint16_t)payloadLen, len));
}

bool ps5SignedReportMatchesInFlight(const uint8_t* report) {
  if (!p5HashInFlight || report == nullptr) {
    return false;
  }
  return memcmp(report, authScratch.ps5.hashInFlight,
                kP5GeneralReportSequenceOffset) == 0 &&
         memcmp(report + kP5GeneralReportSequenceOffset + sizeof(uint32_t),
                authScratch.ps5.hashInFlight + kP5GeneralReportSequenceOffset + sizeof(uint32_t),
                kP5GeneralReportHashOffset - kP5GeneralReportSequenceOffset - sizeof(uint32_t)) == 0;
}

void resetAuthTransport() {
#ifdef ENABLE_PS4_DONOR_ONLY_BENCH
  rejectedFrame = {};
#endif
  setAuthBusy(false);
  authState = AUTH_IDLE;
  noncePart = 0;
  noncePagesReceived = 0;
  signaturePart = 0;
  authSetReportRetryCount = 0;
  signatureReady = false;
  p5HashPending = false;
  p5HashInFlight = false;
  p5HashRetryNeeded = false;
  p5HashReady = false;
  p5RepeatCount = 0;
  p5F1Count = 0;
  p5ReportSequence = 0;
  p5AuthF2ReadyAtUs = 0;
  p5FeatureWaitSinceUs = 0;
  p5HashMismatchCount = 0;
  p5LastDongleQueueUs = 0;
  p5LastHostReportUs = 0;
  p5LastActiveRefreshUs = 0;
  p5LastDongleInputUs = 0;
  p5PrepareCount = 0;
  p5HostSubmitCount = 0;
  p5QueueBusyCount = 0;
  p5LastHostDeltaUs = 0;
  p5LastDongleDeltaUs = 0;
  p5HashTimeoutCount = 0;
  lastError = AUTH_ERR_NONE;
  memset(&authScratch, 0, sizeof(authScratch));
  do_reset_out_report_queue();
}

#include "mayflash_s5_sidecar.inc"

bool descriptorLooksLikeAuthDevice(const uint8_t* reportDesc, uint16_t descLen) {
  lastDescLen = descLen;
  lastReportCount = 0;
  lastDescriptorCandidate = false;
  if (reportDesc == nullptr || descLen == 0) {
    return false;
  }

  tuh_hid_report_info_t reportInfo[4];
  const uint8_t reportCount =
    tuh_hid_parse_report_descriptor(reportInfo, 4, reportDesc, descLen);
  lastReportCount = reportCount;
  for (uint8_t i = 0; i < reportCount; ++i) {
    if (reportInfo[i].usage_page == 0xFFF0 &&
        reportInfo[i].report_id == 0xF3) {
      lastDescriptorCandidate = true;
      return true;
    }
  }
  return false;
}

bool vidPidLooksLikeAuthDevice(uint16_t vid, uint16_t pid) {
  if (vid == 0x0079 && pid == 0x1893) {
    return true;  // MagicBoots for PS4
  }
  if (vid == 0x054C && pid == 0x09CC) {
    return true;  // DualShock 4 v2
  }
  if (vid == 0x0F0D && pid == 0x0084) {
    return true;  // Hori Fighting Commander PS4
  }
  return false;
}

bool vidPidLooksLikeP5General(uint16_t vid, uint16_t pid) {
  return vid == 0x2B81 && pid == 0x0101;
}

bool authSidecarShouldClaimDevices() {
  switch (canonicalizeOutputMode(outputMode)) {
    case OUTPUT_PS4:
    case OUTPUT_PS5:
      return true;
    default:
      return false;
  }
}

// With a stored key, a controller that could sign is free to play. The
// MagicBoots adapter has no controls, so it stays out of the player slots.
bool ps4SignerIsFree(uint16_t vid, uint16_t pid) {
  return canonicalizeOutputMode(outputMode) == OUTPUT_PS4 &&
         authStoredPs4KeySigns() && !(vid == 0x0079 && pid == 0x1893);
}

bool protocolProvidesMode(uint8_t protocol, outputMode_t mode) {
  if (protocol == AUTH_PROTOCOL_MAYFLASH_S5 && s5BenchProbeActive) {
    return true;
  }
  mode = canonicalizeOutputMode(mode);
  if (mode == OUTPUT_PS5) {
    return protocol == AUTH_PROTOCOL_P5GENERAL ||
           protocol == AUTH_PROTOCOL_MAYFLASH_S5;
  }
  if (mode == OUTPUT_PS4) {
    return protocol == AUTH_PROTOCOL_PS4;
  }
  return protocol != AUTH_PROTOCOL_NONE;
}

uint16_t copyReport(uint8_t* buffer,
                    uint16_t reqlen,
                    const uint8_t* source,
                    uint16_t sourceLen) {
  const uint16_t copyLen = (reqlen < sourceLen) ? reqlen : sourceLen;
  memcpy(buffer, source, copyLen);
  if (reqlen > copyLen) {
    memset(buffer + copyLen, 0, reqlen - copyLen);
  }
  return reqlen;
}

bool parsePs4FeaturePayload(uint8_t reportId,
                            const uint8_t* report,
                            uint16_t len,
                            uint16_t payloadSize,
                            uint16_t crcOffset,
                            const uint8_t** payload) {
  if (report == nullptr || payload == nullptr) {
    return false;
  }
  if (len == payloadSize + 1u && report[0] == reportId) {
    *payload = report + 1;
  } else if (len == payloadSize) {
    *payload = report;
  } else {
    return false;
  }

  const uint8_t* data = *payload;
  const uint32_t expectedCrc =
      static_cast<uint32_t>(data[crcOffset + 0]) |
      (static_cast<uint32_t>(data[crcOffset + 1]) << 8) |
      (static_cast<uint32_t>(data[crcOffset + 2]) << 16) |
      (static_cast<uint32_t>(data[crcOffset + 3]) << 24);
  return ps4AuthReportCrc32(reportId, data, crcOffset) == expectedCrc;
}

}  // namespace

void ps_auth_dongle_set_output_mode(outputMode_t mode) {
  PsAuthStateGuard guard;
#if defined(ADAPT_FEATURE_PS4_ARCADE_SIDECAR)
  ps4Definition = Ps4Definition::Unread;
  ps4ArcadeReported = false;
  ps4DefinitionChanged = false;
#endif
  if (usePs5Identity != (mode == OUTPUT_PS5)) {
    ps5HostSession = Ps5HostSession::New;
  }
  usePs5Identity = (mode == OUTPUT_PS5);
}

void ps_auth_dongle_device_connected(uint8_t dev_addr,
                                     uint8_t instance,
                                     uint16_t vid,
                                     uint16_t pid,
                                     uint8_t root_port,
                                     const uint8_t* report_desc,
                                     uint16_t desc_len) {
  PsAuthStateGuard guard;
  traceEvent(TRACE_DEV_SEEN, dev_addr, instance, vid, pid);
  lastVid = vid;
  lastPid = pid;
  const bool s5Candidate = PS_AUTH_S5_PS5_PROVIDER &&
                           mayflash_s5::matchesVidPid(vid, pid) &&
                           root_port == 1;
  if (s5Candidate) {
    s5ObservedDev = dev_addr;
    s5ObservedInstance = instance;
  }
  const bool p5GeneralCandidate = vidPidLooksLikeP5General(vid, pid);
  if (p5GeneralCandidate || s5Candidate) {
    p5GeneralObserved = true;
    p5GeneralObservedDev = dev_addr;
    p5GeneralObservedInstance = instance;
  }
  const bool s5BenchClaim = s5Candidate && s5BenchProbeActive;
  if (!authSidecarShouldClaimDevices() && !s5BenchClaim) {
    traceEvent(TRACE_DEV_IGNORE, dev_addr, instance, vid, pid);
    return;
  }
  const bool descriptorCandidate =
    descriptorLooksLikeAuthDevice(report_desc, desc_len);
  const bool vidPidCandidate = vidPidLooksLikeAuthDevice(vid, pid);
#if defined(ADAPT_FEATURE_PS4_ARCADE_SIDECAR)
  const bool arcadeCandidate = descriptorCandidate && root_port == 1 &&
      vid == 0x0F0D && pid == 0x0162 && desc_len == 160 &&
      (configuredOutputMode == OUTPUT_AUTO || configuredOutputMode == OUTPUT_PS5);
  if (arcadeCandidate && !arcadeDev) {
    arcadeDev = dev_addr;
    arcadeInstance = instance;
    arcadeObserved = true;
  }
  // A manual PS5 selection may use the PS4 transport for this accessory
  // only. Other pads stay available as inputs during the hand-off.
  if (configuredOutputMode == OUTPUT_PS5 && outputMode == OUTPUT_PS4 &&
      !arcadeCandidate) return;
#else
  const bool arcadeCandidate = false;
#endif
  const uint8_t candidateProtocol = s5Candidate
    ? AUTH_PROTOCOL_MAYFLASH_S5
    : p5GeneralCandidate
    ? AUTH_PROTOCOL_P5GENERAL
    : ((descriptorCandidate || vidPidCandidate)
        ? AUTH_PROTOCOL_PS4
        : AUTH_PROTOCOL_NONE);

  if (authConnected) {
    traceEvent(TRACE_DEV_IGNORE, dev_addr, instance, vid, pid);
    return;
  }
  // The S5 coming back after its own unlock reset keeps its session.
  const bool s5Remount = s5Candidate && s5Phase == S5_REMOUNT &&
                         root_port == s5RemountPort;

  // A PS4 provider cannot satisfy PS5 authentication and P5General cannot
  // satisfy PS4 authentication. Reject incompatible candidates before
  // occupying the single sidecar slot so connection order cannot poison it.
  if (candidateProtocol == AUTH_PROTOCOL_NONE ||
      !protocolProvidesMode(candidateProtocol, outputMode) ||
      (!arcadeCandidate && ps4SignerIsFree(vid, pid))) {
    traceEvent(TRACE_DEV_IGNORE, dev_addr, instance, desc_len, lastReportCount);
    return;
  }

  authDev = dev_addr;
  authInstance = instance;
  authRootPort = root_port;
  authVid = vid;
  authPid = pid;
  authProtocol = candidateProtocol;
  authConnected = true;
#if defined(ADAPT_FEATURE_PS4_ARCADE_SIDECAR)
  updatePs4DefinitionChange();
#endif
  traceEvent(TRACE_DEV_ACCEPT, dev_addr, instance, vid, pid);
  resetAuthTransport();
  if (authProtocol == AUTH_PROTOCOL_P5GENERAL) {
    tuh_hid_receive_report(dev_addr, instance);
  } else if (authProtocol == AUTH_PROTOCOL_MAYFLASH_S5) {
    if (s5Remount) {
      s5ClearSession();
      s5DueSet = false;
      s5Phase = S5_GET_CALIBRATION;
    } else {
      s5Unlocked = false;
      s5Start();
    }
  }
}

void ps_auth_dongle_device_disconnected(uint8_t dev_addr, uint8_t instance) {
  PsAuthStateGuard guard;
#if defined(ADAPT_FEATURE_PS4_ARCADE_SIDECAR)
  if (arcadeDev == dev_addr && arcadeInstance == instance) {
    arcadeDev = 0;
    arcadeInstance = 0;
    arcadeObserved = false;
    updatePs4DefinitionChange();
  }
#endif
  traceEvent(TRACE_DEV_DISC, dev_addr, instance, authVid, authPid);
  if (dev_addr == s5ObservedDev && instance == s5ObservedInstance) {
    s5ObservedDev = 0;
    s5ObservedInstance = 0;
  }
  if (dev_addr == p5GeneralObservedDev &&
      instance == p5GeneralObservedInstance) {
    p5GeneralObserved = false;
    p5GeneralObservedDev = 0;
    p5GeneralObservedInstance = 0;
  }
  if (dev_addr != authDev || instance != authInstance) {
    return;
  }

  if (authProtocol == AUTH_PROTOCOL_P5GENERAL &&
      ps5HostSession == Ps5HostSession::Active) {
    // The console kept its USB session, but the replacement signer starts
    // with fresh signing state. Wait for a new console handshake.
    ps5HostSession = Ps5HostSession::Invalidated;
  }
  if (authProtocol == AUTH_PROTOCOL_MAYFLASH_S5 && s5Phase == S5_REMOUNT) {
    // The reset the unlock asked for: keep the session for its return.
    s5ClearSession();
  } else if (authProtocol == AUTH_PROTOCOL_MAYFLASH_S5) {
    s5ClearSession();
    s5Phase = S5_IDLE;
    s5SessionActive = false;
    s5BenchProbeActive = false;
    s5Unlocked = false;
  }
  authDev = 0;
  authInstance = 0;
  authRootPort = 0;
  authVid = 0;
  authPid = 0;
  authProtocol = AUTH_PROTOCOL_NONE;
  authConnected = false;
  resetAuthTransport();
}

bool ps_auth_dongle_is_auth_device(uint16_t vid, uint16_t pid) {
  PsAuthStateGuard guard;
  if (!authSidecarShouldClaimDevices()) {
    return false;
  }
  if (vidPidLooksLikeP5General(vid, pid)) {
    return protocolProvidesMode(AUTH_PROTOCOL_P5GENERAL, outputMode);
  }
  if (mayflash_s5::matchesVidPid(vid, pid)) {
    return authConnected && authProtocol == AUTH_PROTOCOL_MAYFLASH_S5 &&
           authVid == vid && authPid == pid;
  }
  if (vidPidLooksLikeAuthDevice(vid, pid)) {
    return protocolProvidesMode(AUTH_PROTOCOL_PS4, outputMode) &&
           !ps4SignerIsFree(vid, pid);
  }
  return false;
}

// No output-mode check: the input path keeps the dongle out of player slots
// whatever the output is.
bool ps_auth_dongle_is_ps5_provider_device(uint16_t vid, uint16_t pid) {
  return vidPidLooksLikeP5General(vid, pid);
}

bool ps_auth_dongle_is_auth_instance(uint8_t dev_addr, uint8_t instance) {
  PsAuthStateGuard guard;
#if defined(ADAPT_FEATURE_PS4_ARCADE_SIDECAR)
  // Reserve the exact interface while waiting to change USB drivers. It
  // must not take the player's slot during that first second.
  if (configuredOutputMode == OUTPUT_PS5 && outputMode == OUTPUT_PS5 &&
      arcadeDev && dev_addr == arcadeDev && instance == arcadeInstance) return true;
#endif
  return authConnected && authDev == dev_addr && authInstance == instance;
}

bool ps_auth_dongle_ps5_provider_observed() {
  PsAuthStateGuard guard;
  return p5GeneralObserved;
}

#if defined(ADAPT_FEATURE_PS4_ARCADE_SIDECAR)
bool ps_auth_dongle_arcade_observed() {
  return arcadeObserved.load(std::memory_order_relaxed);
}

bool ps_auth_dongle_arcade_session() {
  PsAuthStateGuard guard;
  return latchArcadeDefinition();
}

bool ps_auth_dongle_arcade_definition_changed() {
  return ps4DefinitionChanged.load(std::memory_order_relaxed);
}

void ps_auth_dongle_arcade_host_detached() {
  PsAuthStateGuard guard;
  ps4Definition = Ps4Definition::Unread;
  ps4ArcadeReported = false;
  ps4DefinitionChanged = false;
}
#endif

bool ps_auth_dongle_ps5_signer_connected() {
  PsAuthStateGuard guard;
  return (authConnected && (authProtocol == AUTH_PROTOCOL_P5GENERAL ||
                            authProtocol == AUTH_PROTOCOL_MAYFLASH_S5)) ||
         s5Phase == S5_REMOUNT;
}

bool ps_auth_dongle_take_ps5_usb_reconnect() {
  PsAuthStateGuard guard;
  if (s5TakePairingUsbReconnect()) {
    return true;
  }
  if (ps5HostSession != Ps5HostSession::Invalidated || !authConnected ||
      authProtocol != AUTH_PROTOCOL_P5GENERAL) {
    return false;
  }
  ps5HostSession = Ps5HostSession::Reconnecting;
  return true;
}

void ps_auth_dongle_ps5_usb_host_mounted() {
  PsAuthStateGuard guard;
  if (ps5HostSession == Ps5HostSession::Invalidated ||
      ps5HostSession == Ps5HostSession::Reconnecting) {
    resetAuthTransport();
  }
  ps5HostSession = Ps5HostSession::New;
}

bool ps_auth_dongle_has_provider_for_mode(outputMode_t mode) {
  PsAuthStateGuard guard;
  if (!authConnected) {
    return false;
  }
  return protocolProvidesMode(authProtocol, mode);
}

void ps_auth_dongle_task() {
  PsAuthStateGuard guard;
  if ((usePs5Identity || s5BenchProbeActive) &&
      (authProtocol == AUTH_PROTOCOL_MAYFLASH_S5 || s5Phase == S5_REMOUNT ||
       s5Phase == S5_RESET_WAIT)) {
    s5Task();
    return;
  }
  recoverStaleAuthBusyIfNeeded();
  recoverStaleP5HashIfNeeded();
  recoverStaleP5FeatureIfNeeded();
  if (authBusy || !authConnected) {
    return;
  }
  if (usePs5Identity && authProtocol == AUTH_PROTOCOL_P5GENERAL) {
    if (p5HashPending && tuh_hid_send_ready(authDev, authInstance)) {
      lastDongleQueueId = 0;
      lastDongleQueueType = HID_REPORT_TYPE_OUTPUT;
      lastDongleQueueLen = kP5GeneralReportSize;
      traceEvent(TRACE_QUEUE, 0, HID_REPORT_TYPE_OUTPUT,
                 kP5GeneralReportSize, authState);
      memcpy(authScratch.ps5.hashInFlight, authScratch.ps5.hashPending,
             kP5GeneralReportSize);
      queue_set_output_report(authDev, authInstance, true, 0,
                              authScratch.ps5.hashPending, kP5GeneralReportSize);
      setAuthBusy(true);
      p5HashPending = false;
      p5HashInFlight = true;
      p5LastDongleQueueUs = micros();
    }

    switch ((DongleAuthState)authState) {
      case AUTH_P5G_SEND_F0:
        lastDongleQueueId = 0xF0;
        lastDongleQueueType = HID_REPORT_TYPE_FEATURE;
        lastDongleQueueLen = kReportF0PayloadSize;
        traceEvent(TRACE_QUEUE, 0xF0, HID_REPORT_TYPE_FEATURE,
                   kReportF0PayloadSize, authState);
        queue_set_feature_report(authDev, authInstance, false, 0xF0,
                                 authScratch.ps5.authBuffer + 1, kReportF0PayloadSize);
        setAuthBusy(true);
        authState = AUTH_P5G_SEND_F0_WAIT;
        p5FeatureWaitSinceUs = micros();
        traceState(authState);
        break;
      case AUTH_P5G_RECV_F1:
        if (p5F1Count != 0) {
          lastDongleQueueId = 0xF1;
          lastDongleQueueType = HID_REPORT_TYPE_FEATURE;
          lastDongleQueueLen = kReportF1PayloadSize + 1;
          traceEvent(TRACE_QUEUE, 0xF1, HID_REPORT_TYPE_FEATURE,
                     kReportF1PayloadSize + 1, authState);
          queue_get_feature_report(authDev, authInstance, false, 0xF1,
                                   kReportF1PayloadSize + 1);
          setAuthBusy(true);
          authState = AUTH_P5G_RECV_F1_WAIT;
          p5FeatureWaitSinceUs = micros();
          p5F1Count--;
          traceState(authState);
        } else {
          authState = AUTH_IDLE;
          traceState(authState);
        }
        break;
      case AUTH_P5G_RECV_F2_DELAY:
        if ((int32_t)(micros() - p5AuthF2ReadyAtUs) >= 0) {
          authState = AUTH_P5G_RECV_F2;
          traceState(authState);
        } else {
          // Keep the signed input-report pipeline moving during the donor
          // 500 ms F2 wait so gameplay can still hit the 1 ms poll cadence.
          break;
        }
        [[fallthrough]];
      case AUTH_P5G_RECV_F2:
        lastDongleQueueId = 0xF2;
        lastDongleQueueType = HID_REPORT_TYPE_FEATURE;
        lastDongleQueueLen = kReportF2PayloadSize + 1;
        traceEvent(TRACE_QUEUE, 0xF2, HID_REPORT_TYPE_FEATURE,
                   kReportF2PayloadSize + 1, authState);
        queue_get_feature_report(authDev, authInstance, false, 0xF2,
                                 kReportF2PayloadSize + 1);
        setAuthBusy(true);
        authState = AUTH_P5G_RECV_F2_WAIT;
        p5FeatureWaitSinceUs = micros();
        traceState(authState);
        break;
      default:
        break;
    }
    return;
  }

  switch (authState) {
    case AUTH_IDLE:
      break;
    case AUTH_SENDING_RESET:
      lastDongleQueueId = 0xF3;
      lastDongleQueueType = HID_REPORT_TYPE_FEATURE;
      lastDongleQueueLen = kReportF3PayloadSize + 1;
      traceEvent(TRACE_QUEUE, 0xF3, HID_REPORT_TYPE_FEATURE,
                 kReportF3PayloadSize + 1, authState);
      queue_get_feature_report(authDev, authInstance, false, 0xF3,
                               kReportF3PayloadSize + 1);
      setAuthBusy(true);
      break;
    case AUTH_SENDING_NONCE:
      authScratch.ps4.setBuffer[0] = nonceId;
      authScratch.ps4.setBuffer[1] = noncePart;
      authScratch.ps4.setBuffer[2] = 0;
      memcpy(authScratch.ps4.setBuffer + 3,
             authScratch.ps4.nonce + (noncePart * 60),
             60);
      lastDongleQueueId = 0xF0;
      lastDongleQueueType = HID_REPORT_TYPE_FEATURE;
      lastDongleQueueLen = kReportF0PayloadSize;
      traceEvent(TRACE_QUEUE, 0xF0, HID_REPORT_TYPE_FEATURE,
                 kReportF0PayloadSize, authState);
      queue_set_feature_report(authDev, authInstance, false, 0xF0,
                               authScratch.ps4.setBuffer, kReportF0PayloadSize);
      setAuthBusy(true);
      break;
    case AUTH_WAITING_FOR_SIG:
      lastDongleQueueId = 0xF2;
      lastDongleQueueType = HID_REPORT_TYPE_FEATURE;
      lastDongleQueueLen = kReportF2PayloadSize + 1;
      traceEvent(TRACE_QUEUE, 0xF2, HID_REPORT_TYPE_FEATURE,
                 kReportF2PayloadSize + 1, authState);
      queue_get_feature_report(authDev, authInstance, false, 0xF2,
                               kReportF2PayloadSize + 1);
      setAuthBusy(true);
      break;
    case AUTH_RECEIVING_SIG:
      lastDongleQueueId = 0xF1;
      lastDongleQueueType = HID_REPORT_TYPE_FEATURE;
      lastDongleQueueLen = kReportF1PayloadSize + 1;
      traceEvent(TRACE_QUEUE, 0xF1, HID_REPORT_TYPE_FEATURE,
                 kReportF1PayloadSize + 1, authState);
      queue_get_feature_report(authDev, authInstance, false, 0xF1,
                               kReportF1PayloadSize + 1);
      setAuthBusy(true);
      break;
  }
}

uint16_t ps_auth_dongle_handle_get_report(uint8_t report_id,
                                          uint8_t* buffer,
                                          uint16_t reqlen) {
  PsAuthStateGuard guard;
  if (buffer == nullptr || reqlen == 0) {
    return 0;
  }

  getReportCount++;
  lastHostGetId = report_id;
  lastHostGetLen = reqlen;
  traceEvent(TRACE_GET_REQ, report_id, usePs5Identity ? 1 : 0,
             reqlen, authState);

  if (usePs5Identity) {
    switch (report_id) {
      case 0x03:
        // Donor P5General answers the definition report without resetting the
        // hash pipeline. Resetting here can discard the first hashed input
        // report after the dongle prepared it, leaving the PS5 at G1/S0.
        return copyReport(buffer, reqlen, kOutput03Ps5, sizeof(kOutput03Ps5));
      case 0xF1:
        if (reqlen < kReportF1PayloadSize) {
          lastError = AUTH_ERR_BAD_LENGTH;
          return 0;
        }
        memcpy(buffer, authScratch.ps5.authBuffer + 1, kReportF1PayloadSize);
        if (authState == AUTH_IDLE) {
          authState = AUTH_P5G_RECV_F1;
          traceState(authState);
        }
        return kReportF1PayloadSize;
      case 0xF2:
        if (reqlen < kReportF2PayloadSize) {
          lastError = AUTH_ERR_BAD_LENGTH;
          return 0;
        }
        memcpy(buffer, authScratch.ps5.authBuffer + 1, kReportF2PayloadSize);
        if (authState == AUTH_IDLE) {
          authState = AUTH_P5G_RECV_F1;
          traceState(authState);
        }
        return kReportF2PayloadSize;
      default:
        return 0;
    }
  }

  switch (report_id) {
    case 0x03:
#if defined(ADAPT_FEATURE_PS4_ARCADE_SIDECAR)
      // Keep the controller category stable until USB detaches. Reading
      // the definition again must not restart an in-flight exchange.
      copyReport(buffer, reqlen, kOutput03Ps4, sizeof(kOutput03Ps4));
      if (latchArcadeDefinition() && reqlen > 4) {
        buffer[4] = 7;  // PS4 arcade stick (GP2040-CE PS4ControllerType).
        ps4ArcadeReported = true;
      }
      return reqlen;
#else
      resetAuthTransport();
      return copyReport(buffer, reqlen,
                        usePs5Identity ? kOutput03Ps5 : kOutput03Ps4,
                        sizeof(kOutput03Ps4));
#endif
    case 0xF3:
      signatureReady = false;
      signaturePart = 0;
      noncePagesReceived = 0;
      return copyReport(buffer, reqlen, kOutputF3, sizeof(kOutputF3));
    case 0xF1:
      if (reqlen < kReportF1PayloadSize) {
        return 0;
      }
      memset(buffer, 0, reqlen);
      buffer[0] = nonceId;
      buffer[1] = signaturePart;
      buffer[2] = 0;
      memcpy(buffer + 3,
             authScratch.ps4.signature + (signaturePart * kPsAuthPageBytes),
             kPsAuthPageBytes);
      writePs4AuthReportCrc(0xF1, buffer, 59);
      signaturePart++;
      if (signaturePart >= kPsAuthSignaturePages) {
        signaturePart = 0;
      }
      return reqlen;
    case 0xF2:
      if (reqlen < kReportF2PayloadSize) {
        return 0;
      }
      memset(buffer, 0, reqlen);
      buffer[0] = nonceId;
      buffer[1] = signatureReady ? 0 : 16;
      writePs4AuthReportCrc(0xF2, buffer, 11);
      return reqlen;
    default:
      break;
  }

  return 0;
}

bool ps_auth_dongle_handle_set_report(uint8_t report_id,
                                      const uint8_t* buffer,
                                      uint16_t reqlen) {
  PsAuthStateGuard guard;
  lastHostSetId = report_id;
  lastHostSetLen = reqlen;
  if (usePs5Identity && s5QueueConsoleSet(report_id, buffer, reqlen)) {
    setReportCount++;
    return true;
  }
  if (report_id != 0xF0) {
    traceEvent(TRACE_SET_REQ, report_id, usePs5Identity ? 1 : 0,
               reqlen, authState);
    return false;
  }
  if (buffer == nullptr || reqlen < kReportF0PayloadSize) {
    traceEvent(TRACE_ERROR, AUTH_ERR_BAD_LENGTH, report_id, reqlen, authState);
    return true;
  }

  setReportCount++;
  traceEvent(TRACE_SET_REQ, report_id, usePs5Identity ? 1 : 0,
             reqlen, authState);

  if (usePs5Identity) {
    if (buffer == nullptr || reqlen != kReportF0PayloadSize) {
      lastError = AUTH_ERR_BAD_LENGTH;
      return true;
    }
    lastP5F0Command = buffer[0];
    lastP5F0Detail = (reqlen > 2) ? buffer[2] : 0;
    if (authState == AUTH_IDLE) {
      authScratch.ps5.authBuffer[0] = report_id;
      memcpy(authScratch.ps5.authBuffer + 1, buffer, kReportF0PayloadSize);
      authState = AUTH_P5G_SEND_F0;
      traceState(authState);
    }
    return true;
  }

  const uint32_t expectedCrc =
      static_cast<uint32_t>(buffer[59]) |
      (static_cast<uint32_t>(buffer[60]) << 8) |
      (static_cast<uint32_t>(buffer[61]) << 16) |
      (static_cast<uint32_t>(buffer[62]) << 24);
  if (ps4AuthReportCrc32(0xF0, buffer, 59) != expectedCrc) {
    lastError = AUTH_ERR_BAD_CRC;
    traceEvent(TRACE_ERROR, AUTH_ERR_BAD_CRC, report_id, reqlen, authState);
    return true;
  }

  const uint8_t incomingNonceId = buffer[0];
  const uint8_t part = buffer[1];
  if (part >= kPsAuthNoncePages) {
    return true;
  }
  if (part == 0) {
    nonceId = incomingNonceId;
    noncePagesReceived = 0;
  } else if (noncePagesReceived == 0 || incomingNonceId != nonceId) {
    lastError = AUTH_ERR_NOT_READY;
    return true;
  }

  memcpy(authScratch.ps4.nonce + (part * 60), buffer + 3, 60);
  noncePagesReceived |= static_cast<uint8_t>(1u << part);
  if (noncePagesReceived ==
      static_cast<uint8_t>((1u << kPsAuthNoncePages) - 1u)) {
    authState = AUTH_SENDING_RESET;
    noncePart = 0;
    authSetReportRetryCount = 0;
    signatureReady = false;
    traceState(authState);
  }
  return true;
}

void ps_auth_dongle_handle_get_report_response(uint8_t dev_addr,
                                               uint8_t instance,
                                               uint8_t report_id,
                                               const uint8_t* report,
                                               uint16_t len) {
  PsAuthStateGuard guard;
  if (dev_addr != authDev || instance != authInstance || report == nullptr) {
    return;
  }
  if (s5HandleGetReportResponse(report_id, report, len)) {
    lastDongleGetDoneId = report_id;
    lastDongleGetDoneLen = len;
    return;
  }

  setAuthBusy(false);
  lastDongleGetDoneId = report_id;
  lastDongleGetDoneLen = len;
  traceEvent(TRACE_GET_DONE, report_id, usePs5Identity ? 1 : 0,
             len, authState);
  if (usePs5Identity && authProtocol == AUTH_PROTOCOL_P5GENERAL) {
    switch (report_id) {
      case 0xF2:
        if (authState == AUTH_P5G_RECV_F2_WAIT && len == 0) {
          // TinyUSB reports a failed GET as len 0.
          handleP5GetReportFailure(AUTH_ERR_TRANSFER);
        } else if (authState == AUTH_P5G_RECV_F2_WAIT) {
          authSetReportRetryCount = 0;
          storePs5FeatureResponse(report_id, report, len, kReportF2PayloadSize);
          const uint8_t* payload = (report[0] == report_id && len > 1)
            ? report + 1
            : report;
          const uint16_t payloadLen = (report[0] == report_id && len > 1)
            ? (uint16_t)(len - 1)
            : len;
          lastP5F2Status0 = (payloadLen > 0) ? payload[0] : 0;
          lastP5F2Status1 = (payloadLen > 1) ? payload[1] : 0;
          lastP5F2Status2 = (payloadLen > 2) ? payload[2] : 0;
          authState = AUTH_IDLE;
          traceState(authState);
        }
        break;
      case 0xF1:
        if (authState == AUTH_P5G_RECV_F1_WAIT && len == 0) {
          handleP5GetReportFailure(AUTH_ERR_TRANSFER);
        } else if (authState == AUTH_P5G_RECV_F1_WAIT) {
          authSetReportRetryCount = 0;
          storePs5FeatureResponse(report_id, report, len, kReportF1PayloadSize);
          authState = AUTH_IDLE;
          traceState(authState);
        }
        break;
      default:
        break;
    }
    return;
  }

  switch (report_id) {
    case 0xF3:
      authState = AUTH_SENDING_NONCE;
      traceState(authState);
      break;
    case 0xF2:
      {
        const uint8_t* payload = nullptr;
        if (!parsePs4FeaturePayload(0xF2, report, len,
                                    kReportF2PayloadSize, 11, &payload)) {
#ifdef ENABLE_PS4_DONOR_ONLY_BENCH
          recordRejectedFrame(report_id, report, len, kReportF2PayloadSize);
#endif
          lastError = (len == kReportF2PayloadSize ||
                       len == kReportF2PayloadSize + 1u)
              ? AUTH_ERR_BAD_CRC
              : AUTH_ERR_BAD_LENGTH;
          traceEvent(TRACE_ERROR, lastError, report_id, len, authState);
          break;
        }
        if (payload[1] == 0) {
          signaturePart = 0;
          authState = AUTH_RECEIVING_SIG;
          traceState(authState);
        }
      }
      break;
    case 0xF1:
      {
        const uint8_t* payload = nullptr;
        if (!parsePs4FeaturePayload(0xF1, report, len,
                                    kReportF1PayloadSize, 59, &payload)) {
#ifdef ENABLE_PS4_DONOR_ONLY_BENCH
          recordRejectedFrame(report_id, report, len, kReportF1PayloadSize);
#endif
          lastError = (len == kReportF1PayloadSize ||
                       len == kReportF1PayloadSize + 1u)
              ? AUTH_ERR_BAD_CRC
              : AUTH_ERR_BAD_LENGTH;
          traceEvent(TRACE_ERROR, lastError, report_id, len, authState);
          break;
        }
        if (signaturePart >= kPsAuthSignaturePages) {
          break;
        }
        if (payload[0] != nonceId || payload[1] != signaturePart) {
          lastError = AUTH_ERR_NOT_READY;
          traceEvent(TRACE_ERROR, lastError, report_id, len, authState);
          break;
        }
        memcpy(authScratch.ps4.signature +
                   (signaturePart * kPsAuthPageBytes),
               payload + 3,
               kPsAuthPageBytes);
        signaturePart++;
        if (signaturePart >= kPsAuthSignaturePages) {
          authState = AUTH_IDLE;
          signatureReady = true;
          signaturePart = 0;
          traceState(authState);
        }
      }
      break;
    default:
      break;
  }
}

void ps_auth_dongle_handle_set_report_complete(uint8_t dev_addr,
                                               uint8_t instance,
                                               uint8_t report_id,
                                               uint16_t len) {
  PsAuthStateGuard guard;
  if (dev_addr != authDev || instance != authInstance) {
    return;
  }
  if (s5HandleSetReportComplete(report_id, len)) {
    return;
  }
  if (report_id != 0xF0) return;

  setAuthBusy(false);
  lastDongleSetDoneId = report_id;
  traceEvent(TRACE_SET_DONE, report_id, usePs5Identity ? 1 : 0,
             len, authState);
  if (len == 0) {
    if (!handlePs4NonceTransferFailure(AUTH_ERR_TRANSFER) &&
        !handleP5SetReportFailure(AUTH_ERR_TRANSFER)) {
      lastError = AUTH_ERR_TRANSFER;
    }
    return;
  }

  lastError = AUTH_ERR_NONE;
  authSetReportRetryCount = 0;
  if (usePs5Identity && authProtocol == AUTH_PROTOCOL_P5GENERAL) {
    if (report_id == 0xF0 && authState == AUTH_P5G_SEND_F0_WAIT) {
      switch (authScratch.ps5.authBuffer[1]) {
        case 0x01:
          p5F1Count = 4;
          break;
        case 0x03:
          p5F1Count = 1;
          break;
        case 0x02:
        default:
          p5F1Count = 0;
          break;
      }
      if (((authScratch.ps5.authBuffer[1] == 0x01) &&
           (authScratch.ps5.authBuffer[3] == 3)) ||
          (authScratch.ps5.authBuffer[1] == 0x02) ||
          (authScratch.ps5.authBuffer[1] == 0x03)) {
        p5AuthF2ReadyAtUs = micros() + 500000u;
        authState = AUTH_P5G_RECV_F2_DELAY;
        traceState(authState);
      } else {
        authState = AUTH_IDLE;
        traceState(authState);
      }
    }
    return;
  }

  if (authState == AUTH_SENDING_NONCE &&
      noncePart < kPsAuthNoncePages) {
    noncePart++;
  }
  if (noncePart >= kPsAuthNoncePages) {
    authState = AUTH_WAITING_FOR_SIG;
    traceState(authState);
  }
}

void ps_auth_dongle_handle_sent_report_response(uint8_t dev_addr,
                                                uint8_t instance,
                                                const uint8_t* report,
                                                uint16_t len) {
  PsAuthStateGuard guard;
  (void)report;
  (void)len;
  if (dev_addr != authDev || instance != authInstance) {
    return;
  }
  if (s5HandleSentReport()) {
    sentReportCount++;
    lastDongleSentLen = len;
    return;
  }
  setAuthBusy(false);
  sentReportCount++;
  lastDongleSentLen = len;
  traceEvent(TRACE_SENT_DONE, 0, usePs5Identity ? 1 : 0, len, authState);
}

void ps_auth_dongle_handle_input_report_received(uint8_t dev_addr,
                                                 uint8_t instance,
                                                 const uint8_t* report,
                                                 uint16_t len) {
  PsAuthStateGuard guard;
  if (dev_addr != authDev || instance != authInstance || report == nullptr) {
    return;
  }
  if (s5HandleInputReport(report, len)) {
    return;
  }
  if (authProtocol != AUTH_PROTOCOL_P5GENERAL) {
    return;
  }
  inputReportCount++;
  const uint32_t nowUs = micros();
  if (p5LastDongleInputUs != 0) {
    p5LastDongleDeltaUs = nowUs - p5LastDongleInputUs;
  }
  p5LastDongleInputUs = nowUs;
  lastDongleInputLen = len;
  traceEvent(TRACE_INPUT, 0, usePs5Identity ? 1 : 0, len, authState);
  if (!p5HashReady && len >= kP5GeneralReportSize) {
    // The dongle can return an older cached report before the response for the
    // current signing request. Never publish that stale state to the console.
    if (!p5HashInFlight || !ps5SignedReportMatchesInFlight(report)) {
      p5HashMismatchCount++;
      tuh_hid_receive_report(dev_addr, instance);
      return;
    }
    memcpy(authScratch.ps5.hashFinish, report, kP5GeneralReportSize);
    p5HashReady = true;
    p5HashInFlight = false;
    p5HashRetryNeeded = false;
    p5LastDongleQueueUs = 0;
    lastError = AUTH_ERR_NONE;
  }
  tuh_hid_receive_report(dev_addr, instance);
}

bool ps_auth_dongle_prepare_ps5_output_report(const uint8_t* report,
                                              uint16_t len,
                                              uint8_t* out,
                                              uint16_t* out_len,
                                              uint16_t out_capacity) {
  PsAuthStateGuard guard;
  p5PrepareCount++;
  if (authProtocol == AUTH_PROTOCOL_MAYFLASH_S5) {
    return s5PrepareOutputReport(report, len, out, out_len, out_capacity);
  }
  if (ps5HostSession == Ps5HostSession::Invalidated ||
      ps5HostSession == Ps5HostSession::Reconnecting) {
    return false;
  }
  if (!usePs5Identity || authProtocol != AUTH_PROTOCOL_P5GENERAL ||
      !authConnected) {
    lastError = AUTH_ERR_NOT_READY;
    traceEvent(TRACE_ERROR, lastError, 0, len, authState);
    return false;
  }
  if (report == nullptr || out == nullptr || out_len == nullptr ||
      len != kP5GeneralReportSize || out_capacity < kP5GeneralReportSize) {
    lastError = AUTH_ERR_BAD_LENGTH;
    traceEvent(TRACE_ERROR, lastError, 0, len, authState);
    return false;
  }

  lastP5RawButtons0 = report[8];
  lastP5RawButtons1 = report[9];
  lastP5RawButtons2 = report[10];

  if (p5HashReady) {
    memcpy(out, authScratch.ps5.hashFinish, kP5GeneralReportSize);
    *out_len = kP5GeneralReportSize;
    lastP5SignedButtons0 = authScratch.ps5.hashFinish[8];
    lastP5SignedButtons1 = authScratch.ps5.hashFinish[9];
    lastP5SignedButtons2 = authScratch.ps5.hashFinish[10];
    lastError = AUTH_ERR_NONE;
    return true;
  }

  // P5General returns signed reports asynchronously. Do not overwrite the
  // single in-flight correlation slot while an older report is still being
  // signed; doing so can forward a stale button state to the PS5.
  if (p5HashPending || p5HashInFlight) {
    lastError = AUTH_ERR_QUEUE_BUSY;
    p5QueueBusyCount++;
    return false;
  }

  const bool changed =
    (memcmp(authScratch.ps5.lastReport, report, kP5GeneralReportSize) != 0);

  if (changed || p5HashRetryNeeded) {
    memcpy(authScratch.ps5.lastReport, report, kP5GeneralReportSize);
    queuePs5HashReport(report);
    p5HashRetryNeeded = false;
    p5RepeatCount = ps5RepeatCountDefault();
  } else if (p5RepeatCount != 0) {
    p5RepeatCount--;
    queuePs5HashReport(report);
  }

  lastError = p5HashPending ? AUTH_ERR_QUEUE_BUSY : AUTH_ERR_NONE;
  return false;
}

void ps_auth_dongle_complete_ps5_output_report() {
  PsAuthStateGuard guard;
  if (s5CompleteOutputReport()) {
    return;
  }
  if (usePs5Identity && authProtocol == AUTH_PROTOCOL_P5GENERAL) {
    if (ps5HostSession == Ps5HostSession::New) {
      ps5HostSession = Ps5HostSession::Active;
    }
    p5HashReady = false;
    const uint32_t nowUs = micros();
    if (p5LastHostReportUs != 0) {
      p5LastHostDeltaUs = nowUs - p5LastHostReportUs;
    }
    p5LastHostReportUs = nowUs;
    p5HostSubmitCount++;
    lastError = AUTH_ERR_NONE;
  }
}

bool ps_auth_dongle_has_provider() {
  PsAuthStateGuard guard;
  return authConnected && protocolProvidesMode(authProtocol, usePs5Identity ? OUTPUT_PS5 : OUTPUT_PS4);
}

PsAuthDongleStatus ps_auth_dongle_status() {
  PsAuthStateGuard guard;
  const bool ready = (authProtocol == AUTH_PROTOCOL_P5GENERAL)
    ? authConnected
    : (authProtocol == AUTH_PROTOCOL_MAYFLASH_S5)
    ? (s5Phase == S5_READY)
    : signatureReady;
  const uint32_t nowUs = micros();
  return {
    true,
    authConnected,
    ready,
    authBusy,
    s5Unlocked,
    authRootPort,
    authDev,
    authInstance,
    authVid,
    authPid,
    lastVid,
    lastPid,
    lastDescLen,
    lastReportCount,
    lastDescriptorCandidate,
    authProtocol,
    lastError,
    authState,
    noncePart,
    signaturePart,
    getReportCount,
    setReportCount,
    sentReportCount,
    inputReportCount,
    lastHostGetId,
    lastHostSetId,
    lastHostGetLen,
    lastHostSetLen,
    lastP5F0Command,
    lastP5F0Detail,
    lastDongleQueueId,
    lastDongleQueueType,
    lastDongleQueueLen,
    lastDongleGetDoneId,
    lastDongleGetDoneLen,
    lastDongleSetDoneId,
    lastDongleSentLen,
    lastDongleInputLen,
    lastP5RawButtons0,
    lastP5RawButtons1,
    lastP5RawButtons2,
    lastP5SignedButtons0,
    lastP5SignedButtons1,
    lastP5SignedButtons2,
    lastP5F2Status0,
    lastP5F2Status1,
    lastP5F2Status2,
    (uint8_t)((authConnected ? 0x01 : 0x00) |
              (p5HashPending ? 0x02 : 0x00) |
              (p5HashReady ? 0x04 : 0x00) |
              (authBusy ? 0x08 : 0x00) |
              (p5HashInFlight ? 0x10 : 0x00) |
              (p5HashRetryNeeded ? 0x20 : 0x00)),
    p5HashMismatchCount,
    p5PrepareCount,
    p5HostSubmitCount,
    p5QueueBusyCount,
    p5HashTimeoutCount,
    p5LastHostDeltaUs,
    p5LastDongleDeltaUs,
    p5LastHostReportUs != 0 ? (uint32_t)(nowUs - p5LastHostReportUs) : 0,
    p5LastDongleInputUs != 0 ? (uint32_t)(nowUs - p5LastDongleInputUs) : 0,
    (p5HashInFlight && p5LastDongleQueueUs != 0)
      ? (uint32_t)(nowUs - p5LastDongleQueueUs)
      : 0,
#if defined(ADAPT_FEATURE_PS4_ARCADE_SIDECAR)
    ps4ArcadeReported,
#endif
#ifdef ENABLE_PS4_DONOR_ONLY_BENCH
    rejectedFrame,
#endif
  };
}

#if PS_AUTH_S5_PS5_PROVIDER
bool ps_auth_dongle_ps5_dualsense_identity() {
  PsAuthStateGuard guard;
  return usePs5Identity && s5SessionActive;
}

void ps_auth_dongle_ps5_identity_presented(bool dualsense) {
  PsAuthStateGuard guard;
  if (s5IdentityPresented != dualsense) {
    s5SignedReady = false;
    s5ReportPending = false;
    s5ReportSeen = false;
  }
  s5IdentityPresented = dualsense;
}

bool ps_auth_dongle_s5_proxy_start(uint8_t report_id, uint16_t len) {
  PsAuthStateGuard guard;
  if (s5Protocol()) {
    s5LogConsole(report_id, false);
  }
  if (!s5Protocol() || s5Phase != S5_READY || s5Proxy != S5_PROXY_IDLE ||
      len == 0) {
    return false;
  }
  getReportCount++;
  lastHostGetId = report_id;
  lastHostGetLen = len;
  s5ProxyId = report_id;
  s5ProxyLen = (len < sizeof(s5ProxyBuffer)) ? len : sizeof(s5ProxyBuffer);
  if (report_id == kS5FeatureFirmware) {
    s5FirmwareReadLen = (uint8_t)s5ProxyLen;
  }
  s5ProxyAbandoned = false;
  s5Proxy = S5_PROXY_REQUESTED;
  s5ProxyCount++;
  return true;
}

uint8_t ps_auth_dongle_s5_proxy_poll(uint8_t* buffer, uint16_t* len) {
  PsAuthStateGuard guard;
  switch (s5Proxy) {
    case S5_PROXY_DONE:
      memcpy(buffer, s5ProxyBuffer, s5ProxyReplyLen);
      // 63: the shortest read GP2040-CE PR #1893 substitutes.
      if (s5ProxyId == kS5FeatureFirmware && s5ProxyReplyLen >= 63) {
        memcpy(buffer + 1, kS5CurrentFirmware20, sizeof(kS5CurrentFirmware20));
      } else if (s5ProxyId == kS5FeaturePairing && s5ProxyReplyLen >= 16) {
        if (s5UsableHostMac(buffer + 10)) {
          s5SavePairedHostMac(buffer + 10);
          memcpy(s5LastReportedHostMac, buffer + 10, 6);
        } else {
          uint8_t cachedHostMac[6] = {};
          if (s5LoadPairedHostMac(cachedHostMac)) {
            memcpy(buffer + 10, cachedHostMac, 6);
            memcpy(s5LastReportedHostMac, cachedHostMac, 6);
          } else {
            memset(s5LastReportedHostMac, 0, 6);
          }
        }
      }
      *len = s5ProxyReplyLen;
      s5Proxy = S5_PROXY_IDLE;
      return PS_AUTH_S5_PROXY_READY;
    case S5_PROXY_STALLED:
      s5Proxy = S5_PROXY_IDLE;
      return PS_AUTH_S5_PROXY_STALLED;
    case S5_PROXY_REQUESTED:
    case S5_PROXY_IN_FLIGHT:
      if (!s5Protocol()) {
        s5Proxy = S5_PROXY_IDLE;
        return PS_AUTH_S5_PROXY_STALLED;
      }
      return PS_AUTH_S5_PROXY_PENDING;
    default:
      return PS_AUTH_S5_PROXY_STALLED;
  }
}

void ps_auth_dongle_s5_proxy_cancel() {
  PsAuthStateGuard guard;
  if (s5Proxy == S5_PROXY_IN_FLIGHT) {
    s5ProxyAbandoned = true;
  } else {
    s5Proxy = S5_PROXY_IDLE;
  }
}

uint8_t ps_auth_dongle_s5_phase() {
  return s5Phase;
}

bool ps_auth_dongle_s5_bench_probe() {
#if defined(ENABLE_S5_BENCH_DIAGNOSTICS)
  PsAuthStateGuard guard;
  if (authConnected && authProtocol == AUTH_PROTOCOL_MAYFLASH_S5) {
    s5BenchProbeActive = true;
    if (s5Phase == S5_IDLE || s5Phase == S5_FAILED) {
      s5Unlocked = false;
      s5Start();
    } else if (s5Phase == S5_READY) {
      memset(s5PendingReport, 0, sizeof(s5PendingReport));
      s5PendingReport[0] = 0x01;
      s5PendingReport[1] = 0x80;
      s5PendingReport[2] = 0x80;
      s5PendingReport[3] = 0x80;
      s5PendingReport[4] = 0x80;
      s5PendingReport[8] = 0x08;
      s5ReportPending = true;
    }
    return true;
  }
  if (authConnected || s5ObservedDev == 0) {
    return false;
  }
  s5BenchProbeActive = true;
  authDev = s5ObservedDev;
  authInstance = s5ObservedInstance;
  authRootPort = 1;
  authVid = mayflash_s5::kVid;
  authPid = mayflash_s5::kPid;
  authProtocol = AUTH_PROTOCOL_MAYFLASH_S5;
  authConnected = true;
  resetAuthTransport();
  s5Unlocked = false;
  s5Start();
  return true;
#else
  return false;
#endif
}

size_t ps_auth_dongle_s5_format_status(char* buffer, size_t size) {
  PsAuthStateGuard guard;
  uint8_t cachedMac[6] = {};
  const bool hasCachedMac = s5LoadPairedHostMac(cachedMac);
  int written = snprintf(
      buffer, size,
      "PSAUTH S5 PH=%u A=%u ID=%u UL=%lu RS=%lu F=%lu PX=%lu/%lu "
      "FW=%lu K=%lu SG=%lu ST=%lu L=%lu CACHE=%u PRC=%lu R20=%u BT=%u LOG=",
      s5Phase, s5SessionActive ? 1u : 0u, s5IdentityPresented ? 1u : 0u,
      (unsigned long)s5UnlockCount, (unsigned long)s5ResetCount,
      (unsigned long)s5FailCount, (unsigned long)s5ProxyCount,
      (unsigned long)s5ProxyStallCount, (unsigned long)s5ForwardCount,
      (unsigned long)s5KeyCount, (unsigned long)s5SignedCount,
      (unsigned long)s5SubmitCount, (unsigned long)s5LostCount,
      hasCachedMac ? 1u : 0u, (unsigned long)s5PairingReconnectCount,
      s5FirmwareReadLen, s5BluetoothSet);
  for (uint8_t i = 0; i < s5ConsoleLogCount && written > 0 &&
                      (size_t)written < size; ++i) {
    written += snprintf(buffer + written, size - written, "%c%02X",
                        (s5ConsoleLogSets >> i) & 1u ? 'S' : 'G',
                        s5ConsoleLog[i]);
  }
#if defined(ENABLE_S5_BENCH_DIAGNOSTICS)
  if ((s5DeviceFw20Len >= 46 || s5DevicePairing09Len > 0 || s5SignedCount > 0) &&
      written > 0 && (size_t)written < size) {
    char buildStr[21] = {};
    uint32_t hwInfo = 0;
    uint32_t fwVer = 0;
    uint16_t updVer = 0;
    if (s5DeviceFw20Len >= 46) {
      for (uint8_t i = 0; i < 19; ++i) {
        const uint8_t c = s5DeviceFw20[1 + i];
        buildStr[i] = (c >= 0x20 && c <= 0x7E) ? (char)c : (i == 11 ? ' ' : '.');
      }
      buildStr[19] = '\0';
      memcpy(&hwInfo, s5DeviceFw20 + 24, sizeof(hwInfo));
      memcpy(&fwVer, s5DeviceFw20 + 28, sizeof(fwVer));
      memcpy(&updVer, s5DeviceFw20 + 44, sizeof(updVer));
    }
    written += snprintf(
        buffer + written, size - written,
        "\nPSAUTH S5DEV FWLEN=%u BUILD=\"%s\" HW=0x%04lX FW=0x%08lX UPD=0x%04X PAIR09=",
        s5DeviceFw20Len, buildStr, (unsigned long)hwInfo,
        (unsigned long)fwVer, (unsigned)updVer);
    for (uint8_t i = 0; i < s5DevicePairing09Len && written > 0 &&
                        (size_t)written < size; ++i) {
      written += snprintf(buffer + written, size - written, "%02X",
                          s5DevicePairing09[i]);
    }
    if (s5SignedCount > 0 && written > 0 && (size_t)written < size) {
      written += snprintf(buffer + written, size - written, " CMAC=");
      for (uint8_t i = 0; i < 8 && written > 0 && (size_t)written < size; ++i) {
        written += snprintf(buffer + written, size - written, "%02X",
                            s5Signed[0x38 + i]);
      }
    }
    if (hasCachedMac && written > 0 && (size_t)written < size) {
      written += snprintf(
          buffer + written, size - written,
          " CACHEMAC=%02X%02X%02X%02X%02X%02X PRC=%lu",
          cachedMac[0], cachedMac[1], cachedMac[2],
          cachedMac[3], cachedMac[4], cachedMac[5],
          (unsigned long)s5PairingReconnectCount);
    }
  }
#endif
  return written > 0 ? (size_t)written : 0;
}
#else
bool ps_auth_dongle_ps5_dualsense_identity() { return false; }
void ps_auth_dongle_ps5_identity_presented(bool) {}
bool ps_auth_dongle_s5_proxy_start(uint8_t, uint16_t) { return false; }
uint8_t ps_auth_dongle_s5_proxy_poll(uint8_t*, uint16_t*) {
  return PS_AUTH_S5_PROXY_STALLED;
}
void ps_auth_dongle_s5_proxy_cancel() {}
uint8_t ps_auth_dongle_s5_phase() { return S5_IDLE; }
bool ps_auth_dongle_s5_bench_probe() { return false; }
size_t ps_auth_dongle_s5_format_status(char* buffer, size_t size) {
  return (size_t)snprintf(buffer, size, "PSAUTH S5 OFF");
}
#endif  // PS_AUTH_S5_PS5_PROVIDER

// Read without the state mutex: callers only compare successive values, and
// each counter is one aligned word, so a read never tears.
uint32_t ps_auth_dongle_console_request_count() {
  return getReportCount + setReportCount;
}

#ifdef ENABLE_USB_AUTH_SERIAL_TRACE
void ps_auth_dongle_trace_flush(Print& out) {
  PsAuthStateGuard guard;
  while (authTraceTail != authTraceHead) {
    const AuthTraceEvent ev = authTraceRing[authTraceTail];
    authTraceTail = (uint8_t)((authTraceTail + 1) % kAuthTraceRingSize);

    out.print(F("AUTHTRACE T="));
    out.print(ev.ms);
    out.print(F(" EV="));
    out.print(traceCodeName(ev.code));
    out.print(F(" A="));
    out.print((int)ev.a);
    out.print(F(" B="));
    out.print((int)ev.b);
    out.print(F(" C=0x"));
    out.print(ev.c, HEX);
    out.print(F(" D=0x"));
    out.println(ev.d, HEX);
  }
}

void ps_auth_dongle_debug_ps5_simulate(Print& out) {
  PsAuthStateGuard guard;
  ps_auth_dongle_set_output_mode(OUTPUT_PS5);

  uint8_t featureBuffer[64] = {};
  const uint16_t definitionLen =
    ps_auth_dongle_handle_get_report(0x03, featureBuffer, sizeof(kOutput03Ps5));

  uint8_t f0Payload[kReportF0PayloadSize] = {};
  f0Payload[0] = 0x03;
  const bool acceptedF0 =
    ps_auth_dongle_handle_set_report(0xF0, f0Payload, sizeof(f0Payload));

  static uint32_t simulatedSequence = 0;
  uint8_t sampleReport[kP5GeneralReportSize] = {};
  sampleReport[0] = 0x01;
  sampleReport[1] = 0x80;
  sampleReport[2] = 0x80;
  sampleReport[3] = 0x80;
  sampleReport[4] = 0x80;
  sampleReport[8] = 0x08;
  const uint32_t sequence = ++simulatedSequence;
  memcpy(sampleReport + 12, &sequence, sizeof(sequence));
  sampleReport[30] = 0x1a;
  sampleReport[31] = 0x00;
  sampleReport[32] = 0x80;
  sampleReport[36] = 0x80;

  uint8_t hashedReport[kP5GeneralReportSize] = {};
  uint16_t hashedLen = 0;
  const bool hashReady = ps_auth_dongle_prepare_ps5_output_report(
    sampleReport,
    sizeof(sampleReport),
    hashedReport,
    &hashedLen,
    sizeof(hashedReport));

  out.print(F("OK:AUTH_P5SIM DEF="));
  out.print(definitionLen);
  out.print(F(" F0="));
  out.print(acceptedF0 ? 1 : 0);
  out.print(F(" HASH_READY="));
  out.print(hashReady ? 1 : 0);
  out.print(F(" HASH_LEN="));
  out.print(hashedLen);
  out.print(F(" ST="));
  out.print((int)authState);
  out.print(F(" BUSY="));
  out.print(authBusy ? 1 : 0);
  out.print(F(" ERR="));
  out.println((int)lastError);
}
#endif

