// Mayflash MagicBoots S5 in PS5 mode, inside the sidecar's anonymous
// namespace (ps_auth_dongle_sidecar.inc). The sequence follows GP2040-CE's
// MayflashS5Dongle (src/drivers/ps5/auth/MayflashS5Dongle.cpp, from its
// PR #1727). MIT, Copyright (c) 2024 OpenStickCommunity; notice in
// third_party/licenses/GP2040-CE-LICENSE.
//
// The S5 enumerates as a DualSense (054C:0CE6). After the DES unlock it wants
// a bus reset about 880 ms later; it then re-enumerates and is read for
// 0x05, 0x20 and 0x09. From then on:
//  - the console sees the DualSense identity (output_ps5_dualsense_runtime.h);
//  - every console feature write is forwarded to the S5 as it came;
//  - every console feature read is answered live by the S5 (it stalls 0x81), with
//    0x20 replaced by a current DualSense firmware build;
//  - each input report is signed: a 48-byte key block goes out on the
//    interrupt endpoint and the S5's next input report carries the CMAC,
//    which is spliced into a DualSense-layout report.
// One host transfer is in flight at a time; the out_report queue is serial.

enum S5Phase : uint8_t {
  S5_IDLE = 0,
  S5_UNLOCK_GET = 1,
  S5_UNLOCK_SET = 2,
  S5_RESET_WAIT = 3,
  S5_REMOUNT = 4,
  S5_GET_CALIBRATION = 5,
  S5_GET_FIRMWARE = 6,
  S5_GET_PAIRING = 7,
  S5_READY = 8,
  S5_FAILED = 9,
};

enum S5Xfer : uint8_t {
  S5_XFER_NONE = 0,
  S5_XFER_SETUP = 1,
  S5_XFER_PROXY = 2,
  S5_XFER_FORWARD = 3,
  S5_XFER_KEY = 4,
};

enum S5ProxyState : uint8_t {
  S5_PROXY_IDLE = 0,
  S5_PROXY_REQUESTED = 1,
  S5_PROXY_IN_FLIGHT = 2,
  S5_PROXY_DONE = 3,
  S5_PROXY_STALLED = 4,
};

#if PS_AUTH_S5_PS5_PROVIDER
constexpr uint8_t kS5FeatureCalibration = 0x05;
constexpr uint8_t kS5FeaturePairing = 0x09;
constexpr uint8_t kS5FeatureFirmware = 0x20;
constexpr uint32_t kS5TransferTimeoutUs = 500000u;
constexpr uint32_t kS5RetrySpacingUs = 400000u;
constexpr uint32_t kS5ResetDelayUs = 882000u;
constexpr uint32_t kS5RemountTimeoutUs = 5000000u;
constexpr uint32_t kS5StreamIntervalUs = 4000u;
constexpr uint8_t kS5MaxRetries = 3;
constexpr uint8_t kS5SetQueueLen = 4;
constexpr uint16_t kS5SignedReportMinLen = 0x35;

// Battery/status bytes 53-55: charged, USB data and power.
constexpr uint8_t kS5BatteryReport[3] = {0x28, 0x18, 0x00};
// Touchpad with no finger down, and its timestamp byte.
constexpr uint8_t kS5TouchpadIdle[9] = {0x80, 0x00, 0x00, 0x00, 0x80,
                                        0x00, 0x00, 0x00, 0x00};
// A current DualSense 0x20 firmware payload. Given the S5's own older build,
// the console offers a controller update instead of carrying on. From
// GP2040-CE PR #1727; it needs updating as Sony ships newer firmware.
constexpr uint8_t kS5CurrentFirmware20[63] = {
  0x4A, 0x75, 0x6C, 0x20, 0x20, 0x34, 0x20, 0x32,  // "Jul  4 2025"
  0x30, 0x32, 0x35,
  0x31, 0x30, 0x3A, 0x31, 0x30, 0x3A, 0x33, 0x32,  // "10:10:32"
  0x03, 0x00,
  0x04, 0x00,
  0x14, 0x05, 0x00, 0x00,
  0x2A, 0x00, 0x10, 0x01,
  0xC1, 0x48, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00,
  0x30, 0x06,
  0x00,
  0x00, 0x38, 0x00, 0x01,
  0x00, 0x0A, 0x00, 0x02,
  0x00, 0x06, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00,
};

struct S5PendingSet {
  uint8_t id;
  uint8_t len;
  uint8_t data[64];
};

struct S5PersistedPairing {
  uint32_t magic;
  uint8_t hostMac[6];
  uint16_t reserved;
  uint32_t checksum;
};

constexpr uint32_t kS5PairingCacheMagic = 0x53355052u;
#if defined(ARDUINO_ARCH_RP2040) && !defined(UNIT_TEST)
__attribute__((section(".uninitialized_data"))) S5PersistedPairing s5PairingCache;
#else
S5PersistedPairing s5PairingCache = {};
#endif

bool s5UsableHostMac(const uint8_t mac[6]) {
  uint8_t anyNonZero = 0;
  uint8_t anyNotFf = 0;
  for (uint8_t i = 0; i < 6; ++i) {
    anyNonZero |= mac[i];
    anyNotFf |= static_cast<uint8_t>(mac[i] != 0xFFu);
  }
  return anyNonZero != 0 && anyNotFf != 0;
}

uint32_t s5PairingChecksum(const uint8_t mac[6]) {
  const uint32_t low = static_cast<uint32_t>(mac[0]) |
                       (static_cast<uint32_t>(mac[1]) << 8) |
                       (static_cast<uint32_t>(mac[2]) << 16) |
                       (static_cast<uint32_t>(mac[3]) << 24);
  const uint32_t high = static_cast<uint32_t>(mac[4]) |
                        (static_cast<uint32_t>(mac[5]) << 8);
  return kS5PairingCacheMagic ^ low ^ (high * 0x9E3779B1u);
}

bool s5LoadPairedHostMac(uint8_t out[6]) {
  if (s5PairingCache.magic != kS5PairingCacheMagic ||
      !s5UsableHostMac(s5PairingCache.hostMac) ||
      s5PairingCache.checksum != s5PairingChecksum(s5PairingCache.hostMac)) {
    return false;
  }
  memcpy(out, s5PairingCache.hostMac, 6);
  return true;
}

void s5SavePairedHostMac(const uint8_t mac[6]) {
  if (!s5UsableHostMac(mac)) {
    return;
  }
  s5PairingCache.magic = kS5PairingCacheMagic;
  memcpy(s5PairingCache.hostMac, mac, 6);
  s5PairingCache.reserved = 0;
  s5PairingCache.checksum = s5PairingChecksum(mac);
}

uint8_t s5Phase = S5_IDLE;
uint8_t s5Awaiting = S5_XFER_NONE;
uint8_t s5AwaitingId = 0;
uint32_t s5AwaitingSinceUs = 0;
uint8_t s5Retries = 0;
uint32_t s5DueUs = 0;
bool s5DueSet = false;
uint8_t s5RemountPort = 0;
// The DualSense session the console sees: set at READY, kept through the
// S5's own reset, cleared when the S5 really leaves or fails.
bool s5SessionActive = false;
bool s5IdentityPresented = false;
bool s5BenchProbeActive = false;
uint8_t s5ObservedDev = 0;
uint8_t s5ObservedInstance = 0;
uint8_t s5SetupBuffer[64] = {};
#if defined(ENABLE_S5_BENCH_DIAGNOSTICS)
uint8_t s5DeviceFw20[64] = {};
uint8_t s5DeviceFw20Len = 0;
uint8_t s5DevicePairing09[20] = {};
uint8_t s5DevicePairing09Len = 0;
#endif
uint8_t s5LastReportedHostMac[6] = {};
bool s5PairingReconnectArmed = false;
uint32_t s5PairingReconnectDueUs = 0;
bool s5PairingUsbReconnectPending = false;
uint32_t s5PairingReconnectCount = 0;

uint8_t s5Proxy = S5_PROXY_IDLE;
bool s5ProxyAbandoned = false;
uint8_t s5ProxyId = 0;
uint16_t s5ProxyLen = 0;
uint16_t s5ProxyReplyLen = 0;
uint8_t s5ProxyBuffer[64] = {};

S5PendingSet s5SetQueue[kS5SetQueueLen] = {};
uint8_t s5SetHead = 0;
uint8_t s5SetCount = 0;

bool s5ReportPending = false;
bool s5ReportSeen = false;
uint8_t s5LastReport[12] = {};
uint8_t s5PendingReport[12] = {};
uint32_t s5LastSubmitUs = 0;
uint8_t s5KeyBlock[48] = {};
uint8_t s5Signed[64] = {};
bool s5SignedReady = false;

uint32_t s5UnlockCount = 0;
uint32_t s5ResetCount = 0;
uint32_t s5FailCount = 0;
uint32_t s5ProxyCount = 0;
uint32_t s5ProxyStallCount = 0;
uint32_t s5ForwardCount = 0;
uint32_t s5KeyCount = 0;
uint32_t s5SignedCount = 0;
uint32_t s5SubmitCount = 0;
uint32_t s5LostCount = 0;
// The length of the console's last 0x20 read, and the first byte of its last
// 0x08 write (1 Bluetooth on, 2 off).
uint8_t s5FirmwareReadLen = 0;
uint8_t s5BluetoothSet = 0;
// The console's last feature requests, oldest first: report ID, and a set
// bit in s5ConsoleLogSets for a write.
constexpr uint8_t kS5ConsoleLogLen = 24;
uint8_t s5ConsoleLog[kS5ConsoleLogLen] = {};
uint32_t s5ConsoleLogSets = 0;
uint8_t s5ConsoleLogCount = 0;

void s5LogConsole(uint8_t reportId, bool write) {
  if (s5ConsoleLogCount == kS5ConsoleLogLen) {
    memmove(s5ConsoleLog, s5ConsoleLog + 1, kS5ConsoleLogLen - 1);
    s5ConsoleLogSets >>= 1;
    s5ConsoleLogCount--;
  }
  s5ConsoleLog[s5ConsoleLogCount] = reportId;
  if (write) {
    s5ConsoleLogSets |= 1u << s5ConsoleLogCount;
  } else {
    s5ConsoleLogSets &= ~(1u << s5ConsoleLogCount);
  }
  s5ConsoleLogCount++;
}

bool s5Protocol() {
  return authConnected && authProtocol == AUTH_PROTOCOL_MAYFLASH_S5;
}

// Leaves s5DueSet alone: the remount deadline must survive the disconnect.
void s5ClearSession() {
  s5Awaiting = S5_XFER_NONE;
  s5Retries = 0;
  if (s5Proxy != S5_PROXY_IDLE) {
    // A held console read is stalled by the device side when it polls.
    s5Proxy = S5_PROXY_STALLED;
  }
  s5ProxyAbandoned = false;
  s5SetHead = 0;
  s5SetCount = 0;
  s5ReportPending = false;
  s5ReportSeen = false;
  s5SignedReady = false;
  s5PairingReconnectArmed = false;
  s5PairingUsbReconnectPending = false;
}

void s5Start() {
  s5ClearSession();
  s5DueSet = false;
  s5Phase = S5_UNLOCK_GET;
  s5SessionActive = false;
}

void s5SetDue(uint32_t delayUs) {
  s5DueUs = micros() + delayUs;
  s5DueSet = true;
}

bool s5Due() {
  return !s5DueSet || (int32_t)(micros() - s5DueUs) >= 0;
}

// Not an S5 (a real DualSense on port 1 fails the unlock): let it go.
void s5Fail() {
  s5ClearSession();
  s5Phase = S5_FAILED;
  s5SessionActive = false;
  s5FailCount++;
  if (authProtocol == AUTH_PROTOCOL_MAYFLASH_S5) {
    authConnected = false;
    authProtocol = AUTH_PROTOCOL_NONE;
    p5GeneralObserved = false;
  }
}

void s5Await(uint8_t kind, uint8_t reportId) {
  s5Awaiting = kind;
  s5AwaitingId = reportId;
  s5AwaitingSinceUs = micros();
}

// A setup, proxied or forwarded transfer failed (len 0) or never completed.
void s5TransferLost() {
  const uint8_t kind = s5Awaiting;
  s5Awaiting = S5_XFER_NONE;
  s5LostCount++;
  if (kind == S5_XFER_PROXY) {
    s5Proxy = s5ProxyAbandoned ? S5_PROXY_IDLE : S5_PROXY_STALLED;
    s5ProxyAbandoned = false;
    s5ProxyStallCount++;
    return;
  }
  if (kind != S5_XFER_SETUP) {
    return;
  }
  if (++s5Retries < kS5MaxRetries) {
    if (s5Phase == S5_UNLOCK_SET) {
      s5Phase = S5_UNLOCK_GET;  // restart the handshake
    }
    s5SetDue(kS5RetrySpacingUs);
    return;
  }
  s5Retries = 0;
  switch (s5Phase) {
    case S5_UNLOCK_GET:
    case S5_UNLOCK_SET:
      // A real DualSense stalls or ignores the vendor reports.
      s5Fail();
      break;
    case S5_GET_CALIBRATION:
      s5Phase = S5_GET_FIRMWARE;
      break;
    case S5_GET_FIRMWARE:
      s5Phase = S5_GET_PAIRING;
      break;
    case S5_GET_PAIRING:
      s5Phase = S5_READY;
      break;
    default:
      break;
  }
}

void s5BuildKeyBlock() {
  memset(s5KeyBlock, 0, sizeof(s5KeyBlock));
  s5KeyBlock[0] = 0x02;  // host to adapter
  s5KeyBlock[1] = 0x04;  // key data
  s5KeyBlock[3] = 0x18;  // 24 bytes follow
  memcpy(s5KeyBlock + 4, s5PendingReport, sizeof(s5PendingReport));
  memcpy(s5KeyBlock + 16, kS5BatteryReport, sizeof(kS5BatteryReport));
  memcpy(s5KeyBlock + 19, kS5TouchpadIdle, sizeof(kS5TouchpadIdle));
}

// The DualSense-layout report the console checks against the S5's CMAC.
void s5SpliceSignedReport(const uint8_t* report) {
  uint8_t* out = s5Signed;
  memset(out, 0, sizeof(s5Signed));
  memcpy(out + 0x00, report + 0x0D, 16);  // key data echo + 4-byte counter
  memcpy(out + 0x1C, report + 0x25, 5);   // sensor timestamp, temperature
  memcpy(out + 0x21, kS5TouchpadIdle, 8); // touchpad, as in the key block
  memcpy(out + 0x2A, report + 0x2A, 2);   // trigger status
  memcpy(out + 0x31, report + 0x31, 4);   // device timestamp
  memcpy(out + 0x35, kS5BatteryReport, sizeof(kS5BatteryReport));
  memcpy(out + 0x38, report + 0x1D, 8);   // AES-CMAC
}

void s5Task() {
  if (s5Phase == S5_IDLE || s5Phase == S5_FAILED) {
    return;
  }
  const uint32_t nowUs = micros();

  if (s5Phase == S5_RESET_WAIT) {
    if (s5Due() &&
        usb_host_service_force_hub_port_bus_reset(authRootPort)) {
      s5ResetCount++;
      s5RemountPort = authRootPort;
      s5Phase = S5_REMOUNT;
      s5SetDue(kS5RemountTimeoutUs);
    }
    return;
  }
  if (s5Phase == S5_REMOUNT) {
    if (s5Due()) {
      s5DueSet = false;
      // The S5 never left: carry on with it as it is.
      if (s5Protocol()) {
        s5Phase = S5_GET_CALIBRATION;
      } else {
        s5Fail();
      }
    }
    return;
  }
  if (!s5Protocol()) {
    return;
  }

  if (s5Awaiting != S5_XFER_NONE) {
    if ((uint32_t)(nowUs - s5AwaitingSinceUs) >= kS5TransferTimeoutUs) {
      s5TransferLost();
      do_reset_out_report_queue();
    }
    return;
  }
  if (s5Phase != S5_READY && !s5Due()) {
    return;  // retry spacing
  }

  switch (s5Phase) {
    case S5_UNLOCK_GET:
      lastDongleQueueId = mayflash_s5::kGetUnlockChallenge;
      lastDongleQueueType = HID_REPORT_TYPE_INPUT;
      lastDongleQueueLen = 64;
      do_queue_get_report(mayflash_s5::kGetUnlockChallenge, authDev,
                          authInstance, false, HID_REPORT_TYPE_INPUT, 64);
      s5Await(S5_XFER_SETUP, mayflash_s5::kGetUnlockChallenge);
      break;
    case S5_UNLOCK_SET:
      lastDongleQueueId = mayflash_s5::kSetUnlockResponse;
      lastDongleQueueType = HID_REPORT_TYPE_OUTPUT;
      lastDongleQueueLen = 48;
      // The queue puts the report ID back in front: 48 bytes on the wire.
      queue_set_output_report(authDev, authInstance, false,
                              mayflash_s5::kSetUnlockResponse,
                              s5SetupBuffer + 1, 47);
      s5Await(S5_XFER_SETUP, mayflash_s5::kSetUnlockResponse);
      break;
    case S5_GET_CALIBRATION:
      queue_get_feature_report(authDev, authInstance, false,
                               kS5FeatureCalibration, 41);
      s5Await(S5_XFER_SETUP, kS5FeatureCalibration);
      break;
    case S5_GET_FIRMWARE:
      queue_get_feature_report(authDev, authInstance, false,
                               kS5FeatureFirmware, 64);
      s5Await(S5_XFER_SETUP, kS5FeatureFirmware);
      break;
    case S5_GET_PAIRING:
      queue_get_feature_report(authDev, authInstance, false,
                               kS5FeaturePairing, 16);
      s5Await(S5_XFER_SETUP, kS5FeaturePairing);
      break;
    case S5_READY:
      // Console writes first, in the order the console made them, so a read
      // that follows a write (0x81 after 0x80) sees it; then a held read,
      // then signing.
      if (s5SetCount > 0) {
        const S5PendingSet& set = s5SetQueue[s5SetHead];
        queue_set_feature_report(authDev, authInstance, false, set.id,
                                 set.data, set.len);
        s5SetHead = (uint8_t)((s5SetHead + 1) % kS5SetQueueLen);
        s5SetCount--;
        s5ForwardCount++;
        s5Await(S5_XFER_FORWARD, set.id);
      } else if (s5Proxy == S5_PROXY_REQUESTED) {
        queue_get_feature_report(authDev, authInstance, false, s5ProxyId,
                                 (uint8_t)s5ProxyLen);
        s5Proxy = S5_PROXY_IN_FLIGHT;
        s5Await(S5_XFER_PROXY, s5ProxyId);
      } else if (s5ReportPending && s5Proxy == S5_PROXY_IDLE &&
                 tuh_hid_send_ready(authDev, authInstance)) {
        s5BuildKeyBlock();
        queue_set_output_report(authDev, authInstance, true, 0, s5KeyBlock,
                                sizeof(s5KeyBlock));
        s5ReportPending = false;
        s5KeyCount++;
        s5Await(S5_XFER_KEY, 0);
      } else if (s5PairingReconnectArmed && s5Proxy == S5_PROXY_IDLE &&
                 (int32_t)(nowUs - s5PairingReconnectDueUs) >= 0) {
        s5PairingReconnectArmed = false;
        s5PairingUsbReconnectPending = true;
        s5PairingReconnectCount++;
      }
      break;
    default:
      break;
  }
}

bool s5HandleGetReportResponse(uint8_t reportId, const uint8_t* report,
                               uint16_t len) {
  if (authProtocol != AUTH_PROTOCOL_MAYFLASH_S5) {
    return false;
  }
  if (s5Awaiting == S5_XFER_NONE || reportId != s5AwaitingId) {
    return true;  // late or unexpected
  }
  if (len == 0) {
    s5TransferLost();
    return true;
  }
  const uint8_t kind = s5Awaiting;
  s5Awaiting = S5_XFER_NONE;

  if (kind == S5_XFER_PROXY) {
    if (s5ProxyAbandoned) {
      s5Proxy = S5_PROXY_IDLE;
      s5ProxyAbandoned = false;
      return true;
    }
    s5ProxyReplyLen = (len < sizeof(s5ProxyBuffer)) ? len : sizeof(s5ProxyBuffer);
    memcpy(s5ProxyBuffer, report, s5ProxyReplyLen);
    s5Proxy = S5_PROXY_DONE;
    return true;
  }

  s5Retries = 0;
  s5DueSet = false;
  switch (s5Phase) {
    case S5_UNLOCK_GET: {
      bool isS5 = len == 64 && report[7] == 0x08 && report[12] == 0x10;
      for (uint8_t i = 1; isS5 && i <= 6; ++i) {
        isS5 = report[i] == 0x00;
      }
      uint8_t nonce[16] = {};
      uint8_t encrypted[16] = {};
      if (!isS5 || !mayflash_s5::parseUnlockChallenge(report, len, nonce)) {
        s5Fail();
        return true;
      }
      mayflash_s5::encryptUnlockNonce(nonce, encrypted);
      mayflash_s5::buildUnlockResponse(encrypted, s5SetupBuffer);
      s5Phase = S5_UNLOCK_SET;
      break;
    }
    case S5_GET_CALIBRATION:
      s5Phase = S5_GET_FIRMWARE;
      break;
    case S5_GET_FIRMWARE:
#if defined(ENABLE_S5_BENCH_DIAGNOSTICS)
      s5DeviceFw20Len =
          (uint8_t)((len < sizeof(s5DeviceFw20)) ? len : sizeof(s5DeviceFw20));
      memcpy(s5DeviceFw20, report, s5DeviceFw20Len);
#endif
      s5Phase = S5_GET_PAIRING;
      break;
    case S5_GET_PAIRING:
#if defined(ENABLE_S5_BENCH_DIAGNOSTICS)
      s5DevicePairing09Len =
          (uint8_t)((len < sizeof(s5DevicePairing09)) ? len : sizeof(s5DevicePairing09));
      memcpy(s5DevicePairing09, report, s5DevicePairing09Len);
#endif
      if (len >= 16 && s5UsableHostMac(report + 10)) {
        s5SavePairedHostMac(report + 10);
      }
      s5Phase = S5_READY;
      break;
    default:
      break;
  }
  if (s5Phase == S5_READY) {
    s5SessionActive = true;
    if (s5BenchProbeActive && !usePs5Identity) {
      memset(s5PendingReport, 0, sizeof(s5PendingReport));
      s5PendingReport[0] = 0x01;
      s5PendingReport[1] = 0x80;
      s5PendingReport[2] = 0x80;
      s5PendingReport[3] = 0x80;
      s5PendingReport[4] = 0x80;
      s5PendingReport[8] = 0x08;
      s5ReportPending = true;
    }
    tuh_hid_receive_report(authDev, authInstance);
  }
  return true;
}

bool s5HandleSetReportComplete(uint8_t reportId, uint16_t len) {
  if (authProtocol != AUTH_PROTOCOL_MAYFLASH_S5) {
    return false;
  }
  if (s5Awaiting == S5_XFER_NONE || reportId != s5AwaitingId) {
    return true;
  }
  lastDongleSetDoneId = reportId;
  if (len == 0) {
    s5TransferLost();
    return true;
  }
  const uint8_t kind = s5Awaiting;
  s5Awaiting = S5_XFER_NONE;
  if (kind == S5_XFER_SETUP && s5Phase == S5_UNLOCK_SET) {
    s5Retries = 0;
    s5UnlockCount++;
    s5Unlocked = true;
    s5Phase = S5_RESET_WAIT;
    s5SetDue(kS5ResetDelayUs);
  }
  return true;
}

bool s5HandleSentReport() {
  if (authProtocol != AUTH_PROTOCOL_MAYFLASH_S5) {
    return false;
  }
  if (s5Awaiting == S5_XFER_KEY) {
    s5Awaiting = S5_XFER_NONE;
  }
  return true;
}

bool s5HandleInputReport(const uint8_t* report, uint16_t len) {
  if (authProtocol != AUTH_PROTOCOL_MAYFLASH_S5) {
    return false;
  }
  inputReportCount++;
  lastDongleInputLen = len;
  p5LastDongleInputUs = micros();
  if (s5Phase == S5_READY && len >= kS5SignedReportMinLen) {
    s5SpliceSignedReport(report);  // the newest signature wins
    s5SignedReady = true;
    s5SignedCount++;
  }
  tuh_hid_receive_report(authDev, authInstance);
  return true;
}

// Console feature write, report ID stripped by TinyUSB.
bool s5QueueConsoleSet(uint8_t reportId, const uint8_t* buffer,
                       uint16_t len) {
  if (!s5Protocol() || s5Phase != S5_READY) {
    return false;
  }
  s5LogConsole(reportId, true);
  // Only the writes pairing and signing use: Bluetooth on/off, pairing data,
  // the test command and the challenge. A controller update the console sends
  // must not reach the S5.
  if (reportId != 0x08 && reportId != 0x0A && reportId != 0x80 &&
      reportId != 0xF0) {
    return true;
  }
  if (buffer == nullptr || len + 1u > sizeof(S5PendingSet::data) ||
      s5SetCount == kS5SetQueueLen) {
    return true;
  }
  if (reportId == 0x08 && len > 0) {
    s5BluetoothSet = buffer[0];
  }
  // DualSense 0x0A carries the PS5's 6-byte Bluetooth MAC + 16-byte link key
  // (+ optional 4-byte CRC). Re-unlocking a warm-powered S5 wipes its in-RAM
  // 0x09 host MAC to 00:00:00:00:00:00, which makes the PS5 send 0x0A + 0x08
  // and wait instead of issuing 0xF0. Cache the console's MAC and schedule one
  // USB re-enumeration whenever 0x0A assigns a host MAC we did not report in 0x09.
  if (reportId == 0x0A && (len == 22 || len == 26) && s5UsableHostMac(buffer)) {
    s5SavePairedHostMac(buffer);
    if (memcmp(s5LastReportedHostMac, buffer, 6) != 0) {
      memcpy(s5LastReportedHostMac, buffer, 6);
      s5PairingReconnectArmed = true;
      s5PairingReconnectDueUs = micros() + 500000u;
    }
  }
  S5PendingSet& set =
      s5SetQueue[(uint8_t)((s5SetHead + s5SetCount) % kS5SetQueueLen)];
  set.id = reportId;
  set.len = (uint8_t)len;
  memcpy(set.data, buffer, len);
  s5SetCount++;
  return true;
}

bool s5PrepareOutputReport(const uint8_t* report, uint16_t len, uint8_t* out,
                           uint16_t* outLen, uint16_t outCapacity) {
  if (!usePs5Identity || !s5Protocol() || s5Phase != S5_READY ||
      !s5IdentityPresented) {
    return false;
  }
  if (report == nullptr || out == nullptr || outLen == nullptr ||
      len < sizeof(s5PendingReport) || outCapacity < sizeof(s5Signed)) {
    return false;
  }
  lastP5RawButtons0 = report[8];
  lastP5RawButtons1 = report[9];
  lastP5RawButtons2 = report[10];
  const uint32_t nowUs = micros();
  const bool changed =
      !s5ReportSeen ||
      memcmp(s5LastReport, report, sizeof(s5LastReport)) != 0;
  if (changed || (uint32_t)(nowUs - s5LastSubmitUs) >= kS5StreamIntervalUs) {
    memcpy(s5LastReport, report, sizeof(s5LastReport));
    memcpy(s5PendingReport, report, sizeof(s5PendingReport));
    s5ReportSeen = true;
    s5ReportPending = true;
    s5LastSubmitUs = nowUs;
  }
  if (!s5SignedReady) {
    return false;
  }
  memcpy(out, s5Signed, sizeof(s5Signed));
  *outLen = sizeof(s5Signed);
  lastP5SignedButtons0 = s5Signed[8];
  lastP5SignedButtons1 = s5Signed[9];
  lastP5SignedButtons2 = s5Signed[10];
  return true;
}

bool s5CompleteOutputReport() {
  if (authProtocol != AUTH_PROTOCOL_MAYFLASH_S5) {
    return false;
  }
  s5SignedReady = false;
  s5SubmitCount++;
  p5HostSubmitCount++;
  const uint32_t nowUs = micros();
  if (p5LastHostReportUs != 0) {
    p5LastHostDeltaUs = nowUs - p5LastHostReportUs;
  }
  p5LastHostReportUs = nowUs;
  if (ps5HostSession == Ps5HostSession::New) {
    ps5HostSession = Ps5HostSession::Active;
  }
  return true;
}

bool s5TakePairingUsbReconnect() {
  if (!s5Protocol() || !s5PairingUsbReconnectPending) {
    return false;
  }
  s5PairingUsbReconnectPending = false;
  return true;
}

#else  // PS_AUTH_S5_PS5_PROVIDER

uint8_t s5Phase = S5_IDLE;
bool s5DueSet = false;
uint8_t s5RemountPort = 0;
bool s5SessionActive = false;
bool s5BenchProbeActive = false;
uint8_t s5ObservedDev = 0;
uint8_t s5ObservedInstance = 0;
void s5ClearSession() {}
void s5Start() {}
void s5Task() {}
bool s5HandleGetReportResponse(uint8_t, const uint8_t*, uint16_t) { return false; }
bool s5HandleSetReportComplete(uint8_t, uint16_t) { return false; }
bool s5HandleSentReport() { return false; }
bool s5HandleInputReport(const uint8_t*, uint16_t) { return false; }
bool s5QueueConsoleSet(uint8_t, const uint8_t*, uint16_t) { return false; }
bool s5PrepareOutputReport(const uint8_t*, uint16_t, uint8_t*, uint16_t*,
                           uint16_t) {
  return false;
}
bool s5CompleteOutputReport() { return false; }
bool s5TakePairingUsbReconnect() { return false; }

#endif  // PS_AUTH_S5_PS5_PROVIDER
