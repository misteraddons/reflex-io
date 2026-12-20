#include "reflex_bt_hci_esp32.h"

#include <stdint.h>
#include <string.h>

#include "esp_log.h"
#include "esp_mac.h"
#include "freertos/FreeRTOS.h"
#include "freertos/portmacro.h"
#include "freertos/task.h"
#include "adapt/reflex_bt_output.h"
#include "adapt/reflex_bt_sony_association.h"

extern "C" {
#include "adapter/adapter.h"
#include "adapter/config.h"
#include "adapter/wireless/wireless.h"
#include "bluetooth/hci.h"
#include "bluetooth/hidp/hidp.h"
#include "bluetooth/hidp/ps.h"
#include "bluetooth/hidp/sw2.h"
#include "bluetooth/hidp/wii.h"
#include "adapter/wireless/wii_ir.h"
#include "bluetooth/host.h"
#include "system/fs.h"
}

#include "esp32_spi_sony_touch.h"
#ifdef ADAPT_WII_MOTIONPLUS_TEST
#include "adapt/reflex_bt_wii_motionplus.h"
#endif
#ifdef ADAPT_WII_TILT_TEST
#include "adapt/reflex_bt_wii_tilt.h"
#endif

namespace {

constexpr const char* kTag = "adapt_blueretro";
constexpr uint8_t kMaxPlayers = ESP32_SPI_BRIDGE_MAX_PLAYERS;
static_assert(BT_MAX_DEV <= 32,
              "pairing baseline mask must cover every BlueRetro device");
constexpr uint8_t kHidConfig = 0x3Fu;
constexpr uint8_t kAnalogTriggerConfig = 1u << 5;
constexpr uint32_t kDs3PairingWindowMs = 120000;
constexpr uint32_t kDs3InputStaleTimeoutMs = 3000;
constexpr uint32_t kPadDisconnectRequestMs = 120;
constexpr uint32_t kPadDisconnectReplayMs = 150;
constexpr uint16_t kNoInputHandle = UINT16_MAX;
constexpr uint32_t kOutputTransitionTimeoutMs = 2500;
constexpr uint32_t kReconnectTimeoutMs = 15000;
constexpr uint8_t kPersistenceOwnerMaxAttempts = 3;
constexpr uint32_t kPersistenceOwnerRetryBaseMs = 100;
constexpr uint32_t kPersistenceReplayHoldoffMs = 150;
constexpr uint32_t kPersistenceSuccessReplayWindowMs = 5000;
constexpr uint8_t kPersistencePendingWireCopies = 2;

constexpr uint32_t kInputA = 1UL << 0;
constexpr uint32_t kInputB = 1UL << 1;
constexpr uint32_t kInputX = 1UL << 2;
constexpr uint32_t kInputY = 1UL << 3;
constexpr uint32_t kInputL1 = 1UL << 4;
constexpr uint32_t kInputR1 = 1UL << 5;
constexpr uint32_t kInputL2 = 1UL << 6;
constexpr uint32_t kInputR2 = 1UL << 7;
constexpr uint32_t kInputL3 = 1UL << 8;
constexpr uint32_t kInputR3 = 1UL << 9;
constexpr uint32_t kInputStart = 1UL << 10;
constexpr uint32_t kInputSelect = 1UL << 11;
constexpr uint32_t kInputHome = 1UL << 12;
constexpr uint32_t kInputCapture = 1UL << 13;
constexpr uint32_t kInputExtra1 = 1UL << 15;
constexpr uint32_t kInputExtra2 = 1UL << 16;
constexpr uint32_t kInputExtra3 = 1UL << 17;
constexpr uint32_t kInputPadUp = 1UL << 28;
constexpr uint32_t kInputPadDown = 1UL << 29;
constexpr uint32_t kInputPadLeft = 1UL << 30;
constexpr uint32_t kInputPadRight = 1UL << 31;

portMUX_TYPE stateMux = portMUX_INITIALIZER_UNLOCKED;

// Report cadence is independent of user activity. Retain a held control for
// devices that only send changes. Compare Wii sensors with the last meaningful
// position so a slow movement can cross the threshold over several frames.
struct PadIdleTimer {
  enum Axes : uint8_t { kNoSticks, kLeftStick, kBothSticks, kWiiAccessory };
  uint32_t lastActivityMs, lastIrMs;
  uint16_t irX, irY, otherIrX, otherIrY;
  int16_t accessory[4];
  uint8_t accel[3];
  bool haveAccel, haveIr, irSingle, haveOtherIr, held, started;

  static bool moved(int a, int b, int threshold) {
    return a - b >= threshold || b - a >= threshold;
  }

  void observe(uint32_t now, const Esp32SpiBridgePadPacket& pad,
               Axes axes, const uint8_t* acceleration,
               const wii_ir_pointer& pointer, const wii_ir_tracker& tracker,
               bool gyroMotion) {
    const bool sony = pad.controller_type == ESP32_SPI_CONTROLLER_DUALSHOCK4 ||
                      pad.controller_type == ESP32_SPI_CONTROLLER_DUALSENSE;
    const bool touched = sony &&
        (!(pad.touch[0].data[0] & 0x80) || !(pad.touch[1].data[0] & 0x80));
    // Only physical sticks can be held. Wii tests also map tilt, gyro,
    // pointer and range flags onto these axes, even at rest.
    const bool active = pad.digital_buttons || touched ||
        pad.analog_l2 >= 24 || pad.analog_r2 >= 24 ||
        ((axes == kLeftStick || axes == kBothSticks) &&
         (moved(pad.lx, 0, 6144) || moved(pad.ly, 0, 6144))) ||
        (axes == kBothSticks && (moved(pad.rx, 0, 6144) || moved(pad.ry, 0, 6144)));
    bool motion = gyroMotion;
    if (axes == kWiiAccessory) {
      // Instrument positions and the Balance Board load can rest off center.
      const int16_t values[] = {pad.lx, pad.ly, pad.rx, pad.ry};
      for (unsigned i = 0; i < 4; ++i) {
        if (moved(values[i], accessory[i], 6144)) {
          accessory[i] = values[i];
          motion = true;
        }
      }
    }
    if (acceleration &&
        (!haveAccel || moved(acceleration[0], accel[0], 6) ||
         moved(acceleration[1], accel[1], 6) || moved(acceleration[2], accel[2], 6))) {
      for (unsigned i = 0; i < 3; ++i) accel[i] = acceleration[i];
      haveAccel = true;
      motion = true;
    }
    // A single dot without known bar geometry is an endpoint, not a center.
    // Never time activity from switching reference frames or the tracker's
    // synthetic correction steps. One-dot sweeps still work in dim light.
    if (tracker.correcting) haveIr = false;
    if (pointer.active && !tracker.correcting) {
      const bool single = tracker.partial && !tracker.dx && !tracker.dy;
      // Match the tracker's geometry lifetime. Large jumps between unpaired
      // dots can be alternating ends of the bar.
      const bool sameTarget = haveIr && now - lastIrMs <= 1200u && irSingle == single &&
          !(single && (moved(pointer.x_norm, irX, 1024) || moved(pointer.y_norm, irY, 1024)));
      // Closer emitters can alternate below the large-jump threshold. Keep
      // both anchors fixed through jitter until a sweep leaves both.
      const bool otherEnd = single && haveOtherIr &&
          !moved(pointer.x_norm, otherIrX, 64) && !moved(pointer.y_norm, otherIrY, 64);
      if (!sameTarget || (!otherEnd &&
          (moved(pointer.x_norm, irX, 64) || moved(pointer.y_norm, irY, 64)))) {
        haveOtherIr = single && sameTarget;
        otherIrX = irX;
        otherIrY = irY;
        irX = pointer.x_norm;
        irY = pointer.y_norm;
        motion |= sameTarget;
      }
      lastIrMs = now;
      irSingle = single;
      haveIr = true;
    }
    if (!started || held || active || motion) lastActivityMs = now;
    held = active;
    started = true;
  }

  bool expired(uint32_t now, uint8_t minutes) const {
    return minutes && started && !held && now - lastActivityMs >= minutes * 60000u;
  }
};

PadIdleTimer padIdle[kMaxPlayers] = {};
// Legacy peers and other products never opt in.
uint8_t sleepMinutes = 0;
Esp32SpiBridgePadPacket pads[kMaxPlayers] = {};
wii_ir_tracker wiiIrTrackers[kMaxPlayers] = {};
#ifdef ADAPT_WII_MOTIONPLUS_TEST
wii_motionplus_test::State wiiGyros[kMaxPlayers] = {};
#endif
int8_t deviceToSlot[BT_MAX_DEV] = {};
int8_t slotToDevice[kMaxPlayers] = {};
uint32_t lastInputReportMs[kMaxPlayers] = {};
Esp32SpiControlPacket pendingFeedback[BT_MAX_DEV] = {};
bool pendingFeedbackValid[BT_MAX_DEV] = {};
struct PadDisconnectRequest {
  uint32_t receivedMs;
  uint32_t generation;
  uint16_t token;
  uint16_t handle;
  uint8_t address[6];
  int8_t deviceId;
  bool pending;
};
PadDisconnectRequest padDisconnectRequests[kMaxPlayers] = {};
uint32_t nextPadDisconnectGeneration = 0;
ReflexBtEsp32Status bridgeStatus = {};
bool pairingEnabled = false;
uint32_t pairingBaselineDeviceMask = 0;
uint32_t ds3PairingStartedMs = 0;
bool btInputSuspendRequested = false;
bool btInputIdleSuspendRequested = false;
int16_t pendingReconnectBondIndex = -1;
uint32_t reconnectStartedMs = 0;
int16_t pendingForgetBondIndex = -1;
uint8_t pendingForgetBondAttempts = 0;
uint32_t pendingForgetBondNextAttemptMs = 0;
int16_t lastForgottenBondIndex = -1;
uint32_t lastForgottenBondAtMs = 0;
bool bondSnapshotRefreshPending = false;
bool btOutputRequested = false;
bool btOutputDisconnectIssued = false;
bool btOutputForgetRequested = false;
bool btOutputForgetAllBonds = false;
bool btOutputForgetPendingPublished = false;
uint8_t btOutputForgetPendingWireCopies = 0;
uint8_t btOutputForgetToken = 0;
uint8_t btOutputForgetAttempts = 0;
uint32_t btOutputForgetNextAttemptMs = 0;
uint32_t btOutputForgetFailedAtMs = 0;
uint32_t btOutputForgetSucceededAtMs = 0;
bool btOutputForgetSucceededAllBonds = false;
bool wifiForgetPending = false;
bool wifiForgetPendingPublished = false;
uint8_t wifiForgetPendingWireCopies = 0;
bool wifiForgetExecutionIssued = false;
uint8_t wifiForgetToken = 0;
uint32_t wifiForgetFailedAtMs = 0;
uint32_t wifiForgetSucceededAtMs = 0;
bool btOutputPersonaRestartRequested = false;
uint32_t btOutputTransitionStartedMs = 0;
uint32_t btOutputSecurityDisconnectStartedMs = 0;
bool btOutputForgetResetPending = false;
Esp32SpiSonyAssociationPacket pendingSonyAssociation = {};
bool sonyAssociationPending = false;
bool sonyAssociationPendingPublished = false;
uint8_t sonyAssociationPendingWireCopies = 0;
uint8_t sonyAssociationAttempts = 0;
uint32_t sonyAssociationNextAttemptMs = 0;
uint32_t sonyAssociationFailedAtMs = 0;
uint32_t sonyAssociationSucceededAtMs = 0;
Esp32SpiSonyAssociationPacket lastStoredSonyAssociation = {};
bool lastStoredSonyAssociationValid = false;
Esp32SpiPersistenceResult persistenceResult = {};

uint32_t nowMs() {
  return xTaskGetTickCount() * portTICK_PERIOD_MS;
}

bool deadlineReached(uint32_t currentMs, uint32_t deadlineMs) {
  return deadlineMs == 0 ||
      static_cast<int32_t>(currentMs - deadlineMs) >= 0;
}

void setPersistenceResultLocked(
    uint8_t operation, uint8_t sequence, uint8_t status) {
  persistenceResult.sequence = sequence;
  persistenceResult.operation_status =
      esp32SpiPersistenceOperationStatus(operation, status);
}

bool sameSonyAssociationPayload(
    const Esp32SpiSonyAssociationPacket& left,
    const Esp32SpiSonyAssociationPacket& right) {
  return left.console == right.console &&
      left.flags == right.flags &&
      memcmp(left.host_address, right.host_address,
             sizeof(left.host_address)) == 0 &&
      memcmp(left.link_key, right.link_key,
             sizeof(left.link_key)) == 0;
}

void revokeIdleSuspendLocked() {
  if (!btInputIdleSuspendRequested) return;
  btInputIdleSuspendRequested = false;
  btInputSuspendRequested = false;
}

bool addressValid(const uint8_t addr[6]) {
  for (uint8_t i = 0; i < 6; ++i) {
    if (addr[i] != 0) return true;
  }
  return false;
}

void reverseAddress(const uint8_t source[6], uint8_t destination[6]) {
  for (uint8_t i = 0; i < 6; ++i) {
    destination[i] = source[5 - i];
  }
}

uint8_t mapTouchPoints(const bt_data* data,
                       uint8_t controllerType,
                       Esp32SpiBridgePadPacket& output) {
  return parseEsp32SpiBlueRetroSonyTouchReport(
      controllerType,
      data != nullptr ? data->base.report_id : 0,
      data != nullptr ? data->base.input : nullptr,
      data != nullptr ? data->base.input_len : 0,
      output.touch);
}

bool contains(const char* text, const char* token) {
  return text != nullptr && token != nullptr && strstr(text, token) != nullptr;
}


uint8_t controllerType(const bt_dev* device) {
  if (device == nullptr) return ESP32_SPI_CONTROLLER_UNKNOWN;
  switch (device->ids.type) {
    case BT_PS3:
      return ESP32_SPI_CONTROLLER_DUALSHOCK3;
    case BT_PS:
      return device->ids.subtype == BT_PS5_DS
          ? ESP32_SPI_CONTROLLER_DUALSENSE
          : ESP32_SPI_CONTROLLER_DUALSHOCK4;
    case BT_SW:
      switch (device->ids.subtype) {
        case BT_SW_LEFT_JOYCON:
        case BT_SW_RIGHT_JOYCON:
          return ESP32_SPI_CONTROLLER_SWITCH_JOYCON;
        case BT_SW_NES:
          return ESP32_SPI_CONTROLLER_SWITCH_NES;
        case BT_SW_SNES:
          return ESP32_SPI_CONTROLLER_SWITCH_SNES;
        case BT_SW_N64:
          return ESP32_SPI_CONTROLLER_SWITCH_N64;
        case BT_SW_MD_GEN:
          return ESP32_SPI_CONTROLLER_SWITCH_GENESIS;
        default:
          return ESP32_SPI_CONTROLLER_SWITCH;
      }
    case BT_SW2:
      return ESP32_SPI_CONTROLLER_SWITCH2;
    case BT_HID_GENERIC:
      if (device->name != nullptr &&
          contains(device->name->name, "Xbox")) {
        return ESP32_SPI_CONTROLLER_XBOX;
      }
      return ESP32_SPI_CONTROLLER_GENERIC;
    case BT_WII:
      return device->ids.subtype == BT_WIIU_PRO
          ? ESP32_SPI_CONTROLLER_WII_U_PRO
          : ESP32_SPI_CONTROLLER_WII;
    default:
      return ESP32_SPI_CONTROLLER_UNKNOWN;
  }
}

int16_t scaleStickAxis(const ctrl_axis& axis) {
  if (axis.meta == nullptr) return 0;
  int32_t denominator =
      axis.value >= 0 ? axis.meta->abs_max : axis.meta->abs_min;
  if (denominator < 0) denominator = -denominator;
  if (denominator == 0) denominator = 1;
  int64_t scaled = static_cast<int64_t>(axis.value) * 32767 / denominator;
  if (scaled > 32767) scaled = 32767;
  if (scaled < -32768) scaled = -32768;
  return static_cast<int16_t>(scaled);
}

int16_t invertStickAxis(int16_t value) {
  return value == INT16_MIN ? INT16_MAX : static_cast<int16_t>(-value);
}

uint8_t scaleTriggerAxis(const ctrl_axis& axis) {
  if (axis.meta == nullptr || axis.value <= 0) return 0;
  int32_t denominator = axis.meta->abs_max;
  if (denominator < 0) denominator = -denominator;
  if (denominator == 0) denominator = 1;
  int64_t scaled = static_cast<int64_t>(axis.value) * 255 / denominator;
  if (scaled > 255) scaled = 255;
  return static_cast<uint8_t>(scaled);
}

void setMappedButton(uint32_t source,
                     uint8_t sourceBit,
                     uint32_t destination,
                     uint32_t& output) {
  if ((source & (1UL << sourceBit)) != 0) output |= destination;
}

bool usesNintendoDigitalTriggerSlots(uint8_t controllerType) {
  switch (controllerType) {
    case ESP32_SPI_CONTROLLER_SWITCH:
    case ESP32_SPI_CONTROLLER_SWITCH_N64:
    case ESP32_SPI_CONTROLLER_SWITCH_JOYCON:
    case ESP32_SPI_CONTROLLER_SWITCH_NES:
    case ESP32_SPI_CONTROLLER_SWITCH_SNES:
    case ESP32_SPI_CONTROLLER_SWITCH_GENESIS:
    case ESP32_SPI_CONTROLLER_SWITCH2:
    case ESP32_SPI_CONTROLLER_WII_U_PRO:
      return true;
    default:
      return false;
  }
}

void mapButtons(const wireless_ctrl& input,
                bool middleTriggers,
                Esp32SpiBridgePadPacket& output) {
  const uint32_t buttons = static_cast<uint32_t>(input.btns[0].value);
  const bool switch2 = output.controller_type == ESP32_SPI_CONTROLLER_SWITCH2;
  uint32_t mapped = 0;
  setMappedButton(buttons, PAD_RB_DOWN, kInputA, mapped);
  setMappedButton(buttons, PAD_RB_RIGHT, kInputB, mapped);
  setMappedButton(buttons, PAD_RB_LEFT, kInputX, mapped);
  setMappedButton(buttons, PAD_RB_UP, kInputY, mapped);
  setMappedButton(buttons, PAD_LS, kInputL1, mapped);
  setMappedButton(buttons, PAD_RS, kInputR1, mapped);
  setMappedButton(
      buttons, middleTriggers ? PAD_LM : PAD_LT, kInputL2, mapped);
  setMappedButton(
      buttons, middleTriggers ? PAD_RM : PAD_RT, kInputR2, mapped);
  setMappedButton(buttons, PAD_LJ, kInputL3, mapped);
  setMappedButton(buttons, PAD_RJ, kInputR3, mapped);
  setMappedButton(buttons, PAD_MM, kInputStart, mapped);
  setMappedButton(buttons, PAD_MS, kInputSelect, mapped);
  setMappedButton(buttons, PAD_MT, kInputHome, mapped);
  setMappedButton(buttons, PAD_MQ, kInputCapture, mapped);
  setMappedButton(buttons, PAD_LD_UP, kInputPadUp, mapped);
  setMappedButton(buttons, PAD_LD_DOWN, kInputPadDown, mapped);
  setMappedButton(buttons, PAD_LD_LEFT, kInputPadLeft, mapped);
  setMappedButton(buttons, PAD_LD_RIGHT, kInputPadRight, mapped);
  if (switch2) {
    // BlueRetro carries Switch 2 C, GL, and GR on the otherwise-unused
    // right-D-pad-left, left-trigger, and right-trigger generic positions.
    // Match the wired decoder's neutral-frame EXTRA1/2/3 assignments.
    setMappedButton(buttons, PAD_RD_LEFT, kInputExtra1, mapped);
    setMappedButton(buttons, PAD_LT, kInputExtra2, mapped);
    setMappedButton(buttons, PAD_RT, kInputExtra3, mapped);
  }
  output.digital_buttons = mapped;
}

int allocateSlotLocked(uint8_t deviceId) {
  if (deviceId >= BT_MAX_DEV) return -1;
  if (deviceToSlot[deviceId] >= 0) return deviceToSlot[deviceId];
  for (uint8_t slot = 0; slot < kMaxPlayers; ++slot) {
    if (slotToDevice[slot] < 0) {
      deviceToSlot[deviceId] = static_cast<int8_t>(slot);
      slotToDevice[slot] = static_cast<int8_t>(deviceId);
      padIdle[slot] = {};
      wiiIrTrackers[slot] = {};
#ifdef ADAPT_WII_MOTIONPLUS_TEST
      wiiGyros[slot] = {};
#endif
      bridgeStatus.open_count++;
      return slot;
    }
  }
  return -1;
}

void refreshConnectedStatusLocked() {
  bridgeStatus.connected = false;
  memset(bridgeStatus.active_addr, 0, sizeof(bridgeStatus.active_addr));
  for (uint8_t slot = 0; slot < kMaxPlayers; ++slot) {
    if (pads[slot].connected) {
      bridgeStatus.connected = true;
      memcpy(bridgeStatus.active_addr, pads[slot].identity_addr,
             sizeof(bridgeStatus.active_addr));
      break;
    }
  }
}

void clearInputStateForOutputLocked() {
  pairingEnabled = false;
  pairingBaselineDeviceMask = 0;
  memset(pads, 0, sizeof(pads));
  memset(lastInputReportMs, 0, sizeof(lastInputReportMs));
  memset(pendingFeedback, 0, sizeof(pendingFeedback));
  memset(pendingFeedbackValid, 0, sizeof(pendingFeedbackValid));
  ds3PairingStartedMs = 0;
  for (uint8_t i = 0; i < BT_MAX_DEV; ++i) deviceToSlot[i] = -1;
  for (uint8_t i = 0; i < kMaxPlayers; ++i) {
    slotToDevice[i] = -1;
    padDisconnectRequests[i].generation = 0;
  }
  refreshConnectedStatusLocked();
}

uint16_t readyInputHandleLocked(uint8_t slot, const uint8_t address[6]) {
  const int8_t deviceId = slotToDevice[slot];
  bt_dev* device = nullptr;
  if (!pads[slot].connected ||
      memcmp(pads[slot].identity_addr, address, 6) != 0 ||
      deviceId < 0 || deviceId >= BT_MAX_DEV || deviceToSlot[deviceId] != slot ||
      bt_host_get_dev_from_id(deviceId, &device) < 0 || device == nullptr ||
      !atomic_test_bit(&device->flags, BT_DEV_DEVICE_FOUND) ||
      !atomic_test_bit(&device->flags, BT_DEV_HID_INIT_DONE)) {
    return kNoInputHandle;
  }
  const uint8_t* nativeAddress =
      atomic_test_bit(&device->flags, BT_DEV_IS_BLE)
          ? device->le_remote_bdaddr.a.val : device->remote_bdaddr;
  uint8_t liveAddress[6];
  reverseAddress(nativeAddress, liveAddress);
  return memcmp(liveAddress, address, sizeof(liveAddress)) == 0
      ? device->acl_handle : kNoInputHandle;
}

bool currentPadDisconnectLocked(uint8_t slot,
                                const PadDisconnectRequest& request) {
  const uint32_t now = nowMs();
  // Token zero is reserved for local idle requests. Check activity again
  // at the final radio boundary so late input or an Off selection wins.
  return request.generation != 0 && now - request.receivedMs < kPadDisconnectRequestMs &&
      (request.token || padIdle[slot].expired(now, sleepMinutes)) &&
      slotToDevice[slot] == request.deviceId &&
      readyInputHandleLocked(slot, request.address) == request.handle;
}

void queuePadDisconnectLocked(uint8_t slot, const uint8_t address[6],
                              uint16_t token, uint32_t now) {
  const uint16_t handle = readyInputHandleLocked(slot, address);
  if (handle == kNoInputHandle) return;
  if (++nextPadDisconnectGeneration == 0) ++nextPadDisconnectGeneration;
  auto& request = padDisconnectRequests[slot];
  request.receivedMs = now;
  request.generation = nextPadDisconnectGeneration;
  request.token = token;
  request.handle = handle;
  memcpy(request.address, address, sizeof(request.address));
  request.deviceId = slotToDevice[slot];
  request.pending = true;
}

bool setFeedbackForDevice(uint8_t deviceId,
                          const Esp32SpiControlPacket& feedback) {
  bt_dev* device = nullptr;
  if (bt_host_get_dev_from_id(deviceId, &device) < 0 || device == nullptr ||
      !atomic_test_bit(&device->flags, BT_DEV_HID_INIT_DONE)) {
    return false;
  }
  bt_data* data = &bt_adapter.data[deviceId];
  if (data->base.pids == nullptr || data->base.pids->type == BT_NONE) {
    return false;
  }
  // BlueRetro feedback encoders use out_idx to select player LEDs/colors.
  // The ESP32 source slot is not the player number once USB and Bluetooth
  // inputs are compacted together on the RP2040.
  const bool waiting = feedback.slot == 0xFF;
  data->base.pids->out_idx = feedback.slot < kMaxPlayers ? feedback.slot :
      waiting && feedback.value < kMaxPlayers ? feedback.value : 0;
  const bool inputPacedSwitch2 =
      data->base.pids->type == BT_SW2 && data->base.pid != SW2_GC_PID;
  bool applied = false;

  if ((feedback.flags & ESP32_SPI_FEEDBACK_RUMBLE_VALID) != 0) {
    generic_fb rumble = {};
    rumble.wired_id = data->base.pids->out_idx;
    rumble.type = FB_TYPE_RUMBLE;
    rumble.state = feedback.rumble_left || feedback.rumble_right;
    rumble.lf_pwr = feedback.rumble_left;
    rumble.hf_pwr = feedback.rumble_right;
    if (wireless_fb_from_generic(&rumble, data)) {
      applied = true;
      if (!inputPacedSwitch2) {
        bt_hid_feedback(device, data->base.output);
      }
    }
  }

  if ((feedback.flags & ESP32_SPI_FEEDBACK_LED_VALID) != 0) {
    const uint8_t colorSlot =
        data->base.pids->out_idx < 8 ? data->base.pids->out_idx : 0;
    const uint32_t previousColor = hw_config.ps_ctrl_colors[colorSlot];
    hw_config.ps_ctrl_colors[colorSlot] =
        static_cast<uint32_t>(feedback.led_r) |
        (static_cast<uint32_t>(feedback.led_g) << 8) |
        (static_cast<uint32_t>(feedback.led_b) << 16);
    generic_fb leds = {};
    leds.wired_id = data->base.pids->out_idx;
    leds.type = FB_TYPE_PLAYER_LED;
    leds.led = waiting ? FB_PLAYER_LED_OFF : feedback.player_leds;
    if (wireless_fb_from_generic(&leds, data)) {
      applied = true;
      if (device->ids.subtype == BT_PS5_DS) {
        const bt_hidp_ps5_set_conf* report =
            reinterpret_cast<const bt_hidp_ps5_set_conf*>(data->base.output);
        printf("# ADAPT PS5 LED dev=%u slot=%u flag1=%02X mask=%02X "
               "rgb=%02X,%02X,%02X\n",
               deviceId, data->base.pids->out_idx, report->conf1,
               report->player_leds, feedback.led_r, feedback.led_g,
               feedback.led_b);
      }
      if (!inputPacedSwitch2) {
        bt_hid_feedback(device, data->base.output);
      }
    }
    if (waiting) hw_config.ps_ctrl_colors[colorSlot] = previousColor;
  }
  return applied;
}

void flushPendingFeedback(uint8_t deviceId) {
  if (deviceId >= BT_MAX_DEV) return;
  Esp32SpiControlPacket feedback = {};
  portENTER_CRITICAL(&stateMux);
  const bool pending = pendingFeedbackValid[deviceId];
  if (pending) feedback = pendingFeedback[deviceId];
  portEXIT_CRITICAL(&stateMux);
  if (!pending || !setFeedbackForDevice(deviceId, feedback)) return;

  portENTER_CRITICAL(&stateMux);
  if (pendingFeedbackValid[deviceId] &&
      memcmp(&pendingFeedback[deviceId], &feedback, sizeof(feedback)) == 0) {
    pendingFeedbackValid[deviceId] = false;
  }
  portEXIT_CRITICAL(&stateMux);
}

}  // namespace

extern "C" void adapt_blueretro_publish(
    const bt_data* data,
    const wireless_ctrl* input) {
  if (data == nullptr || input == nullptr || data->base.pids == nullptr) return;
  portENTER_CRITICAL(&stateMux);
  const bool inputSuspended = btInputSuspendRequested;
  portEXIT_CRITICAL(&stateMux);
  if (inputSuspended) return;
  const uint8_t deviceId = static_cast<uint8_t>(data->base.pids->id);
  bt_dev* device = nullptr;
  if (deviceId >= BT_MAX_DEV ||
      bt_host_get_dev_from_id(deviceId, &device) < 0 ||
      device == nullptr) {
    return;
  }

  Esp32SpiBridgePadPacket packet = {};
  packet.connected = 1;
  packet.config = kHidConfig;
  packet.controller_type = controllerType(device);
  bool nunchuk = packet.controller_type == ESP32_SPI_CONTROLLER_WII &&
                 device->ids.subtype == BT_WII_NUNCHUCK;
#ifdef ADAPT_WII_MOTIONPLUS_TEST
  nunchuk |= packet.controller_type == ESP32_SPI_CONTROLLER_WII &&
             device->ids.subtype == BT_WII_MOTION_PLUS_NUNCHUK;
#endif
  // With a Nunchuk, BlueRetro puts Z and Remote B in PAD_LM and PAD_RM.
  const bool middleTriggers =
      nunchuk || usesNintendoDigitalTriggerSlots(packet.controller_type);
  if (middleTriggers) {
    // Do not advertise analog trigger axes for digital-only triggers.
    packet.config &= static_cast<uint8_t>(~kAnalogTriggerConfig);
  }
  packet.lx = scaleStickAxis(input->axes[AXIS_LX]);
  packet.ly = scaleStickAxis(input->axes[AXIS_LY]);
  packet.rx = scaleStickAxis(input->axes[AXIS_RX]);
  packet.ry = scaleStickAxis(input->axes[AXIS_RY]);
  if (packet.controller_type == ESP32_SPI_CONTROLLER_SWITCH_N64) {
    // Nintendo's N64 Bluetooth report only has one analog stick. BlueRetro's
    // shared Switch axis container can retain placeholder bytes for RX/RY.
    packet.rx = 0;
    packet.ry = 0;
  }
  const bool wiiClassic =
      packet.controller_type == ESP32_SPI_CONTROLLER_WII &&
      (device->ids.subtype == BT_WII_CLASSIC ||
       device->ids.subtype == BT_WII_CLASSIC_8BIT ||
       device->ids.subtype == BT_WII_CLASSIC_PRO ||
       device->ids.subtype == BT_WII_CLASSIC_PRO_8BIT);
  const bool invertNintendoY =
      wiiClassic || packet.controller_type == ESP32_SPI_CONTROLLER_SWITCH2 ||
      packet.controller_type == ESP32_SPI_CONTROLLER_WII_U_PRO;
  if (nunchuk || invertNintendoY) {
    // The Nunchuk stick is positive up. Its right stick comes from IR.
    packet.ly = invertStickAxis(packet.ly);
  }
  if (invertNintendoY) {
    packet.ry = invertStickAxis(packet.ry);
  }
  packet.analog_l2 = scaleTriggerAxis(input->axes[TRIG_L]);
  packet.analog_r2 = scaleTriggerAxis(input->axes[TRIG_R]);
  mapButtons(*input, middleTriggers, packet);
  uint8_t touchDiagnostics =
      mapTouchPoints(data, packet.controller_type, packet);
  const bool hasAcceleration =
      packet.controller_type == ESP32_SPI_CONTROLLER_WII && data->base.input &&
      ((data->base.report_id == BT_HIDP_WII_CORE_ACC_IR_EXT &&
        data->base.input_len >= sizeof(bt_hidp_wii_core_acc_ir_ext)) ||
       (data->base.report_id == BT_HIDP_WII_CORE_ACC_EXT &&
        data->base.input_len >= sizeof(bt_hidp_wii_core_acc_ext)));
#ifdef ADAPT_WII_TILT_TEST
  // Both reports start with two button bytes and three acceleration bytes.
  // Leave any extension's own axes untouched.
  if (hasAcceleration && device->ids.subtype == BT_SUBTYPE_DEFAULT) {
#ifdef ADAPT_WII_TILT_RAW
    packet.lx = wii_tilt_test::rawAxis(data->base.input[2], data->base.input[4]);
    packet.ly = wii_tilt_test::rawAxis(data->base.input[3]);
#else
    packet.lx = wii_tilt_test::roll.map(data->base.input[2]);
    packet.ly = wii_tilt_test::pitch.map(data->base.input[3]);
#endif
  }
#endif
  const uint8_t* nativeAddress =
      atomic_test_bit(&device->flags, BT_DEV_IS_BLE)
          ? device->le_remote_bdaddr.a.val
          : device->remote_bdaddr;
  reverseAddress(nativeAddress, packet.identity_addr);

  portENTER_CRITICAL(&stateMux);
  const int slot = allocateSlotLocked(deviceId);
  if (slot >= 0) {
    device->ids.out_idx = slot;
    if (packet.controller_type == ESP32_SPI_CONTROLLER_SWITCH2) {
      // Switch 2 haptics must be refreshed with the controller's input cadence.
      // BlueRetro's SW2 HID handler provides that path when rumble is enabled.
      config.out_cfg[slot].acc_mode = static_cast<uint8_t>(
          config.out_cfg[slot].acc_mode | ACC_RUMBLE);
    }
    lastInputReportMs[slot] = nowMs();
    bool gyroMotion = false;
#ifdef ADAPT_WII_MOTIONPLUS_TEST
    if (packet.controller_type == ESP32_SPI_CONTROLLER_WII &&
        (device->ids.subtype == BT_WII_MOTION_PLUS ||
         device->ids.subtype == BT_WII_MOTION_PLUS_NUNCHUK)) {
      wii_motionplus_test::publish(*data, packet, wiiGyros[slot],
                                   lastInputReportMs[slot], kInputL1 | kInputL2);
      const auto& gyro = wiiGyros[slot];
      gyroMotion = PadIdleTimer::moved(gyro.yaw, 0, 128) ||
                   PadIdleTimer::moved(gyro.roll, 0, 128) ||
                   PadIdleTimer::moved(gyro.pitch, 0, 128);
    }
#endif
    wii_ir_pointer irPointer = {};
    if (packet.controller_type == ESP32_SPI_CONTROLLER_WII &&
        data->base.report_id == BT_HIDP_WII_CORE_ACC_IR_EXT &&
        data->base.input != nullptr &&
        data->base.input_len >= sizeof(bt_hidp_wii_core_acc_ir_ext)) {
      wii_ir_track_basic_10(data->base.input + 5, lastInputReportMs[slot],
                            &wiiIrTrackers[slot], &irPointer);
      wii_ir_pack_touch_point(&irPointer, packet.touch[0].data);
      touchDiagnostics |= ESP32_SPI_WIRE_TOUCH_LAYOUT_SEEN;
      if (irPointer.active) {
        touchDiagnostics |= ESP32_SPI_WIRE_TOUCH_ACTIVE;
        if (device->ids.subtype == BT_SUBTYPE_DEFAULT ||
            device->ids.subtype == BT_WII_NUNCHUCK) {
          packet.rx = irPointer.stick_x;
          packet.ry = irPointer.stick_y;
        }
      }
    } else if (packet.controller_type == ESP32_SPI_CONTROLLER_WII) {
      wiiIrTrackers[slot] = {};
    }
    auto axes = PadIdleTimer::kBothSticks;
    if (packet.controller_type == ESP32_SPI_CONTROLLER_WII && !wiiClassic) {
      // Physical extensions supply axis metadata before tilt or IR mapping.
      // A MotionPlus passthrough holds the Nunchuk stick on gyro frames.
      if (nunchuk) axes = PadIdleTimer::kLeftStick;
      else if (input->axes[AXIS_LX].meta) axes = PadIdleTimer::kWiiAccessory;
      else axes = PadIdleTimer::kNoSticks;
    }
    padIdle[slot].observe(lastInputReportMs[slot], packet, axes,
                          hasAcceleration ? data->base.input + 2 : nullptr,
                          irPointer, wiiIrTrackers[slot], gyroMotion);
    // Keep the existing digital trigger synthesis out of the activity test.
    if (packet.analog_l2 != 0) packet.digital_buttons |= kInputL2;
    if (packet.analog_r2 != 0) packet.digital_buttons |= kInputR2;
    pads[slot] = packet;
    bridgeStatus.input_count++;
    bridgeStatus.last_report_id = static_cast<uint8_t>(data->base.report_id);
    bridgeStatus.last_report_length =
        static_cast<uint16_t>(data->base.input_len);
    if (packet.controller_type == ESP32_SPI_CONTROLLER_DUALSHOCK4 ||
        packet.controller_type == ESP32_SPI_CONTROLLER_DUALSENSE) {
      const uint8_t stickyErrors = static_cast<uint8_t>(
          bridgeStatus.touch_diagnostics &
          (ESP32_SPI_WIRE_TOUCH_REJECTED |
           ESP32_SPI_WIRE_TOUCH_LENGTH_ERROR));
      bridgeStatus.touch_diagnostics =
          static_cast<uint8_t>(touchDiagnostics | stickyErrors);
    }
    // Reports from a controller that was already connected when Pair began
    // must not cancel discovery. Finish only after a newly connected device
    // produces a valid input report.
    if (pairingEnabled &&
        (pairingBaselineDeviceMask & (1UL << deviceId)) == 0) {
      pairingEnabled = false;
      pairingBaselineDeviceMask = 0;
    }
    pendingReconnectBondIndex = -1;
    reconnectStartedMs = 0;
    refreshConnectedStatusLocked();
  }
  portEXIT_CRITICAL(&stateMux);
  flushPendingFeedback(deviceId);
}

extern "C" void adapt_blueretro_disconnect(uint8_t deviceId) {
  if (deviceId >= BT_MAX_DEV) return;
  portENTER_CRITICAL(&stateMux);
  const int slot = deviceToSlot[deviceId];
  if (slot >= 0 && slot < kMaxPlayers) {
    pads[slot] = {};
    lastInputReportMs[slot] = 0;
    slotToDevice[slot] = -1;
    deviceToSlot[deviceId] = -1;
    padDisconnectRequests[slot].generation = 0;
    bridgeStatus.close_count++;
    bool sonyConnected = false;
    for (uint8_t index = 0; index < kMaxPlayers; ++index) {
      sonyConnected |=
          pads[index].connected &&
          (pads[index].controller_type ==
               ESP32_SPI_CONTROLLER_DUALSHOCK4 ||
           pads[index].controller_type ==
               ESP32_SPI_CONTROLLER_DUALSENSE);
    }
    if (!sonyConnected) {
      bridgeStatus.touch_diagnostics &= static_cast<uint8_t>(
          ESP32_SPI_WIRE_TOUCH_REJECTED |
          ESP32_SPI_WIRE_TOUCH_LENGTH_ERROR);
    }
    refreshConnectedStatusLocked();
  }
  pendingFeedback[deviceId] = {};
  pendingFeedbackValid[deviceId] = false;
  portEXIT_CRITICAL(&stateMux);
}

void reflex_bt_esp32_init() {
  portENTER_CRITICAL(&stateMux);
  memset(pads, 0, sizeof(pads));
  memset(lastInputReportMs, 0, sizeof(lastInputReportMs));
  memset(pendingFeedback, 0, sizeof(pendingFeedback));
  memset(pendingFeedbackValid, 0, sizeof(pendingFeedbackValid));
  memset(&bridgeStatus, 0, sizeof(bridgeStatus));
  pairingBaselineDeviceMask = 0;
  btInputSuspendRequested = false;
  btInputIdleSuspendRequested = false;
  pendingReconnectBondIndex = -1;
  reconnectStartedMs = 0;
  pendingForgetBondIndex = -1;
  pendingForgetBondAttempts = 0;
  pendingForgetBondNextAttemptMs = 0;
  lastForgottenBondIndex = -1;
  lastForgottenBondAtMs = 0;
  bondSnapshotRefreshPending = false;
  btOutputRequested = false;
  btOutputDisconnectIssued = false;
  btOutputForgetRequested = false;
  btOutputForgetAllBonds = false;
  btOutputForgetPendingPublished = false;
  btOutputForgetPendingWireCopies = 0;
  btOutputForgetToken = 0;
  btOutputForgetAttempts = 0;
  btOutputForgetNextAttemptMs = 0;
  btOutputForgetFailedAtMs = 0;
  btOutputForgetSucceededAtMs = 0;
  btOutputForgetSucceededAllBonds = false;
  wifiForgetPending = false;
  wifiForgetPendingPublished = false;
  wifiForgetPendingWireCopies = 0;
  wifiForgetExecutionIssued = false;
  wifiForgetToken = 0;
  wifiForgetFailedAtMs = 0;
  wifiForgetSucceededAtMs = 0;
  btOutputPersonaRestartRequested = false;
  btOutputTransitionStartedMs = 0;
  btOutputSecurityDisconnectStartedMs = 0;
  btOutputForgetResetPending = false;
  pendingSonyAssociation = {};
  sonyAssociationPending = false;
  sonyAssociationPendingPublished = false;
  sonyAssociationPendingWireCopies = 0;
  sonyAssociationAttempts = 0;
  sonyAssociationNextAttemptMs = 0;
  sonyAssociationFailedAtMs = 0;
  sonyAssociationSucceededAtMs = 0;
  lastStoredSonyAssociation = {};
  lastStoredSonyAssociationValid = false;
  persistenceResult = {};
  for (uint8_t i = 0; i < BT_MAX_DEV; ++i) deviceToSlot[i] = -1;
  for (uint8_t i = 0; i < kMaxPlayers; ++i) slotToDevice[i] = -1;
  bridgeStatus.controller_started = true;
  portEXIT_CRITICAL(&stateMux);

  if (adapter_init() != 0) {
    ESP_LOGE(kTag, "BlueRetro adapter allocation failed");
    portENTER_CRITICAL(&stateMux);
    bridgeStatus.last_status = 0xFF;
    bridgeStatus.phase = 0xE0;
    portEXIT_CRITICAL(&stateMux);
    return;
  }
  if (fs_init() != 0) {
    ESP_LOGE(kTag, "SPIFFS initialization failed");
    portENTER_CRITICAL(&stateMux);
    bridgeStatus.phase = 0xE1;
    portEXIT_CRITICAL(&stateMux);
    return;
  }
  config_init(DEFAULT_CFG);
  const int32_t result = bt_host_init();
  portENTER_CRITICAL(&stateMux);
  bridgeStatus.last_status = static_cast<uint8_t>(result);
  bridgeStatus.phase = result == 0 ? 1 : 0xE2;
  portEXIT_CRITICAL(&stateMux);
  ESP_LOGI(kTag, "BlueRetro host init result=%ld",
           static_cast<long>(result));
}

void reflex_bt_esp32_task() {
  if (adapt_bt_output_enabled()) {
    // Deliver controller traffic before optional RSSI/channel-map queries so
    // diagnostics cannot add avoidable latency to the active output link.
    adapt_bt_output_task();
    bt_hci_output_radio_task();
    return;
  }
  bt_hci_output_radio_task();
  const uint32_t currentMs = nowMs();
  bool stopInquiry = false;
  uint8_t staleDs3Devices[kMaxPlayers] = {};
  uint8_t staleDs3Count = 0;
  portENTER_CRITICAL(&stateMux);
  if (ds3PairingStartedMs != 0 &&
      static_cast<uint32_t>(currentMs - ds3PairingStartedMs) >=
          kDs3PairingWindowMs) {
    ds3PairingStartedMs = 0;
  }
  for (uint8_t slot = 0; slot < kMaxPlayers; ++slot) {
    if (pads[slot].connected &&
        pads[slot].controller_type ==
            ESP32_SPI_CONTROLLER_DUALSHOCK3 &&
        lastInputReportMs[slot] != 0 &&
        static_cast<uint32_t>(currentMs - lastInputReportMs[slot]) >=
            kDs3InputStaleTimeoutMs) {
      const int8_t deviceId = slotToDevice[slot];
      if (deviceId >= 0 && staleDs3Count < kMaxPlayers) {
        staleDs3Devices[staleDs3Count++] =
            static_cast<uint8_t>(deviceId);
        deviceToSlot[deviceId] = -1;
      }
      slotToDevice[slot] = -1;
      pads[slot] = {};
      padDisconnectRequests[slot].generation = 0;
      lastInputReportMs[slot] = 0;
      bridgeStatus.close_count++;
    }
  }
  refreshConnectedStatusLocked();
  stopInquiry = !pairingEnabled && bt_hci_get_inquiry() != 0;
  portEXIT_CRITICAL(&stateMux);
  for (uint8_t i = 0; i < staleDs3Count; ++i) {
    bt_dev* device = nullptr;
    if (bt_host_get_dev_from_id(staleDs3Devices[i], &device) >= 0 &&
        device != nullptr &&
        atomic_test_bit(&device->flags, BT_DEV_DEVICE_FOUND)) {
      ESP_LOGW(kTag, "Disconnecting stale DS3 device=%u",
               static_cast<unsigned>(staleDs3Devices[i]));
      bt_hci_disconnect(device);
    }
  }
  if (stopInquiry) bt_hci_stop_inquiry();
}

extern "C" void adapt_reflex_bt_service_pad_disconnect() {
  for (uint8_t slot = 0; slot < kMaxPlayers; ++slot) {
    portENTER_CRITICAL(&stateMux);
    auto& request = padDisconnectRequests[slot];
    if (sleepMinutes && pads[slot].connected) {
      const uint32_t now = nowMs();
      // The radio queue retries for 120 ms. Allow time for disconnection
      // before another attempt and never displace a fresh host request.
      if (padIdle[slot].expired(now, sleepMinutes) &&
          (!request.generation || now - request.receivedMs >= 5000u) &&
          addressValid(pads[slot].identity_addr)) {
        queuePadDisconnectLocked(slot, pads[slot].identity_addr, 0, now);
      }
    }
    const bool pending = request.pending &&
        currentPadDisconnectLocked(slot, request);
    const uint16_t handle = request.handle;
    const uint32_t generation = request.generation;
    if (!pending) request.pending = false;
    portEXIT_CRITICAL(&stateMux);

    if (pending && bt_hci_try_disconnect_input(slot, generation, handle)) {
      portENTER_CRITICAL(&stateMux);
      if (request.generation == generation) {
        request.pending = false;
      }
      portEXIT_CRITICAL(&stateMux);
    }
  }
}

extern "C" bool adapt_reflex_bt_pad_disconnect_current(
    uint8_t slot, uint32_t generation, uint16_t handle) {
  if (slot >= kMaxPlayers) return false;
  portENTER_CRITICAL(&stateMux);
  const auto& request = padDisconnectRequests[slot];
  const bool current = request.generation == generation &&
      request.handle == handle && currentPadDisconnectLocked(slot, request);
  portEXIT_CRITICAL(&stateMux);
  return current;
}

extern "C" void adapt_reflex_bt_service_output_transition() {
  bt_hci_service_input_transition();
  bool inputSuspendRequested = false;
  bool inputIdleSuspendRequested = false;
  bool outputRequested = false;
  bool disconnectIssued = false;
  bool forgetRequested = false;
  bool forgetCompleted = false;
  bool forgetAllBonds = false;
  bool forgetScopeExpanded = false;
  bool forgetInputBondRequested = false;
  int16_t forgetInputBondIndex = -1;
  bool personaRestartRequested = false;
  Esp32SpiSonyAssociationPacket sonyAssociation = {};
  bool storeSonyAssociation = false;
  uint32_t transitionStartedMs = 0;
  portENTER_CRITICAL(&stateMux);
  const uint32_t currentMs = nowMs();
  inputSuspendRequested = btInputSuspendRequested;
  if (reconnectStartedMs != 0 &&
      static_cast<uint32_t>(currentMs - reconnectStartedMs) >=
          kReconnectTimeoutMs) {
    pendingReconnectBondIndex = -1;
    reconnectStartedMs = 0;
  }
  inputIdleSuspendRequested = btInputIdleSuspendRequested;
  outputRequested = btOutputRequested;
  disconnectIssued = btOutputDisconnectIssued;
  forgetRequested = btOutputForgetRequested &&
      (btOutputForgetToken == 0 || btOutputForgetPendingPublished) &&
      deadlineReached(currentMs, btOutputForgetNextAttemptMs);
  forgetAllBonds = btOutputForgetAllBonds;
  if (!forgetRequested && pendingForgetBondIndex >= 0 &&
      deadlineReached(currentMs, pendingForgetBondNextAttemptMs)) {
    forgetInputBondRequested = true;
    forgetInputBondIndex = pendingForgetBondIndex;
  }
  personaRestartRequested = btOutputPersonaRestartRequested;
  transitionStartedMs = btOutputTransitionStartedMs;
  if (!forgetRequested && sonyAssociationPending &&
      sonyAssociationPendingPublished &&
      deadlineReached(currentMs, sonyAssociationNextAttemptMs)) {
    sonyAssociation = pendingSonyAssociation;
    storeSonyAssociation = true;
  }
  portEXIT_CRITICAL(&stateMux);

  if (forgetRequested) {
    // The all-bonds scope joins BlueRetro input keys, Sony console
    // associations, and the generic output-host bond into one owner-task
    // retry/ack result. Targeted output Forget touches only the latter.
    const bool inputBondsForgotten =
        !forgetAllBonds || bt_host_bond_delete_all();
    const bool sonyAssociationsForgotten =
        inputBondsForgotten &&
        (!forgetAllBonds || adapt_bt_sony_association_forget_all());
    const bool outputBondForgotten =
        sonyAssociationsForgotten && adapt_bt_output_forget_bond();
    forgetCompleted =
        sonyAssociationsForgotten && outputBondForgotten;
    portENTER_CRITICAL(&stateMux);
    // A token-0 FORGET_BONDS operation can be promoted while the flash calls
    // above are in flight. Re-read the token under the owner lock so that same
    // completed erase publishes the promised terminal acknowledgement.
    const uint8_t resultToken = btOutputForgetToken;
    forgetScopeExpanded =
        btOutputForgetAllBonds && !forgetAllBonds;
    if (forgetAllBonds && sonyAssociationsForgotten) {
      lastStoredSonyAssociation = {};
      lastStoredSonyAssociationValid = false;
      sonyAssociationSucceededAtMs = 0;
    }
    if (forgetCompleted && forgetScopeExpanded) {
      // FORGET_BONDS expanded a targeted erase while its flash call was in
      // flight. Keep the owner request alive so the next pass also tombstones
      // every Sony console association, without reporting a false terminal.
      btOutputForgetAttempts = 0;
      btOutputForgetNextAttemptMs = 0;
      btOutputForgetPendingPublished = resultToken == 0;
      btOutputForgetPendingWireCopies =
          resultToken == 0 ? kPersistencePendingWireCopies : 0;
      btOutputForgetFailedAtMs = 0;
      btOutputForgetSucceededAtMs = 0;
      if (resultToken != 0) {
        setPersistenceResultLocked(
            ESP32_SPI_PERSISTENCE_OPERATION_BT_OUTPUT_FORGET,
            resultToken, ESP32_SPI_PERSISTENCE_STATUS_PENDING);
      }
    } else if (forgetCompleted) {
      btOutputForgetRequested = false;
      btOutputForgetAllBonds = false;
      btOutputForgetPendingPublished = false;
      btOutputForgetAttempts = 0;
      btOutputForgetNextAttemptMs = 0;
      btOutputForgetFailedAtMs = 0;
      btOutputForgetSucceededAtMs = currentMs;
      btOutputForgetSucceededAllBonds = forgetAllBonds;
      if (forgetAllBonds) bondSnapshotRefreshPending = true;
      if (resultToken != 0) {
        setPersistenceResultLocked(
            ESP32_SPI_PERSISTENCE_OPERATION_BT_OUTPUT_FORGET,
            resultToken, ESP32_SPI_PERSISTENCE_STATUS_SUCCESS);
      }
    } else {
      ++btOutputForgetAttempts;
      if (btOutputForgetAttempts >= kPersistenceOwnerMaxAttempts) {
        btOutputForgetRequested = false;
        btOutputForgetAllBonds = false;
        btOutputForgetPendingPublished = false;
        btOutputForgetNextAttemptMs = 0;
        btOutputForgetFailedAtMs = currentMs;
        btOutputForgetSucceededAtMs = 0;
        btOutputForgetSucceededAllBonds = false;
        if (forgetAllBonds) bondSnapshotRefreshPending = true;
        if (resultToken != 0) {
          setPersistenceResultLocked(
              ESP32_SPI_PERSISTENCE_OPERATION_BT_OUTPUT_FORGET,
              resultToken, ESP32_SPI_PERSISTENCE_STATUS_FAILED);
        }
      } else {
        btOutputForgetPendingPublished = resultToken == 0;
        btOutputForgetPendingWireCopies =
            resultToken == 0 ? kPersistencePendingWireCopies : 0;
        btOutputForgetNextAttemptMs =
            currentMs +
            kPersistenceOwnerRetryBaseMs * btOutputForgetAttempts;
        if (resultToken != 0) {
          setPersistenceResultLocked(
              ESP32_SPI_PERSISTENCE_OPERATION_BT_OUTPUT_FORGET,
              resultToken, ESP32_SPI_PERSISTENCE_STATUS_PENDING);
        }
      }
    }
    const uint8_t attempt = btOutputForgetAttempts;
    portEXIT_CRITICAL(&stateMux);
    if (!forgetCompleted && !forgetScopeExpanded) {
      ESP_LOGE(kTag,
               "Failed to durably forget Bluetooth output bond attempt=%u",
               static_cast<unsigned>(attempt));
    }
    storeSonyAssociation = false;
  } else if (forgetInputBondRequested) {
    const bool forgotten =
        bt_host_bond_delete(static_cast<uint8_t>(forgetInputBondIndex));
    portENTER_CRITICAL(&stateMux);
    if (pendingForgetBondIndex == forgetInputBondIndex) {
      if (forgotten) {
        pendingForgetBondIndex = -1;
        pendingForgetBondAttempts = 0;
        pendingForgetBondNextAttemptMs = 0;
        lastForgottenBondIndex = forgetInputBondIndex;
        lastForgottenBondAtMs = currentMs;
        bondSnapshotRefreshPending = true;
      } else {
        ++pendingForgetBondAttempts;
        if (pendingForgetBondAttempts >= kPersistenceOwnerMaxAttempts) {
          pendingForgetBondIndex = -1;
          pendingForgetBondNextAttemptMs = 0;
          bondSnapshotRefreshPending = true;
        } else {
          pendingForgetBondNextAttemptMs =
              currentMs +
              kPersistenceOwnerRetryBaseMs * pendingForgetBondAttempts;
        }
      }
    }
    const uint8_t attempt = pendingForgetBondAttempts;
    portEXIT_CRITICAL(&stateMux);
    if (!forgotten) {
      ESP_LOGE(kTag,
               "Failed to durably forget input bond index=%d attempt=%u",
               static_cast<int>(forgetInputBondIndex),
               static_cast<unsigned>(attempt));
    }
  } else if (storeSonyAssociation) {
    uint8_t nativeAddress[6] = {};
    bool localAddressValid = bt_hci_get_local_addr(nativeAddress);
    if (!localAddressValid) {
      uint8_t publicAddress[6] = {};
      if (esp_read_mac(publicAddress, ESP_MAC_BT) == ESP_OK) {
        reverseAddress(publicAddress, nativeAddress);
        localAddressValid = true;
      }
    }
    AdaptBtSonyAssociation stored = {};
    stored.console = sonyAssociation.console;
    stored.flags = sonyAssociation.flags;
    memcpy(stored.host_address, sonyAssociation.host_address,
           sizeof(stored.host_address));
    memcpy(stored.link_key, sonyAssociation.link_key,
           sizeof(stored.link_key));
    if (localAddressValid) {
      memcpy(stored.local_address, nativeAddress,
             sizeof(stored.local_address));
    }
    const bool storedAssociation =
        localAddressValid && adapt_bt_sony_association_store(&stored);
    portENTER_CRITICAL(&stateMux);
    if (!storedAssociation) {
      ++sonyAssociationAttempts;
      if (sonyAssociationAttempts >= kPersistenceOwnerMaxAttempts) {
        pendingSonyAssociation = {};
        sonyAssociationPending = false;
        sonyAssociationPendingPublished = false;
        sonyAssociationNextAttemptMs = 0;
        sonyAssociationFailedAtMs = currentMs;
        setPersistenceResultLocked(
            ESP32_SPI_PERSISTENCE_OPERATION_SONY_ASSOCIATION,
            sonyAssociation.sequence, ESP32_SPI_PERSISTENCE_STATUS_FAILED);
      } else {
        sonyAssociationPendingPublished = false;
        sonyAssociationPendingWireCopies = 0;
        sonyAssociationNextAttemptMs =
            currentMs +
            kPersistenceOwnerRetryBaseMs * sonyAssociationAttempts;
        setPersistenceResultLocked(
            ESP32_SPI_PERSISTENCE_OPERATION_SONY_ASSOCIATION,
            sonyAssociation.sequence, ESP32_SPI_PERSISTENCE_STATUS_PENDING);
      }
      const uint8_t attempt = sonyAssociationAttempts;
      portEXIT_CRITICAL(&stateMux);
      ESP_LOGE(kTag, "Failed to store Sony USB association console=%u",
               static_cast<unsigned>(sonyAssociation.console));
      ESP_LOGE(kTag, "Sony association durable-store attempt=%u",
               static_cast<unsigned>(attempt));
    } else {
      lastStoredSonyAssociation = sonyAssociation;
      lastStoredSonyAssociationValid = true;
      pendingSonyAssociation = {};
      sonyAssociationPending = false;
      sonyAssociationPendingPublished = false;
      sonyAssociationAttempts = 0;
      sonyAssociationNextAttemptMs = 0;
      sonyAssociationFailedAtMs = 0;
      sonyAssociationSucceededAtMs = currentMs;
      setPersistenceResultLocked(
          ESP32_SPI_PERSISTENCE_OPERATION_SONY_ASSOCIATION,
          sonyAssociation.sequence, ESP32_SPI_PERSISTENCE_STATUS_SUCCESS);
      portEXIT_CRITICAL(&stateMux);
      ESP_LOGI(kTag, "Stored Sony USB association console=%u",
               static_cast<unsigned>(sonyAssociation.console));
    }
  }

  const bool outputEnabled = adapt_bt_output_enabled();
  if (!outputRequested && !outputEnabled && inputSuspendRequested) {
    if (!bt_hci_input_suspend_requested()) {
      if (inputIdleSuspendRequested) {
        if (!bt_hci_try_suspend_input_if_idle()) {
          portENTER_CRITICAL(&stateMux);
          if (btInputIdleSuspendRequested) {
            btInputIdleSuspendRequested = false;
            btInputSuspendRequested = false;
          }
          portEXIT_CRITICAL(&stateMux);
          return;
        }
        portENTER_CRITICAL(&stateMux);
        const bool idleRequestCurrent =
            btInputIdleSuspendRequested && btInputSuspendRequested;
        const bool replacementSuspendRequested =
            btInputSuspendRequested && !btInputIdleSuspendRequested;
        portEXIT_CRITICAL(&stateMux);
        if (!idleRequestCurrent) {
          if (!replacementSuspendRequested) {
            bt_hci_set_input_suspended(false);
          }
          return;
        }
      } else {
        bt_hci_set_input_suspended(true);
      }
      if (inputIdleSuspendRequested) return;

      for (uint8_t deviceId = 0; deviceId < BT_MAX_DEV; ++deviceId) {
        bt_dev* device = nullptr;
        if (bt_host_get_dev_from_id(deviceId, &device) < 0 ||
            device == nullptr ||
            !atomic_test_bit(&device->flags, BT_DEV_DEVICE_FOUND)) {
          continue;
        }
        bt_hci_cancel_input_for_output(device);
        if (device->acl_handle == 0) {
          bt_host_reset_dev(device);
        }
      }
      bt_dev* configDevice = nullptr;
      bt_host_get_dev_conf(&configDevice);
      if (configDevice != nullptr &&
          atomic_test_bit(&configDevice->flags, BT_DEV_DEVICE_FOUND)) {
        bt_hci_cancel_input_for_output(configDevice);
        if (configDevice->acl_handle == 0) {
          memset(configDevice, 0, sizeof(*configDevice));
        }
      }
      portENTER_CRITICAL(&stateMux);
      clearInputStateForOutputLocked();
      portEXIT_CRITICAL(&stateMux);
    }
    return;
  }
  if ((!inputSuspendRequested || outputRequested || outputEnabled) &&
      (bt_hci_input_suspend_requested() ||
       bt_hci_input_suspended() ||
       bt_hci_input_suspend_transitioning())) {
    bt_hci_set_input_suspended(false);
  }
  if (outputRequested &&
      (bt_hci_input_suspend_requested() ||
       bt_hci_input_suspended() ||
       bt_hci_input_suspend_transitioning())) {
    // Do not let output-role setup erase HCI commands from an in-flight
    // portal/input suspension transition.
    return;
  }
  if (!inputSuspendRequested &&
      !bt_hci_input_suspend_requested() &&
      !bt_hci_input_suspended() &&
      !bt_hci_input_suspend_transitioning()) {
    int16_t reconnectBondIndex = -1;
    portENTER_CRITICAL(&stateMux);
    const bool resumePairing = pairingEnabled;
    if (pendingReconnectBondIndex >= 0 && reconnectStartedMs == 0) {
      reconnectBondIndex = pendingReconnectBondIndex;
      reconnectStartedMs = currentMs != 0 ? currentMs : 1;
    }
    portEXIT_CRITICAL(&stateMux);
    if (reconnectBondIndex >= 0 &&
        !bt_host_bond_reconnect(
            static_cast<uint8_t>(reconnectBondIndex))) {
      portENTER_CRITICAL(&stateMux);
      pendingReconnectBondIndex = -1;
      reconnectStartedMs = 0;
      portEXIT_CRITICAL(&stateMux);
    }
    if (resumePairing && bt_hci_get_inquiry() == 0) {
      bt_hci_start_inquiry();
    }
  }

  if (!bt_hci_config_ready()) {
    return;
  }

  uint16_t securityTimeoutHandle = 0;
  if (adapt_bt_output_take_security_disconnect(&securityTimeoutHandle)) {
    bt_dev* configDevice = nullptr;
    bt_host_get_dev_conf(&configDevice);
    if (configDevice != nullptr &&
        configDevice->acl_handle == securityTimeoutHandle) {
      bt_hci_disconnect(configDevice);
    }
    const uint32_t startedMs = nowMs();
    btOutputSecurityDisconnectStartedMs = startedMs != 0 ? startedMs : 1u;
  }
  if (btOutputSecurityDisconnectStartedMs != 0) {
    if (adapt_bt_output_connection_handle() == 0) {
      btOutputSecurityDisconnectStartedMs = 0;
      const bool forgetReset = btOutputForgetResetPending;
      btOutputForgetResetPending = false;
      if (adapt_bt_output_hci_reset_required() || forgetReset) {
        bt_hci_recover_output_mode();
        return;
      }
    } else if (static_cast<uint32_t>(
                   nowMs() - btOutputSecurityDisconnectStartedMs) >=
               kOutputTransitionTimeoutMs) {
      btOutputForgetResetPending = false;
      bt_hci_recover_output_mode();
      btOutputSecurityDisconnectStartedMs = 0;
      return;
    } else {
      return;
    }
  }

  if (outputRequested && personaRestartRequested &&
      adapt_bt_output_enabled()) {
    const uint32_t currentMs = nowMs();
    if (!disconnectIssued) {
      portENTER_CRITICAL(&stateMux);
      btOutputDisconnectIssued = true;
      btOutputTransitionStartedMs = currentMs;
      disconnectIssued = true;
      transitionStartedMs = currentMs;
      portEXIT_CRITICAL(&stateMux);
    }
    bt_hci_set_output_mode(false);
    if (adapt_bt_output_connection_handle() == 0) {
      adapt_bt_output_set_enabled(false);
      portENTER_CRITICAL(&stateMux);
      btOutputPersonaRestartRequested = false;
      btOutputDisconnectIssued = false;
      btOutputTransitionStartedMs = 0;
      portEXIT_CRITICAL(&stateMux);
    } else if (static_cast<uint32_t>(currentMs - transitionStartedMs) >=
               kOutputTransitionTimeoutMs) {
      bt_hci_recover_output_mode();
      portENTER_CRITICAL(&stateMux);
      btOutputPersonaRestartRequested = false;
      btOutputDisconnectIssued = false;
      btOutputTransitionStartedMs = 0;
      portEXIT_CRITICAL(&stateMux);
    }
    return;
  }

  if (forgetCompleted) {
    if (adapt_bt_output_enabled()) {
      bt_dev* configDevice = nullptr;
      bt_host_get_dev_conf(&configDevice);
      if (configDevice != nullptr && configDevice->acl_handle != 0) {
        // Forget means the current host must prove itself again. Drop the
        // ACL and reset HCI so controller link-key/SSP state is rebuilt cleanly.
        bt_hci_disconnect(configDevice);
        btOutputForgetResetPending = true;
        const uint32_t startedMs = nowMs();
        btOutputSecurityDisconnectStartedMs =
            startedMs != 0 ? startedMs : 1u;
        return;
      }
      btOutputForgetResetPending = false;
      bt_hci_recover_output_mode();
      return;
    }
  }

  if (outputRequested && !adapt_bt_output_enabled()) {
    if (!disconnectIssued) {
      // This hook runs only from BlueRetro's bt_host_task. Quiesce discovery,
      // reject new classic pages, discard pre-ACL candidates, and disconnect
      // only records with a real controller handle.
      bt_hci_prepare_output_mode();
      for (uint8_t deviceId = 0; deviceId < BT_MAX_DEV; ++deviceId) {
        bt_dev* device = nullptr;
        if (bt_host_get_dev_from_id(deviceId, &device) < 0 ||
            device == nullptr ||
            !atomic_test_bit(&device->flags, BT_DEV_DEVICE_FOUND)) {
          continue;
        }
        bt_hci_cancel_input_for_output(device);
        if (device->acl_handle == 0) {
          bt_host_reset_dev(device);
        }
      }
      bt_dev* configDevice = nullptr;
      bt_host_get_dev_conf(&configDevice);
      if (configDevice != nullptr) {
        if (configDevice->acl_handle != 0 ||
            atomic_test_bit(&configDevice->flags, BT_DEV_DEVICE_FOUND)) {
          bt_hci_cancel_input_for_output(configDevice);
        }
        if (configDevice->acl_handle == 0) {
          memset(configDevice, 0, sizeof(*configDevice));
        }
      }
      portENTER_CRITICAL(&stateMux);
      clearInputStateForOutputLocked();
      btOutputDisconnectIssued = true;
      btOutputTransitionStartedMs = nowMs();
      transitionStartedMs = btOutputTransitionStartedMs;
      portEXIT_CRITICAL(&stateMux);
    }

    bt_dev* activeDevice = nullptr;
    bt_dev* configDevice = nullptr;
    bt_host_get_dev_conf(&configDevice);
    const bool configActive = configDevice != nullptr &&
        configDevice->acl_handle != 0;
    if (bt_host_get_active_dev(&activeDevice) == BT_NONE && !configActive) {
      adapt_bt_output_set_enabled(true);
      bt_hci_set_output_mode(true);
      portENTER_CRITICAL(&stateMux);
      btOutputDisconnectIssued = false;
      btOutputTransitionStartedMs = 0;
      portEXIT_CRITICAL(&stateMux);
    } else if (static_cast<uint32_t>(nowMs() - transitionStartedMs) >=
               kOutputTransitionTimeoutMs) {
      // Do not advertise over a controller ACL that failed to close. The RP
      // request/ack timeout will preserve USB and report Unsupported.
      bt_hci_set_output_mode(false);
      portENTER_CRITICAL(&stateMux);
      btOutputRequested = false;
      btOutputDisconnectIssued = false;
      btOutputTransitionStartedMs = 0;
      portEXIT_CRITICAL(&stateMux);
    }
    return;
  }

  if (!outputRequested && adapt_bt_output_enabled()) {
    const uint32_t currentMs = nowMs();
    if (!disconnectIssued) {
      portENTER_CRITICAL(&stateMux);
      btOutputDisconnectIssued = true;
      btOutputTransitionStartedMs = currentMs;
      transitionStartedMs = currentMs;
      portEXIT_CRITICAL(&stateMux);
    }
    bt_hci_set_output_mode(false);
    if (adapt_bt_output_connection_handle() == 0) {
      adapt_bt_output_set_enabled(false);
      portENTER_CRITICAL(&stateMux);
      btOutputDisconnectIssued = false;
      btOutputTransitionStartedMs = 0;
      portEXIT_CRITICAL(&stateMux);
    } else if (static_cast<uint32_t>(currentMs - transitionStartedMs) >=
               kOutputTransitionTimeoutMs) {
      // A missing DISCONN_COMPLETE must not leave BlueRetro stuck in the
      // peripheral role. Reset HCI so its hardware ACL and every stale host
      // record are discarded together, then rerun normal host setup.
      bt_hci_recover_output_mode();
      portENTER_CRITICAL(&stateMux);
      btOutputDisconnectIssued = false;
      btOutputTransitionStartedMs = 0;
      portEXIT_CRITICAL(&stateMux);
    }
    return;
  } else if (!outputRequested && disconnectIssued) {
    bt_hci_set_output_mode(false);
    portENTER_CRITICAL(&stateMux);
    btOutputDisconnectIssued = false;
    btOutputTransitionStartedMs = 0;
    portEXIT_CRITICAL(&stateMux);
  }

  if (outputRequested && adapt_bt_output_enabled()) {
    bt_hci_service_output_classic();
  }
}

void reflex_bt_esp32_set_pairing_enabled(bool enabled) {
  bool changed = false;
  portENTER_CRITICAL(&stateMux);
  changed = pairingEnabled != enabled;
  pairingEnabled = enabled;
  if (enabled) {
    revokeIdleSuspendLocked();
    pendingReconnectBondIndex = -1;
    reconnectStartedMs = 0;
    pairingBaselineDeviceMask = 0;
    for (uint8_t deviceId = 0; deviceId < BT_MAX_DEV; ++deviceId) {
      const int8_t slot = deviceToSlot[deviceId];
      if (slot >= 0 && slot < kMaxPlayers && pads[slot].connected) {
        pairingBaselineDeviceMask |= (1UL << deviceId);
      }
    }
    bridgeStatus.scan_count++;
  } else {
    pairingBaselineDeviceMask = 0;
  }
  portEXIT_CRITICAL(&stateMux);
  if (!changed) return;
  if (enabled) {
    bt_hci_start_inquiry();
  } else {
    bt_hci_stop_inquiry();
  }
}

void reflex_bt_esp32_arm_ds3_pairing() {
  portENTER_CRITICAL(&stateMux);
  revokeIdleSuspendLocked();
  pendingReconnectBondIndex = -1;
  reconnectStartedMs = 0;
  ds3PairingStartedMs = nowMs();
  portEXIT_CRITICAL(&stateMux);
  // A DS3 initiates a direct incoming connection after its USB F5 master
  // address is programmed. It does not use inquiry, so do not enter the
  // generic pairing state or pulse both product LEDs.
}

bool reflex_bt_esp32_pairing_enabled() {
  portENTER_CRITICAL(&stateMux);
  const bool enabled = pairingEnabled;
  portEXIT_CRITICAL(&stateMux);
  return enabled;
}

bool reflex_bt_esp32_set_input_suspended(bool suspended) {
  const bool outputEnabled = adapt_bt_output_enabled();
  portENTER_CRITICAL(&stateMux);
  if (suspended &&
      (outputEnabled || btOutputRequested ||
       btOutputDisconnectIssued || btOutputPersonaRestartRequested)) {
    portEXIT_CRITICAL(&stateMux);
    return false;
  }
  const bool changed = btInputSuspendRequested != suspended;
  btInputIdleSuspendRequested = false;
  btInputSuspendRequested = suspended;
  if (suspended && changed) {
    clearInputStateForOutputLocked();
  }
  portEXIT_CRITICAL(&stateMux);
  return true;
}

bool reflex_bt_esp32_set_idle_discovery_suspended(bool suspended) {
  const bool outputEnabled = adapt_bt_output_enabled();
  portENTER_CRITICAL(&stateMux);
  if (suspended &&
      (outputEnabled || btOutputRequested || btOutputDisconnectIssued ||
       btOutputPersonaRestartRequested || pairingEnabled ||
       ds3PairingStartedMs != 0 ||
       pendingReconnectBondIndex >= 0 || reconnectStartedMs != 0 ||
       (btInputSuspendRequested && !btInputIdleSuspendRequested))) {
    portEXIT_CRITICAL(&stateMux);
    return false;
  }
  if (!suspended && !btInputIdleSuspendRequested) {
    portEXIT_CRITICAL(&stateMux);
    return true;
  }
  btInputIdleSuspendRequested = suspended;
  btInputSuspendRequested = suspended;
  portEXIT_CRITICAL(&stateMux);
  return true;
}

bool reflex_bt_esp32_input_suspended() {
  return bt_hci_input_suspended();
}

void reflex_bt_esp32_forget_bonds() {
  portENTER_CRITICAL(&stateMux);
  if (wifiForgetPending) {
    portEXIT_CRITICAL(&stateMux);
    return;
  }
  pendingForgetBondIndex = -1;
  pendingForgetBondAttempts = 0;
  pendingForgetBondNextAttemptMs = 0;
  btOutputForgetAllBonds = true;
  if (!btOutputForgetRequested) {
    btOutputForgetRequested = true;
    btOutputForgetToken = 0;
    btOutputForgetPendingPublished = true;
    btOutputForgetAttempts = 0;
    btOutputForgetNextAttemptMs = 0;
    btOutputForgetPendingWireCopies = kPersistencePendingWireCopies;
    btOutputForgetFailedAtMs = 0;
    btOutputForgetSucceededAtMs = 0;
    btOutputForgetSucceededAllBonds = false;
  }
  memset(pads, 0, sizeof(pads));
  memset(lastInputReportMs, 0, sizeof(lastInputReportMs));
  memset(pendingFeedback, 0, sizeof(pendingFeedback));
  memset(pendingFeedbackValid, 0, sizeof(pendingFeedbackValid));
  pairingBaselineDeviceMask = 0;
  btOutputRequested = false;
  btOutputDisconnectIssued = false;
  btOutputPersonaRestartRequested = false;
  btOutputTransitionStartedMs = 0;
  btOutputSecurityDisconnectStartedMs = 0;
  btOutputForgetResetPending = false;
  if (sonyAssociationPending) {
    setPersistenceResultLocked(
        ESP32_SPI_PERSISTENCE_OPERATION_SONY_ASSOCIATION,
        pendingSonyAssociation.sequence,
        ESP32_SPI_PERSISTENCE_STATUS_FAILED);
  }
  pendingSonyAssociation = {};
  sonyAssociationPending = false;
  sonyAssociationPendingPublished = false;
  sonyAssociationAttempts = 0;
  sonyAssociationNextAttemptMs = 0;
  for (uint8_t i = 0; i < BT_MAX_DEV; ++i) deviceToSlot[i] = -1;
  for (uint8_t i = 0; i < kMaxPlayers; ++i) slotToDevice[i] = -1;
  pendingReconnectBondIndex = -1;
  reconnectStartedMs = 0;
  refreshConnectedStatusLocked();
  portEXIT_CRITICAL(&stateMux);
}

void reflex_bt_esp32_set_output_enabled(bool enabled) {
  // Called from the SPI/sketch task. Do not issue HCI commands here;
  // BlueRetro's actual bt_host_task consumes this request.
  portENTER_CRITICAL(&stateMux);
  if (enabled) {
    revokeIdleSuspendLocked();
    pendingReconnectBondIndex = -1;
    reconnectStartedMs = 0;
  }
  btOutputRequested = enabled;
  if (!enabled) btOutputPersonaRestartRequested = false;
  portEXIT_CRITICAL(&stateMux);
}

void reflex_bt_esp32_set_output_persona(uint8_t persona) {
  const bool changed = adapt_bt_output_set_persona(persona);
  if (!changed || !adapt_bt_output_enabled()) return;
  portENTER_CRITICAL(&stateMux);
  btOutputPersonaRestartRequested = true;
  portEXIT_CRITICAL(&stateMux);
}

void reflex_bt_esp32_set_output_window(uint8_t packetCount) {
  adapt_bt_output_set_notification_window(packetCount);
}


bool reflex_bt_esp32_forget_output_bond(
    uint8_t token, bool allBonds) {
  if (token > ESP32_SPI_BT_OUTPUT_FORGET_TOKEN_MAX) return false;
  portENTER_CRITICAL(&stateMux);
  if (wifiForgetPending ||
      (sonyAssociationPending && !allBonds)) {
    portEXIT_CRITICAL(&stateMux);
    return false;
  }
  if (token != 0 &&
      persistenceResult.sequence == token &&
      esp32SpiPersistenceOperation(persistenceResult.operation_status) ==
          ESP32_SPI_PERSISTENCE_OPERATION_BT_OUTPUT_FORGET &&
      esp32SpiPersistenceStatus(persistenceResult.operation_status) ==
          ESP32_SPI_PERSISTENCE_STATUS_SUCCESS &&
      (!allBonds || btOutputForgetSucceededAllBonds) &&
      static_cast<uint32_t>(nowMs() - btOutputForgetSucceededAtMs) <
          kPersistenceSuccessReplayWindowMs) {
    // RP2040 repeats one CRC-protected control packet until it sees this
    // terminal acknowledgement. Never consume flash again for that token.
    portEXIT_CRITICAL(&stateMux);
    return true;
  }
  if (token != 0 &&
      persistenceResult.sequence == token &&
      esp32SpiPersistenceOperation(persistenceResult.operation_status) ==
          ESP32_SPI_PERSISTENCE_OPERATION_BT_OUTPUT_FORGET &&
      esp32SpiPersistenceStatus(persistenceResult.operation_status) ==
          ESP32_SPI_PERSISTENCE_STATUS_FAILED &&
      static_cast<uint32_t>(nowMs() - btOutputForgetFailedAtMs) <
          kPersistenceReplayHoldoffMs) {
    // Ignore the tail of the RP2040's repeated packet burst. Its bounded
    // transport retry begins after this holdoff and may retry the same token.
    portEXIT_CRITICAL(&stateMux);
    return false;
  }
  if (btOutputForgetRequested) {
    if (allBonds && !btOutputForgetAllBonds) {
      btOutputForgetAllBonds = true;
      btOutputForgetSucceededAllBonds = false;
      btOutputForgetPendingPublished = token == 0;
      btOutputForgetPendingWireCopies =
          token == 0 ? kPersistencePendingWireCopies : 0;
      if (sonyAssociationPending) {
        setPersistenceResultLocked(
            ESP32_SPI_PERSISTENCE_OPERATION_SONY_ASSOCIATION,
            pendingSonyAssociation.sequence,
            ESP32_SPI_PERSISTENCE_STATUS_FAILED);
      }
      pendingSonyAssociation = {};
      sonyAssociationPending = false;
      sonyAssociationPendingPublished = false;
      sonyAssociationAttempts = 0;
      sonyAssociationNextAttemptMs = 0;
      if (token != 0) {
        btOutputForgetToken = token;
        setPersistenceResultLocked(
            ESP32_SPI_PERSISTENCE_OPERATION_BT_OUTPUT_FORGET,
            token, ESP32_SPI_PERSISTENCE_STATUS_PENDING);
      }
      portEXIT_CRITICAL(&stateMux);
      return true;
    }
    if (btOutputForgetToken == 0 && token != 0) {
      // FORGET_BONDS starts a best-effort token-0 erase so pre-SPI boot repair
      // remains possible. Factory Reset follows it with a tokenized request;
      // attach that token to the in-flight erase instead of consuming flash a
      // second time, then publish the same durable terminal result to RP2040.
      btOutputForgetToken = token;
      btOutputForgetPendingPublished = false;
      btOutputForgetPendingWireCopies = 0;
      btOutputForgetSucceededAtMs = 0;
      setPersistenceResultLocked(
          ESP32_SPI_PERSISTENCE_OPERATION_BT_OUTPUT_FORGET,
          token, ESP32_SPI_PERSISTENCE_STATUS_PENDING);
      portEXIT_CRITICAL(&stateMux);
      return true;
    }
    const bool duplicate = btOutputForgetToken == token || token == 0;
    portEXIT_CRITICAL(&stateMux);
    return duplicate;
  }
  btOutputForgetRequested = true;
  btOutputForgetAllBonds = allBonds;
  btOutputForgetPendingPublished = token == 0;
  btOutputForgetToken = token;
  btOutputForgetAttempts = 0;
  btOutputForgetPendingWireCopies =
      token == 0 ? kPersistencePendingWireCopies : 0;
  btOutputForgetNextAttemptMs = 0;
  btOutputForgetFailedAtMs = 0;
  btOutputForgetSucceededAtMs = 0;
  btOutputForgetSucceededAllBonds = false;
  if (allBonds) {
    if (sonyAssociationPending) {
      setPersistenceResultLocked(
          ESP32_SPI_PERSISTENCE_OPERATION_SONY_ASSOCIATION,
          pendingSonyAssociation.sequence,
          ESP32_SPI_PERSISTENCE_STATUS_FAILED);
    }
    pendingSonyAssociation = {};
    sonyAssociationPending = false;
    sonyAssociationPendingPublished = false;
    sonyAssociationAttempts = 0;
    sonyAssociationNextAttemptMs = 0;
  }
  if (token != 0) {
    setPersistenceResultLocked(
        ESP32_SPI_PERSISTENCE_OPERATION_BT_OUTPUT_FORGET,
        token, ESP32_SPI_PERSISTENCE_STATUS_PENDING);
  }
  portEXIT_CRITICAL(&stateMux);
  return true;
}

bool reflex_bt_esp32_request_wifi_forget(
    uint8_t token, bool* execute) {
  if (execute == nullptr || token == 0 ||
      token > ESP32_SPI_PERSISTENCE_TOKEN_MAX) {
    return false;
  }
  *execute = false;
  const uint32_t currentMs = nowMs();
  portENTER_CRITICAL(&stateMux);
  if (wifiForgetPending) {
    const bool duplicate = wifiForgetToken == token;
    portEXIT_CRITICAL(&stateMux);
    return duplicate;
  }
  if (persistenceResult.sequence == token &&
      esp32SpiPersistenceOperation(persistenceResult.operation_status) ==
          ESP32_SPI_PERSISTENCE_OPERATION_WIFI_FORGET &&
      esp32SpiPersistenceStatus(persistenceResult.operation_status) ==
          ESP32_SPI_PERSISTENCE_STATUS_SUCCESS &&
      static_cast<uint32_t>(currentMs - wifiForgetSucceededAtMs) <
          kPersistenceSuccessReplayWindowMs) {
    portEXIT_CRITICAL(&stateMux);
    return true;
  }
  if (persistenceResult.sequence == token &&
      esp32SpiPersistenceOperation(persistenceResult.operation_status) ==
          ESP32_SPI_PERSISTENCE_OPERATION_WIFI_FORGET &&
      esp32SpiPersistenceStatus(persistenceResult.operation_status) ==
          ESP32_SPI_PERSISTENCE_STATUS_FAILED &&
      static_cast<uint32_t>(currentMs - wifiForgetFailedAtMs) <
          kPersistenceReplayHoldoffMs) {
    portEXIT_CRITICAL(&stateMux);
    return false;
  }
  if (btOutputForgetRequested || sonyAssociationPending) {
    portEXIT_CRITICAL(&stateMux);
    return false;
  }
  wifiForgetPending = true;
  wifiForgetPendingPublished = false;
  wifiForgetExecutionIssued = false;
  wifiForgetToken = token;
  wifiForgetPendingWireCopies = 0;
  wifiForgetFailedAtMs = 0;
  wifiForgetSucceededAtMs = 0;
  setPersistenceResultLocked(
      ESP32_SPI_PERSISTENCE_OPERATION_WIFI_FORGET,
      token, ESP32_SPI_PERSISTENCE_STATUS_PENDING);
  portEXIT_CRITICAL(&stateMux);
  return true;
}

bool reflex_bt_esp32_take_wifi_forget_execute(uint8_t* token) {
  if (token == nullptr) return false;
  *token = 0;
  portENTER_CRITICAL(&stateMux);
  if (!wifiForgetPending || !wifiForgetPendingPublished ||
      wifiForgetExecutionIssued) {
    portEXIT_CRITICAL(&stateMux);
    return false;
  }
  wifiForgetExecutionIssued = true;
  *token = wifiForgetToken;
  portEXIT_CRITICAL(&stateMux);
  return *token != 0;
}

void reflex_bt_esp32_complete_wifi_forget(
    uint8_t token, bool success) {
  const uint32_t currentMs = nowMs();
  portENTER_CRITICAL(&stateMux);
  if (!wifiForgetPending || token == 0 || wifiForgetToken != token) {
    portEXIT_CRITICAL(&stateMux);
    return;
  }
  wifiForgetPending = false;
  wifiForgetPendingPublished = false;
  wifiForgetExecutionIssued = false;
  wifiForgetFailedAtMs = success ? 0 : currentMs;
  wifiForgetSucceededAtMs = success ? currentMs : 0;
  setPersistenceResultLocked(
      ESP32_SPI_PERSISTENCE_OPERATION_WIFI_FORGET, token,
      success ? ESP32_SPI_PERSISTENCE_STATUS_SUCCESS
              : ESP32_SPI_PERSISTENCE_STATUS_FAILED);
  portEXIT_CRITICAL(&stateMux);
}

bool reflex_bt_esp32_output_enabled() {
  return adapt_bt_output_enabled();
}

bool reflex_bt_esp32_queue_sony_association(
    const Esp32SpiSonyAssociationPacket& association) {
  if (association.magic != ESP32_SPI_SONY_ASSOCIATION_MAGIC ||
      association.version != ESP32_SPI_BRIDGE_VERSION ||
      association.console <= ESP32_SPI_SONY_ASSOCIATION_NONE ||
      association.console >= ESP32_SPI_SONY_ASSOCIATION_COUNT ||
      (association.flags &
       ~ESP32_SPI_SONY_ASSOCIATION_HAS_LINK_KEY) != 0) {
    return false;
  }
  portENTER_CRITICAL(&stateMux);
  if (wifiForgetPending || btOutputForgetRequested) {
    // An all-bonds operation owns this store until its terminal result. This
    // also rejects an association overlay that shared the original SPI
    // transaction with FORGET_BONDS.
    portEXIT_CRITICAL(&stateMux);
    return false;
  }
  if (sonyAssociationPending) {
    const bool duplicate =
        sameSonyAssociationPayload(pendingSonyAssociation, association);
    portEXIT_CRITICAL(&stateMux);
    return duplicate;
  }
  if (lastStoredSonyAssociationValid &&
      sameSonyAssociationPayload(lastStoredSonyAssociation, association) &&
      persistenceResult.sequence == association.sequence &&
      esp32SpiPersistenceOperation(persistenceResult.operation_status) ==
          ESP32_SPI_PERSISTENCE_OPERATION_SONY_ASSOCIATION &&
      esp32SpiPersistenceStatus(persistenceResult.operation_status) ==
          ESP32_SPI_PERSISTENCE_STATUS_SUCCESS &&
      static_cast<uint32_t>(nowMs() - sonyAssociationSucceededAtMs) <
          kPersistenceSuccessReplayWindowMs) {
    // Replay the retained terminal ACK without consuming flash a second time.
    portEXIT_CRITICAL(&stateMux);
    return true;
  }
  if (persistenceResult.sequence == association.sequence &&
      esp32SpiPersistenceOperation(persistenceResult.operation_status) ==
          ESP32_SPI_PERSISTENCE_OPERATION_SONY_ASSOCIATION &&
      esp32SpiPersistenceStatus(persistenceResult.operation_status) ==
          ESP32_SPI_PERSISTENCE_STATUS_FAILED &&
      static_cast<uint32_t>(nowMs() - sonyAssociationFailedAtMs) <
          kPersistenceReplayHoldoffMs) {
    portEXIT_CRITICAL(&stateMux);
    return false;
  }
  pendingSonyAssociation = association;
  sonyAssociationPending = true;
  sonyAssociationPendingPublished = false;
  sonyAssociationAttempts = 0;
  sonyAssociationNextAttemptMs = 0;
  sonyAssociationPendingWireCopies = 0;
  sonyAssociationFailedAtMs = 0;
  sonyAssociationSucceededAtMs = 0;
  setPersistenceResultLocked(
      ESP32_SPI_PERSISTENCE_OPERATION_SONY_ASSOCIATION,
      association.sequence, ESP32_SPI_PERSISTENCE_STATUS_PENDING);
  portEXIT_CRITICAL(&stateMux);
  return true;
}

void reflex_bt_esp32_copy_persistence_result(
    Esp32SpiPersistenceResult& result) {
  portENTER_CRITICAL(&stateMux);
  result = persistenceResult;
  portEXIT_CRITICAL(&stateMux);
}

void reflex_bt_esp32_mark_persistence_published(
    uint8_t operation, uint8_t sequence, uint8_t status) {
  if (sequence == 0 ||
      status != ESP32_SPI_PERSISTENCE_STATUS_PENDING) return;
  portENTER_CRITICAL(&stateMux);
  if (operation ==
          ESP32_SPI_PERSISTENCE_OPERATION_BT_OUTPUT_FORGET &&
      btOutputForgetRequested && btOutputForgetToken == sequence) {
    if (btOutputForgetPendingWireCopies <
        kPersistencePendingWireCopies) {
      ++btOutputForgetPendingWireCopies;
    }
    btOutputForgetPendingPublished =
        btOutputForgetPendingWireCopies >= kPersistencePendingWireCopies;
  } else if (operation ==
                 ESP32_SPI_PERSISTENCE_OPERATION_WIFI_FORGET &&
             wifiForgetPending && wifiForgetToken == sequence) {
    if (wifiForgetPendingWireCopies <
        kPersistencePendingWireCopies) {
      ++wifiForgetPendingWireCopies;
    }
    wifiForgetPendingPublished =
        wifiForgetPendingWireCopies >= kPersistencePendingWireCopies;
  } else if (operation ==
                 ESP32_SPI_PERSISTENCE_OPERATION_SONY_ASSOCIATION &&
             sonyAssociationPending &&
             pendingSonyAssociation.sequence == sequence) {
    if (sonyAssociationPendingWireCopies <
        kPersistencePendingWireCopies) {
      ++sonyAssociationPendingWireCopies;
    }
    sonyAssociationPendingPublished =
        sonyAssociationPendingWireCopies >=
            kPersistencePendingWireCopies;
  }
  portEXIT_CRITICAL(&stateMux);
}

void reflex_bt_esp32_set_output_frame(
    const Esp32SpiBtOutputFrame& frame) {
  adapt_bt_output_set_frame(&frame);
}

void reflex_bt_esp32_copy_output_status(
    Esp32SpiBtOutputStatus& status) {
  adapt_bt_output_copy_status(&status);
  Esp32SpiPersistenceResult result = {};
  reflex_bt_esp32_copy_persistence_result(result);
  status.reserved |= ESP32_SPI_BT_OUTPUT_STATUS_CAP_PERSISTENCE_RESULT;
  const uint8_t operation =
      esp32SpiPersistenceOperation(result.operation_status);
  if (operation == ESP32_SPI_PERSISTENCE_OPERATION_BT_OUTPUT_FORGET ||
      operation == ESP32_SPI_PERSISTENCE_OPERATION_WIFI_FORGET) {
    status.reserved = esp32SpiBtOutputPersistenceReserved(
        status.reserved, operation, result.sequence,
        esp32SpiPersistenceStatus(result.operation_status));
  }
}
void reflex_bt_esp32_copy_output_diagnostics(
    Esp32SpiBtOutputDiagnostics& diagnostics) {
  adapt_bt_output_copy_diagnostics(&diagnostics);
}

void reflex_bt_esp32_copy_output_radio_diagnostics(
    Esp32SpiBtOutputRadioDiagnostics& diagnostics) {
  adapt_bt_output_copy_radio_diagnostics(&diagnostics);
}


void reflex_bt_esp32_set_feedback(
    uint8_t sourceSlot,
    const Esp32SpiControlPacket& feedback) {
  if (sourceSlot >= kMaxPlayers) return;
  portENTER_CRITICAL(&stateMux);
  const int deviceId = slotToDevice[sourceSlot];
  if (deviceId >= 0) {
    pendingFeedback[deviceId] = feedback;
    pendingFeedbackValid[deviceId] = true;
  }
  portEXIT_CRITICAL(&stateMux);
  if (deviceId >= 0) {
    flushPendingFeedback(static_cast<uint8_t>(deviceId));
  }
}

uint8_t reflex_bt_esp32_bond_snapshot(uint8_t index, uint8_t addr[6]) {
  const uint8_t count = bt_host_bond_count();
  if (addr != nullptr) memset(addr, 0, 6);
  if (index < count && addr != nullptr) {
    uint8_t nativeAddress[6] = {};
    bool isLe = false;
    if (bt_host_bond_get(index, nativeAddress, &isLe)) {
      (void)isLe;
      reverseAddress(nativeAddress, addr);
    }
  }
  return count > ESP32_SPI_BRIDGE_MAX_BONDS
      ? ESP32_SPI_BRIDGE_MAX_BONDS
      : count;
}

bool reflex_bt_esp32_forget_bond(uint8_t index) {
  if (index >= ESP32_SPI_BRIDGE_MAX_BONDS) return false;
  portENTER_CRITICAL(&stateMux);
  if (btOutputForgetRequested && btOutputForgetAllBonds) {
    portEXIT_CRITICAL(&stateMux);
    return false;
  }
  if (pendingForgetBondIndex >= 0) {
    const bool duplicate =
        pendingForgetBondIndex == static_cast<int16_t>(index);
    portEXIT_CRITICAL(&stateMux);
    return duplicate;
  }
  if (lastForgottenBondIndex == static_cast<int16_t>(index) &&
      static_cast<uint32_t>(nowMs() - lastForgottenBondAtMs) <
          kPersistenceReplayHoldoffMs) {
    portEXIT_CRITICAL(&stateMux);
    return true;
  }
  pendingForgetBondIndex = index;
  pendingForgetBondAttempts = 0;
  pendingForgetBondNextAttemptMs = 0;
  portEXIT_CRITICAL(&stateMux);
  return true;
}

bool reflex_bt_esp32_take_bond_snapshot_refresh() {
  portENTER_CRITICAL(&stateMux);
  const bool refresh = bondSnapshotRefreshPending;
  bondSnapshotRefreshPending = false;
  portEXIT_CRITICAL(&stateMux);
  return refresh;
}

void reflex_bt_esp32_set_sleep_minutes(uint8_t minutes) {
  // Only the SPI task writes this value. Identical heartbeats must not
  // restart the timers or contend with the input path.
  if (minutes == sleepMinutes) return;
  portENTER_CRITICAL(&stateMux);
  sleepMinutes = minutes;
  const uint32_t now = nowMs();
  for (auto& timer : padIdle) timer.lastActivityMs = now;
  portEXIT_CRITICAL(&stateMux);
}

void reflex_bt_esp32_disconnect_pad(uint8_t slot,
                                   const uint8_t address[6], uint16_t token) {
  if (slot >= kMaxPlayers || token == 0 || !addressValid(address)) return;
  portENTER_CRITICAL(&stateMux);
  const uint32_t currentMs = nowMs();
  auto& request = padDisconnectRequests[slot];
  if (request.token == token && memcmp(request.address, address, 6) == 0 &&
      static_cast<uint32_t>(currentMs - request.receivedMs) <
          kPadDisconnectReplayMs) {
    portEXIT_CRITICAL(&stateMux);
    return;
  }

  queuePadDisconnectLocked(slot, address, token, currentMs);
  portEXIT_CRITICAL(&stateMux);
}

bool reflex_bt_esp32_reconnect_bond(uint8_t index) {
  uint8_t address[6] = {};
  bool isLe = false;
  if (!bt_host_bond_get(index, address, &isLe)) return false;
  (void)isLe;
  const bool outputEnabled = adapt_bt_output_enabled();
  portENTER_CRITICAL(&stateMux);
  if (pendingReconnectBondIndex >= 0) {
    const bool sameRequest =
        pendingReconnectBondIndex == static_cast<int16_t>(index);
    portEXIT_CRITICAL(&stateMux);
    return sameRequest;
  }
  const bool blocked =
      outputEnabled || btOutputRequested || btOutputDisconnectIssued ||
      btOutputPersonaRestartRequested || pairingEnabled ||
      ds3PairingStartedMs != 0 ||
      (btInputSuspendRequested && !btInputIdleSuspendRequested);
  if (blocked) {
    portEXIT_CRITICAL(&stateMux);
    return false;
  }
  revokeIdleSuspendLocked();
  pendingReconnectBondIndex = index;
  reconnectStartedMs = 0;
  portEXIT_CRITICAL(&stateMux);
  return true;
}

ReflexBtEsp32Status reflex_bt_esp32_status() {
  uint8_t nativeAddress[6] = {};
  bool localAddressValid = bt_hci_get_local_addr(nativeAddress);
  if (!localAddressValid) {
    uint8_t publicAddress[6] = {};
    if (esp_read_mac(publicAddress, ESP_MAC_BT) == ESP_OK) {
      reverseAddress(publicAddress, nativeAddress);
      localAddressValid = true;
    }
  }
  const bool outputEnabled = adapt_bt_output_enabled();
  portENTER_CRITICAL(&stateMux);
  ReflexBtEsp32Status result = bridgeStatus;
  result.ready =
      bridgeStatus.phase == 1 && localAddressValid &&
      bt_hci_config_ready();
  result.vhci_send_available = result.ready;
  result.pairing_enabled = pairingEnabled;
  result.ds3_pairing_armed = ds3PairingStartedMs != 0;
  result.scanning = bt_hci_get_inquiry() != 0;
  result.input_suspended = bt_hci_input_suspended();
  result.input_suspend_transitioning =
      btInputSuspendRequested != bt_hci_input_suspend_requested() ||
      bt_hci_input_suspend_transitioning();
  result.output_transitioning =
      btOutputDisconnectIssued || btOutputRequested != outputEnabled;
  result.bd_addr_valid = localAddressValid;
  if (localAddressValid) reverseAddress(nativeAddress, result.bd_addr);
  result.candidate_count = bt_host_bond_count();
  result.reconnect_pending =
      pendingReconnectBondIndex >= 0 || reconnectStartedMs != 0;
  portEXIT_CRITICAL(&stateMux);
  return result;
}

void reflex_bt_esp32_copy_pads(Esp32SpiBridgePadPacket* output,
                               uint8_t maxPlayers) {
  if (output == nullptr) return;
  const uint8_t count = maxPlayers < kMaxPlayers ? maxPlayers : kMaxPlayers;
  portENTER_CRITICAL(&stateMux);
  memcpy(output, pads, count * sizeof(pads[0]));
  portEXIT_CRITICAL(&stateMux);
}
