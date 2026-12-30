#include "../../product_config.h"

#include "modern2usb_analog_feature.h"

#ifdef ADAPT_CAP_USB_INPUT_ANALOG_PROFILES

#include <Arduino.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>

#include "../../core/controller_frame_state.h"
#include "../../core/controller_selection_state.h"
#include "../../core/controller_settings_state.h"
#include "../../core/device_runtime_state.h"
#ifdef ENABLE_INPUT_ESP32_SPI
  #include "../../input/esp32_spi/Input_Esp32Spi.h"
  #include "../../input/esp32_spi/esp32_spi_protocol.h"
#endif
#include "../../input/usb_bt_composite/Input_UsbBt.h"
#include "../../input/usb_host/input_usb/input_usb.h"
#include "../../menu/menu_bridge.h"
#include "../../menu/menu_helpers.h"
#include "../../menu/menu_ui_state.h"
#include "../../platform/display_runtime_state.h"

namespace {

constexpr uint8_t kAnalogPlayerCount = 4;
static_assert(kAnalogPlayerCount <= MAX_USB_OUT,
              "MODERN2USB analog players must fit the neutral-frame array");
constexpr uint32_t kDefaultCenterDurationMs = 3000;
constexpr uint32_t kDefaultRangeDurationMs = 8000;
constexpr uint32_t kMinimumMeasureDurationMs = 1000;
constexpr uint32_t kMaximumMeasureDurationMs = 15000;
constexpr uint32_t kMeasureSampleIntervalMs = 4;
constexpr uint16_t kMinimumCenterSamples = 64;
constexpr int16_t kCenterCaptureLimit =
    static_cast<int16_t>((MODERN2USB_ANALOG_FULL_SCALE * 20u) / 100u);
constexpr int16_t kMinimumRangeTravel =
    static_cast<int16_t>((MODERN2USB_ANALOG_FULL_SCALE * 25u) / 100u);

struct ControllerIdentity {
  bool valid;
  Modern2UsbAnalogProfileKey key;
  Modern2UsbAnalogControllerFamily family;
  uint16_t vid;
  uint16_t pid;
  uint8_t sourceSlot;
};

struct RuntimeSlot {
  bool attached;
  bool saved;
  Modern2UsbAnalogProfile profile;
  Modern2UsbAnalogMeasurePhase phase;
  Modern2UsbAnalogMeasureResult result;
  uint8_t axisMask;
  uint16_t samples[MODERN2USB_ANALOG_STICK_COUNT];
  int64_t sum[MODERN2USB_ANALOG_AXIS_COUNT];
  int16_t sampleMin[MODERN2USB_ANALOG_AXIS_COUNT];
  int16_t sampleMax[MODERN2USB_ANALOG_AXIS_COUNT];
  int16_t raw[MODERN2USB_ANALOG_AXIS_COUNT];
  int16_t output[MODERN2USB_ANALOG_AXIS_COUNT];
  uint32_t noisePpm[MODERN2USB_ANALOG_STICK_COUNT];
  uint32_t startedMs;
  uint32_t durationMs;
  uint32_t lastSampleMs;
};

RuntimeSlot g_slots[MAX_USB_OUT]{};
bool g_testScreenInitialized = false;
uint8_t g_testPlayer = 0;

uint32_t fnv1aAppend(uint32_t hash, const void* bytes, size_t length) {
  const uint8_t* data = static_cast<const uint8_t*>(bytes);
  for (size_t index = 0; index < length; ++index) {
    hash ^= data[index];
    hash *= 16777619u;
  }
  return hash;
}

bool bytesNonzero(const uint8_t* bytes, size_t length) {
  for (size_t index = 0; index < length; ++index) {
    if (bytes[index] != 0) return true;
  }
  return false;
}

Modern2UsbAnalogControllerFamily usbFamily(const usb_input_device_t& device) {
  if (device.vid == 0x057E && device.pid == 0x2069) {
    return MODERN2USB_ANALOG_FAMILY_SWITCH2;
  }
  switch (device.report.CONFIG.DEVICE_TYPE) {
    case DEVICE_TYPE_PS3: return MODERN2USB_ANALOG_FAMILY_DUALSHOCK3;
    case DEVICE_TYPE_PS4: return MODERN2USB_ANALOG_FAMILY_DUALSHOCK4;
    case DEVICE_TYPE_PS5: return MODERN2USB_ANALOG_FAMILY_DUALSENSE;
    case DEVICE_TYPE_SWITCH: return MODERN2USB_ANALOG_FAMILY_SWITCH;
    case DEVICE_TYPE_XINPUT:
    case DEVICE_TYPE_XID:
      return MODERN2USB_ANALOG_FAMILY_XBOX;
    case DEVICE_TYPE_8BITDO: return MODERN2USB_ANALOG_FAMILY_8BITDO;
    case DEVICE_TYPE_DUALSTICK: return MODERN2USB_ANALOG_FAMILY_GENERIC;
    default: return MODERN2USB_ANALOG_FAMILY_UNKNOWN;
  }
}

ControllerIdentity buildUsbIdentity(uint8_t sourceSlot) {
  ControllerIdentity identity{};
  usb_input_device_t* device = get_usb_device(sourceSlot);
  if (device == nullptr || !device->connected) return identity;

  identity.valid = true;
  identity.family = usbFamily(*device);
  identity.vid = device->vid;
  identity.pid = device->pid;
  identity.sourceSlot = sourceSlot;
  identity.key.family = identity.family;
  identity.key.transport = MODERN2USB_ANALOG_TRANSPORT_USB;
  uint32_t hash = 2166136261u;
  hash = fnv1aAppend(hash, &identity.key.transport,
                    sizeof(identity.key.transport));
  hash = fnv1aAppend(hash, &identity.key.family,
                    sizeof(identity.key.family));
  hash = fnv1aAppend(hash, &device->vid, sizeof(device->vid));
  hash = fnv1aAppend(hash, &device->pid, sizeof(device->pid));
  if (device->identity_valid &&
      bytesNonzero(device->identity_addr, sizeof(device->identity_addr))) {
    hash = fnv1aAppend(hash, device->identity_addr,
                      sizeof(device->identity_addr));
  }
  identity.key.fingerprint = hash;
  return identity;
}

#ifdef ENABLE_INPUT_ESP32_SPI
Modern2UsbAnalogControllerFamily bluetoothFamily(uint8_t type) {
  switch (type) {
    case ESP32_SPI_CONTROLLER_DUALSHOCK3:
      return MODERN2USB_ANALOG_FAMILY_DUALSHOCK3;
    case ESP32_SPI_CONTROLLER_DUALSHOCK4:
      return MODERN2USB_ANALOG_FAMILY_DUALSHOCK4;
    case ESP32_SPI_CONTROLLER_DUALSENSE:
      return MODERN2USB_ANALOG_FAMILY_DUALSENSE;
    case ESP32_SPI_CONTROLLER_SWITCH:
    case ESP32_SPI_CONTROLLER_SWITCH_JOYCON:
    case ESP32_SPI_CONTROLLER_SWITCH_NES:
    case ESP32_SPI_CONTROLLER_SWITCH_SNES:
    case ESP32_SPI_CONTROLLER_SWITCH_GENESIS:
      return MODERN2USB_ANALOG_FAMILY_SWITCH;
    case ESP32_SPI_CONTROLLER_SWITCH_N64:
      return MODERN2USB_ANALOG_FAMILY_8BITDO;
    case ESP32_SPI_CONTROLLER_SWITCH2:
      return MODERN2USB_ANALOG_FAMILY_SWITCH2;
    case ESP32_SPI_CONTROLLER_XBOX:
      return MODERN2USB_ANALOG_FAMILY_XBOX;
    case ESP32_SPI_CONTROLLER_WII_U_PRO:
      return MODERN2USB_ANALOG_FAMILY_WII_U_PRO;
    case ESP32_SPI_CONTROLLER_WII:
      return MODERN2USB_ANALOG_FAMILY_WII;
    case ESP32_SPI_CONTROLLER_GENERIC:
      return MODERN2USB_ANALOG_FAMILY_GENERIC;
    default:
      return MODERN2USB_ANALOG_FAMILY_UNKNOWN;
  }
}

ControllerIdentity buildBluetoothIdentity(uint8_t sourceSlot) {
  ControllerIdentity identity{};
  const Esp32SpiRuntimeStatus status = esp32SpiRuntimeStatus();
  if (sourceSlot >= ESP32_SPI_BRIDGE_MAX_PLAYERS ||
      (status.connected_mask & (1u << sourceSlot)) == 0) {
    return identity;
  }

  identity.valid = true;
  identity.family = bluetoothFamily(status.controller_type[sourceSlot]);
  identity.sourceSlot = sourceSlot;
  identity.key.family = identity.family;
  identity.key.transport = MODERN2USB_ANALOG_TRANSPORT_BLUETOOTH;
  uint32_t hash = 2166136261u;
  hash = fnv1aAppend(hash, &identity.key.transport,
                    sizeof(identity.key.transport));
  hash = fnv1aAppend(hash, &identity.key.family,
                    sizeof(identity.key.family));
  if (bytesNonzero(status.identity_addr[sourceSlot], 6)) {
    hash = fnv1aAppend(hash, status.identity_addr[sourceSlot], 6);
  } else {
    hash = fnv1aAppend(hash, &sourceSlot, sizeof(sourceSlot));
  }
  identity.key.fingerprint = hash;
  return identity;
}
#endif

ControllerIdentity resolveIdentity(uint8_t logicalPlayer,
                                   const controller_state_t& frame) {
  (void)frame;
#ifdef ENABLE_INPUT_USB_BT
  const UsbBtSlotOwner owner = usbBtLogicalPlayerOwner(logicalPlayer);
  if (owner.source == USB_BT_INPUT_USB) {
    return buildUsbIdentity(owner.source_slot);
  }
  if (owner.source == USB_BT_INPUT_BLUETOOTH) {
    return buildBluetoothIdentity(owner.source_slot);
  }
#endif

  // Diagnostic single-transport input modes do not publish composite owners.
  ControllerIdentity identity = buildUsbIdentity(logicalPlayer);
  if (identity.valid) return identity;
#ifdef ENABLE_INPUT_ESP32_SPI
  return buildBluetoothIdentity(logicalPlayer);
#else
  return ControllerIdentity{};
#endif
}

bool keyMatches(const Modern2UsbAnalogProfileKey& lhs,
                const Modern2UsbAnalogProfileKey& rhs) {
  return memcmp(&lhs, &rhs, sizeof(lhs)) == 0;
}

uint8_t frameAxisMask(const controller_state_t& frame,
                      Modern2UsbAnalogControllerFamily family) {
  uint8_t mask = 0;
  if (frame.HAS_ANALOG_STICK_MAIN || frame.LX != 0 || frame.LY != 0) {
    mask |= 0x03;
  }
  if (frame.HAS_ANALOG_STICK_AUX || frame.RX != 0 || frame.RY != 0) {
    mask |= 0x0C;
  }
  if (mask == 0) {
    switch (family) {
      case MODERN2USB_ANALOG_FAMILY_DUALSHOCK3:
      case MODERN2USB_ANALOG_FAMILY_DUALSHOCK4:
      case MODERN2USB_ANALOG_FAMILY_DUALSENSE:
      case MODERN2USB_ANALOG_FAMILY_SWITCH:
      case MODERN2USB_ANALOG_FAMILY_SWITCH2:
      case MODERN2USB_ANALOG_FAMILY_XBOX:
      case MODERN2USB_ANALOG_FAMILY_WII_U_PRO:
      case MODERN2USB_ANALOG_FAMILY_8BITDO:
        mask = 0x0F;
        break;
      default:
        break;
    }
  }
  return mask;
}

void initializeDefaultProfile(
    Modern2UsbAnalogProfile& profile,
    const Modern2UsbAnalogProfileKey& key) {
  memset(&profile, 0, sizeof(profile));
  profile.key = key;
  profile.flags = MODERN2USB_ANALOG_PROFILE_VALID;
  for (uint8_t axis = 0; axis < MODERN2USB_ANALOG_AXIS_COUNT; ++axis) {
    profile.minimum[axis] = INT16_MIN;
    profile.maximum[axis] = INT16_MAX;
  }
  profile.order = 0xFF;
}

void resetMeasurementAccumulators(RuntimeSlot& slot) {
  memset(slot.samples, 0, sizeof(slot.samples));
  memset(slot.sum, 0, sizeof(slot.sum));
  for (uint8_t axis = 0; axis < MODERN2USB_ANALOG_AXIS_COUNT; ++axis) {
    slot.sampleMin[axis] = INT16_MAX;
    slot.sampleMax[axis] = INT16_MIN;
  }
  slot.lastSampleMs = 0;
}

uint16_t axisSpanForNoise(const Modern2UsbAnalogProfile& profile,
                          uint8_t firstAxis) {
  uint16_t minimumSpan = UINT16_MAX;
  for (uint8_t axis = firstAxis; axis < firstAxis + 2; ++axis) {
    const int32_t negative =
        static_cast<int32_t>(profile.center[axis]) - profile.minimum[axis];
    const int32_t positive =
        static_cast<int32_t>(profile.maximum[axis]) - profile.center[axis];
    int32_t span = negative < positive ? negative : positive;
    if (span < 1) span = MODERN2USB_ANALOG_FULL_SCALE;
    if (span > UINT16_MAX) span = UINT16_MAX;
    if (static_cast<uint16_t>(span) < minimumSpan) {
      minimumSpan = static_cast<uint16_t>(span);
    }
  }
  return minimumSpan == UINT16_MAX
      ? MODERN2USB_ANALOG_FULL_SCALE : minimumSpan;
}

uint32_t profileNoisePpm(const Modern2UsbAnalogProfile& profile,
                         uint8_t stick) {
  const uint16_t span = axisSpanForNoise(profile, stick * 2);
  return modern2usbAnalogNoisePpm(profile.noise_peak[stick], span);
}

void attachSlot(uint8_t logicalPlayer,
                RuntimeSlot& slot,
                const ControllerIdentity& identity,
                const controller_state_t& frame) {
  (void)logicalPlayer;
  slot = {};
  slot.attached = true;
  slot.axisMask = frameAxisMask(frame, identity.family);
  slot.result = MODERN2USB_ANALOG_RESULT_NONE;
  if (modern2usbAnalogProfileFind(identity.key, slot.profile)) {
    slot.saved = true;
  } else {
    initializeDefaultProfile(slot.profile, identity.key);
  }
}

uint16_t radialNoise(const RuntimeSlot& slot, uint8_t stick) {
  const uint8_t xAxis = stick * 2;
  const uint8_t yAxis = xAxis + 1;
  const int32_t xDeviation = max(
      abs(static_cast<int32_t>(slot.sampleMin[xAxis]) -
          slot.profile.center[xAxis]),
      abs(static_cast<int32_t>(slot.sampleMax[xAxis]) -
          slot.profile.center[xAxis]));
  const int32_t yDeviation = max(
      abs(static_cast<int32_t>(slot.sampleMin[yAxis]) -
          slot.profile.center[yAxis]),
      abs(static_cast<int32_t>(slot.sampleMax[yAxis]) -
          slot.profile.center[yAxis]));
  const uint32_t radial = modern2usbAnalogIntegerSqrt(
      static_cast<uint64_t>(xDeviation) * xDeviation +
      static_cast<uint64_t>(yDeviation) * yDeviation);
  return radial > UINT16_MAX ? UINT16_MAX : static_cast<uint16_t>(radial);
}

bool stickWithinCenterCapture(const RuntimeSlot& slot, uint8_t stick) {
  const uint8_t xAxis = stick * 2;
  const uint8_t yAxis = xAxis + 1;
  const int32_t x = slot.raw[xAxis];
  const int32_t y = slot.raw[yAxis];
  return x >= -kCenterCaptureLimit && x <= kCenterCaptureLimit &&
         y >= -kCenterCaptureLimit && y <= kCenterCaptureLimit;
}

void collectCenterSample(RuntimeSlot& slot) {
  for (uint8_t stick = 0; stick < MODERN2USB_ANALOG_STICK_COUNT; ++stick) {
    const uint8_t stickMask = static_cast<uint8_t>(0x03u << (stick * 2));
    if ((slot.axisMask & stickMask) == 0 ||
        !stickWithinCenterCapture(slot, stick)) {
      continue;
    }
    ++slot.samples[stick];
    for (uint8_t axis = stick * 2; axis < stick * 2 + 2; ++axis) {
      slot.sum[axis] += slot.raw[axis];
      if (slot.raw[axis] < slot.sampleMin[axis]) {
        slot.sampleMin[axis] = slot.raw[axis];
      }
      if (slot.raw[axis] > slot.sampleMax[axis]) {
        slot.sampleMax[axis] = slot.raw[axis];
      }
    }
  }
}

void collectRangeSample(RuntimeSlot& slot) {
  for (uint8_t axis = 0; axis < MODERN2USB_ANALOG_AXIS_COUNT; ++axis) {
    if ((slot.axisMask & (1u << axis)) == 0) continue;
    if (slot.raw[axis] < slot.sampleMin[axis]) {
      slot.sampleMin[axis] = slot.raw[axis];
    }
    if (slot.raw[axis] > slot.sampleMax[axis]) {
      slot.sampleMax[axis] = slot.raw[axis];
    }
  }
}

bool finishCenterMeasurement(RuntimeSlot& slot) {
  bool any = false;
  for (uint8_t stick = 0; stick < MODERN2USB_ANALOG_STICK_COUNT; ++stick) {
    const uint8_t stickMask = static_cast<uint8_t>(0x03u << (stick * 2));
    if ((slot.axisMask & stickMask) == 0) continue;
    // Some controllers advertise a second stick but expose fixed placeholder
    // axes. Keep a valid centered stick instead of rejecting the whole
    // requested benchmark.
    if (slot.samples[stick] < kMinimumCenterSamples) continue;
    for (uint8_t axis = stick * 2; axis < stick * 2 + 2; ++axis) {
      slot.profile.center[axis] = static_cast<int16_t>(
          slot.sum[axis] / slot.samples[stick]);
    }
    slot.profile.noise_peak[stick] = radialNoise(slot, stick);
    any = true;
  }
  if (!any) return false;
  slot.profile.flags |= MODERN2USB_ANALOG_PROFILE_VALID |
                        MODERN2USB_ANALOG_PROFILE_CENTER_VALID;
  return modern2usbAnalogProfileUpsert(slot.profile);
}

bool finishRangeMeasurement(RuntimeSlot& slot) {
  bool any = false;
  for (uint8_t axis = 0; axis < MODERN2USB_ANALOG_AXIS_COUNT; ++axis) {
    if ((slot.axisMask & (1u << axis)) == 0) continue;
    const int32_t center = slot.profile.center[axis];
    const int32_t negativeTravel = center - slot.sampleMin[axis];
    const int32_t positiveTravel = slot.sampleMax[axis] - center;
    if (negativeTravel < kMinimumRangeTravel ||
        positiveTravel < kMinimumRangeTravel) {
      continue;
    }
    // Benchmark the actual observed endpoints. These values are telemetry and
    // are never used to rescale controller output.
    slot.profile.minimum[axis] = slot.sampleMin[axis];
    slot.profile.maximum[axis] = slot.sampleMax[axis];
    any = true;
  }
  if (!any) return false;
  slot.profile.flags |= MODERN2USB_ANALOG_PROFILE_VALID |
                        MODERN2USB_ANALOG_PROFILE_RANGE_VALID;
  return modern2usbAnalogProfileUpsert(slot.profile);
}

void serviceMeasurement(RuntimeSlot& slot) {
  if (slot.phase == MODERN2USB_ANALOG_MEASURE_IDLE) return;
  const uint32_t now = millis();
  if (slot.lastSampleMs == 0 ||
      now - slot.lastSampleMs >= kMeasureSampleIntervalMs) {
    slot.lastSampleMs = now;
    if (slot.phase == MODERN2USB_ANALOG_MEASURE_CENTER) {
      collectCenterSample(slot);
    } else {
      collectRangeSample(slot);
    }
  }

  if (now - slot.startedMs < slot.durationMs) return;
  const bool saved =
      slot.phase == MODERN2USB_ANALOG_MEASURE_CENTER
          ? finishCenterMeasurement(slot)
          : finishRangeMeasurement(slot);
  slot.phase = MODERN2USB_ANALOG_MEASURE_IDLE;
  slot.result = saved ? MODERN2USB_ANALOG_RESULT_SAVED
                      : MODERN2USB_ANALOG_RESULT_FAILED;
  slot.saved |= saved;
  forceMainDisplayRefresh();
}

uint8_t progressPercent(const RuntimeSlot& slot) {
  if (slot.phase == MODERN2USB_ANALOG_MEASURE_IDLE ||
      slot.durationMs == 0) {
    return 0;
  }
  const uint32_t elapsed = millis() - slot.startedMs;
  if (elapsed >= slot.durationMs) return 100;
  return static_cast<uint8_t>((elapsed * 100u) / slot.durationMs);
}

uint32_t boundedDuration(uint32_t requested, uint32_t fallback) {
  if (requested == 0) requested = fallback;
  if (requested < kMinimumMeasureDurationMs) {
    requested = kMinimumMeasureDurationMs;
  }
  if (requested > kMaximumMeasureDurationMs) {
    requested = kMaximumMeasureDurationMs;
  }
  return requested;
}

char upperAscii(char value) {
  return value >= 'a' && value <= 'z'
      ? static_cast<char>(value - ('a' - 'A')) : value;
}

char* skipSpaces(char* text) {
  while (*text == ' ' || *text == '\t') ++text;
  return text;
}

bool tokenEquals(const char* token, const char* expected) {
  size_t index = 0;
  while (expected[index] != '\0') {
    if (upperAscii(token[index]) != expected[index]) return false;
    ++index;
  }
  return token[index] == '\0' || token[index] == ' ' ||
         token[index] == '\t';
}

bool commandStartsWith(const char* command, const char* prefix,
                       char** remainder) {
  size_t index = 0;
  while (prefix[index] != '\0') {
    if (upperAscii(command[index]) != prefix[index]) return false;
    ++index;
  }
  if (command[index] != '\0' && command[index] != ' ' &&
      command[index] != '\t') {
    return false;
  }
  *remainder = skipSpaces(const_cast<char*>(command + index));
  return true;
}

char* nextToken(char*& text) {
  text = skipSpaces(text);
  if (*text == '\0') return nullptr;
  char* token = text;
  while (*text != '\0' && *text != ' ' && *text != '\t') ++text;
  if (*text != '\0') *text++ = '\0';
  return token;
}

int parsePlayerToken(const char* token) {
  if (token == nullptr) return -1;
  if ((upperAscii(token[0]) == 'A' && upperAscii(token[1]) == 'L' &&
       upperAscii(token[2]) == 'L' && token[3] == '\0')) {
    return -2;
  }
  if (upperAscii(token[0]) == 'P') ++token;
  if (token[0] < '1' || token[0] > '4' || token[1] != '\0') return -1;
  return token[0] - '1';
}

uint32_t parseDurationToken(const char* token) {
  if (token == nullptr) return 0;
  uint32_t value = 0;
  while (*token != '\0') {
    if (*token < '0' || *token > '9') return 0;
    value = value * 10u + static_cast<uint32_t>(*token - '0');
    ++token;
  }
  return value;
}

const char* phaseName(Modern2UsbAnalogMeasurePhase phase) {
  switch (phase) {
    case MODERN2USB_ANALOG_MEASURE_CENTER: return "CENTER";
    case MODERN2USB_ANALOG_MEASURE_RANGE: return "RANGE";
    case MODERN2USB_ANALOG_MEASURE_IDLE:
    default:
      return "IDLE";
  }
}

const char* resultName(Modern2UsbAnalogMeasureResult result) {
  switch (result) {
    case MODERN2USB_ANALOG_RESULT_RUNNING: return "RUNNING";
    case MODERN2USB_ANALOG_RESULT_SAVED: return "SAVED";
    case MODERN2USB_ANALOG_RESULT_FAILED: return "FAILED";
    case MODERN2USB_ANALOG_RESULT_CANCELED: return "CANCELED";
    case MODERN2USB_ANALOG_RESULT_NONE:
    default:
      return "NONE";
  }
}

void printPlayerStatus(Print& out, uint8_t logicalPlayer) {
  Modern2UsbAnalogRuntimeSnapshot status{};
  modern2usbAnalogGetRuntimeSnapshot(logicalPlayer, status);
  out.print(F("ANALOG P="));
  out.print(logicalPlayer + 1);
  out.print(F(" CONN="));
  out.print(status.connected ? 1 : 0);
  out.print(F(" FAMILY="));
  out.print(modern2usbAnalogFamilyName(status.family));
  out.print(F(" SRC="));
  out.print(status.key.transport == MODERN2USB_ANALOG_TRANSPORT_USB
                ? "USB"
                : status.key.transport == MODERN2USB_ANALOG_TRANSPORT_BLUETOOTH
                      ? "BT" : "NONE");
  out.print(F(" KEY="));
  out.print(status.key.fingerprint, HEX);
  out.print(F(" SAVED="));
  out.print(status.profile_saved ? 1 : 0);
  out.print(F(" PHASE="));
  out.print(phaseName(status.phase));
  out.print(F(" RESULT="));
  out.print(resultName(status.result));
  out.print(F(" PROGRESS="));
  out.print(status.progress_percent);
  out.print(F(" SAMPLES="));
  out.print(status.sample_count[0]);
  out.print('/');
  out.print(status.sample_count[1]);
  out.print(F(" RAW="));
  for (uint8_t axis = 0; axis < MODERN2USB_ANALOG_AXIS_COUNT; ++axis) {
    if (axis) out.print(',');
    out.print(status.raw[axis]);
  }
  out.print(F(" CENTER="));
  for (uint8_t axis = 0; axis < MODERN2USB_ANALOG_AXIS_COUNT; ++axis) {
    if (axis) out.print(',');
    out.print(status.center[axis]);
  }
  out.print(F(" JITTER="));
  out.print(status.noise_peak[0]);
  out.print(',');
  out.print(status.noise_peak[1]);
  out.print(F(" JITTERPPM="));
  out.print(status.noise_ppm[0]);
  out.print(',');
  out.print(status.noise_ppm[1]);
  out.print(F(" RANGE="));
  for (uint8_t axis = 0; axis < MODERN2USB_ANALOG_AXIS_COUNT; ++axis) {
    if (axis) out.print(',');
    out.print(status.minimum[axis]);
    out.print(':');
    out.print(status.maximum[axis]);
  }
  out.print(F(" OUT="));
  for (uint8_t axis = 0; axis < MODERN2USB_ANALOG_AXIS_COUNT; ++axis) {
    if (axis) out.print(',');
    out.print(status.output[axis]);
  }
  out.println();
}

bool startForTarget(int target, Modern2UsbAnalogMeasurePhase phase,
                    uint32_t duration, Print& out) {
  uint8_t started = 0;
  for (uint8_t logical = 0; logical < kAnalogPlayerCount; ++logical) {
    if (target >= 0 && logical != static_cast<uint8_t>(target)) continue;
    if (modern2usbAnalogStartMeasurement(logical, phase, duration)) {
      ++started;
    }
  }
  if (started == 0) {
    out.println(F("ERR:ANALOG_NO_CONNECTED_TARGET"));
    return true;
  }
  out.print(F("OK:ANALOG_"));
  out.print(phase == MODERN2USB_ANALOG_MEASURE_CENTER ? "CENTER " : "RANGE ");
  out.print(started);
  out.println(F(" PLAYER(S)"));
  return true;
}

bool handleSerialCommand(const char* command, Print& out) {
  char* remainder = nullptr;
  if (!commandStartsWith(command, "ANALOG", &remainder)) return false;

  char buffer[64]{};
  strncpy(buffer, remainder, sizeof(buffer) - 1);
  char* cursor = buffer;
  char* action = nextToken(cursor);
  if (action == nullptr || tokenEquals(action, "STATUS")) {
    for (uint8_t logical = 0; logical < kAnalogPlayerCount; ++logical) {
      printPlayerStatus(out, logical);
    }
    return true;
  }
  if (tokenEquals(action, "HELP")) {
    out.println(F("ANALOG STATUS"));
    out.println(F("ANALOG CENTER <P1-P4|ALL> [1000-15000ms]"));
    out.println(F("ANALOG RANGE <P1-P4|ALL> [1000-15000ms]"));
    out.println(F("ANALOG CANCEL <P1-P4|ALL>"));
    out.println(F("ANALOG RESET <P1-P4> CONFIRM"));
    out.println(F("ANALOG CLEAR CONFIRM"));
    return true;
  }
  if (tokenEquals(action, "CENTER") || tokenEquals(action, "RANGE")) {
    const int target = parsePlayerToken(nextToken(cursor));
    if (target == -1) {
      out.println(F("ERR:ANALOG_BAD_PLAYER"));
      return true;
    }
    const Modern2UsbAnalogMeasurePhase phase =
        tokenEquals(action, "CENTER")
            ? MODERN2USB_ANALOG_MEASURE_CENTER
            : MODERN2USB_ANALOG_MEASURE_RANGE;
    const uint32_t fallback =
        phase == MODERN2USB_ANALOG_MEASURE_CENTER
            ? kDefaultCenterDurationMs : kDefaultRangeDurationMs;
    const uint32_t duration =
        boundedDuration(parseDurationToken(nextToken(cursor)), fallback);
    return startForTarget(target, phase, duration, out);
  }
  if (tokenEquals(action, "CANCEL")) {
    const int target = parsePlayerToken(nextToken(cursor));
    if (target == -1) {
      out.println(F("ERR:ANALOG_BAD_PLAYER"));
      return true;
    }
    for (uint8_t logical = 0; logical < kAnalogPlayerCount; ++logical) {
      if (target < 0 || logical == static_cast<uint8_t>(target)) {
        modern2usbAnalogCancelMeasurement(logical);
      }
    }
    out.println(F("OK:ANALOG_CANCELED"));
    return true;
  }
  if (tokenEquals(action, "RESET")) {
    const int target = parsePlayerToken(nextToken(cursor));
    char* confirmation = nextToken(cursor);
    if (confirmation == nullptr || !tokenEquals(confirmation, "CONFIRM") ||
        nextToken(cursor) != nullptr) {
      out.println(F("ERR:CONFIRM_REQUIRED"));
      return true;
    }
    if (target < 0 || !modern2usbAnalogResetPlayerProfile(target)) {
      out.println(F("ERR:ANALOG_RESET_TARGET"));
    } else {
      out.println(F("OK:ANALOG_PROFILE_RESET"));
    }
    return true;
  }
  if (tokenEquals(action, "CLEAR")) {
    char* confirmation = nextToken(cursor);
    if (confirmation == nullptr || !tokenEquals(confirmation, "CONFIRM") ||
        nextToken(cursor) != nullptr) {
      out.println(F("ERR:CONFIRM_REQUIRED"));
      return true;
    }
    modern2usbAnalogClearAllProfiles();
    out.println(F("OK:ANALOG_PROFILES_CLEARED"));
    return true;
  }
  out.println(F("ERR:BAD_ANALOG_CMD"));
  return true;
}

void appendSerialHelp(Print& out) {
  out.print(F(",ANALOG STATUS,ANALOG CENTER <P1-P4|ALL> [MS],ANALOG RANGE <P1-P4|ALL> [MS],ANALOG RESET <P1-P4> CONFIRM,ANALOG CLEAR CONFIRM"));
}

void appendSerialState(Print& out) {
  for (uint8_t logical = 0; logical < kAnalogPlayerCount; ++logical) {
    if (g_slots[logical].attached) printPlayerStatus(out, logical);
  }
}

#ifdef USE_I2C_DISPLAY
uint8_t centeredColumn(const char* text) {
  const size_t width = strlen(text) * 6u;
  return width >= 128 ? 0 : static_cast<uint8_t>((128u - width) / 2u);
}

bool renderOledTransient() {
  uint8_t active = 0xFF;
  for (uint8_t logical = 0; logical < kAnalogPlayerCount; ++logical) {
    if (g_slots[logical].phase != MODERN2USB_ANALOG_MEASURE_IDLE) {
      active = logical;
      break;
    }
  }
  if (active == 0xFF) return false;

  const RuntimeSlot& slot = g_slots[active];
  char title[22]{};
  snprintf(title, sizeof(title), "%s P%u",
           slot.phase == MODERN2USB_ANALOG_MEASURE_CENTER
               ? "CENTER NOISE" : "STICK RANGE",
           active + 1);
  char progress[22]{};
  snprintf(progress, sizeof(progress), "%u%%", progressPercent(slot));
  display.clear();
  display.setContrast(display_contrast);
  display.setFont(System5x7);
  display.setRow(1);
  display.setCol(centeredColumn(title));
  display.print(title);
  display.set2X();
  display.setRow(3);
  display.setCol(static_cast<uint8_t>(
      (128u - strlen(progress) * 12u) / 2u));
  display.print(progress);
  display.set1X();
  display.setRow(7);
  const char* instruction =
      slot.phase == MODERN2USB_ANALOG_MEASURE_CENTER
          ? "Leave sticks centered" : "Rotate both sticks";
  display.setCol(centeredColumn(instruction));
  display.print(instruction);
  return true;
}
#endif

}  // namespace

void modern2usbAnalogProcessFrame(uint8_t logicalPlayer,
                               controller_state_t& frame) {
  if (logicalPlayer >= kAnalogPlayerCount) return;
  RuntimeSlot& slot = g_slots[logicalPlayer];
  if (!frame.connected) {
    slot = {};
    return;
  }

  const ControllerIdentity identity = resolveIdentity(logicalPlayer, frame);
  if (!identity.valid) return;
  if (!slot.attached || !keyMatches(slot.profile.key, identity.key)) {
    attachSlot(logicalPlayer, slot, identity, frame);
  }
  slot.axisMask |= frameAxisMask(frame, identity.family);
  if (slot.axisMask == 0) return;

  slot.raw[0] = frame.LX;
  slot.raw[1] = frame.LY;
  slot.raw[2] = frame.RX;
  slot.raw[3] = frame.RY;

  // Measurement is observational and manual. Saved center, range, and jitter
  // data never alter the decoded neutral frame.
  serviceMeasurement(slot);

  for (uint8_t axis = 0; axis < MODERN2USB_ANALOG_AXIS_COUNT; ++axis) {
    slot.output[axis] = slot.raw[axis];
  }
  for (uint8_t stick = 0; stick < MODERN2USB_ANALOG_STICK_COUNT; ++stick) {
    slot.noisePpm[stick] = profileNoisePpm(slot.profile, stick);
  }
}

bool modern2usbAnalogStartMeasurement(uint8_t logicalPlayer,
                                   Modern2UsbAnalogMeasurePhase phase,
                                   uint32_t durationMs) {
  if (logicalPlayer >= kAnalogPlayerCount ||
      phase == MODERN2USB_ANALOG_MEASURE_IDLE) {
    return false;
  }
  RuntimeSlot& slot = g_slots[logicalPlayer];
  if (!slot.attached || slot.axisMask == 0) return false;
  if (phase == MODERN2USB_ANALOG_MEASURE_RANGE &&
      (slot.profile.flags &
       MODERN2USB_ANALOG_PROFILE_CENTER_VALID) == 0) {
    return false;
  }
  slot.phase = phase;
  slot.result = MODERN2USB_ANALOG_RESULT_RUNNING;
  slot.startedMs = millis();
  slot.durationMs = boundedDuration(
      durationMs,
      phase == MODERN2USB_ANALOG_MEASURE_CENTER
          ? kDefaultCenterDurationMs : kDefaultRangeDurationMs);
  resetMeasurementAccumulators(slot);
  forceMainDisplayRefresh();
  return true;
}

void modern2usbAnalogCancelMeasurement(uint8_t logicalPlayer) {
  if (logicalPlayer >= kAnalogPlayerCount) return;
  RuntimeSlot& slot = g_slots[logicalPlayer];
  if (slot.phase != MODERN2USB_ANALOG_MEASURE_IDLE) {
    slot.phase = MODERN2USB_ANALOG_MEASURE_IDLE;
    slot.result = MODERN2USB_ANALOG_RESULT_CANCELED;
    forceMainDisplayRefresh();
  }
}

bool modern2usbAnalogGetRuntimeSnapshot(
    uint8_t logicalPlayer, Modern2UsbAnalogRuntimeSnapshot& snapshot) {
  snapshot = {};
  if (logicalPlayer >= kAnalogPlayerCount) return false;
  const RuntimeSlot& slot = g_slots[logicalPlayer];
  snapshot.connected = slot.attached;
  snapshot.profile_saved = slot.saved;
  snapshot.key = slot.profile.key;
  snapshot.family = static_cast<Modern2UsbAnalogControllerFamily>(
      slot.profile.key.family);
  snapshot.phase = slot.phase;
  snapshot.result = slot.result;
  snapshot.progress_percent = progressPercent(slot);
  snapshot.axis_mask = slot.axisMask;
  memcpy(snapshot.sample_count, slot.samples, sizeof(snapshot.sample_count));
  memcpy(snapshot.raw, slot.raw, sizeof(snapshot.raw));
  memcpy(snapshot.output, slot.output, sizeof(snapshot.output));
  memcpy(snapshot.center, slot.profile.center, sizeof(snapshot.center));
  memcpy(snapshot.minimum, slot.profile.minimum, sizeof(snapshot.minimum));
  memcpy(snapshot.maximum, slot.profile.maximum, sizeof(snapshot.maximum));
  memcpy(snapshot.noise_peak, slot.profile.noise_peak,
         sizeof(snapshot.noise_peak));
  memcpy(snapshot.noise_ppm, slot.noisePpm, sizeof(snapshot.noise_ppm));
  return slot.attached;
}

bool modern2usbAnalogResetPlayerProfile(uint8_t logicalPlayer) {
  if (logicalPlayer >= kAnalogPlayerCount ||
      !g_slots[logicalPlayer].attached) {
    return false;
  }
  RuntimeSlot& slot = g_slots[logicalPlayer];
  const Modern2UsbAnalogProfileKey key = slot.profile.key;
  if (!modern2usbAnalogProfileRemove(key)) return false;
  const uint8_t axisMask = slot.axisMask;
  initializeDefaultProfile(slot.profile, key);
  slot.saved = false;
  slot.axisMask = axisMask;
  slot.phase = MODERN2USB_ANALOG_MEASURE_IDLE;
  slot.result = MODERN2USB_ANALOG_RESULT_NONE;
  return true;
}

void modern2usbAnalogClearAllProfiles() {
  modern2usbAnalogProfilesClear();
  for (uint8_t logical = 0; logical < kAnalogPlayerCount; ++logical) {
    RuntimeSlot& slot = g_slots[logical];
    if (!slot.attached) continue;
    const Modern2UsbAnalogProfileKey key = slot.profile.key;
    const uint8_t axisMask = slot.axisMask;
    initializeDefaultProfile(slot.profile, key);
    slot.saved = false;
    slot.axisMask = axisMask;
    slot.phase = MODERN2USB_ANALOG_MEASURE_IDLE;
    slot.result = MODERN2USB_ANALOG_RESULT_NONE;
  }
}

void modern2usbAnalogRenderTestScreen(bool modeButtonJustPressed,
                                   bool navigateButtonJustPressed) {
#ifndef USE_I2C_DISPLAY
  (void)modeButtonJustPressed;
  (void)navigateButtonJustPressed;
  analogTestActive = false;
  analogTestInitialized = false;
#else
  if (modeButtonJustPressed) {
    analogTestActive = false;
    analogTestInitialized = false;
    g_testScreenInitialized = false;
    return;
  }
  if (!g_testScreenInitialized || !analogTestInitialized) {
    display.clear();
    g_testScreenInitialized = true;
    analogTestInitialized = true;
    g_testPlayer = selectedControllerPlayer();
  }
  if (navigateButtonJustPressed) {
    for (uint8_t offset = 1; offset <= kAnalogPlayerCount; ++offset) {
      const uint8_t candidate =
          static_cast<uint8_t>((g_testPlayer + offset) % kAnalogPlayerCount);
      Modern2UsbAnalogRuntimeSnapshot candidateStatus{};
      if (modern2usbAnalogGetRuntimeSnapshot(candidate, candidateStatus)) {
        g_testPlayer = candidate;
        setSelectedControllerPlayer(candidate);
        display.clear();
        break;
      }
    }
  }
  Modern2UsbAnalogRuntimeSnapshot status{};
  if (!modern2usbAnalogGetRuntimeSnapshot(g_testPlayer, status)) {
    for (uint8_t logical = 0; logical < kAnalogPlayerCount; ++logical) {
      if (modern2usbAnalogGetRuntimeSnapshot(logical, status)) {
        g_testPlayer = logical;
        setSelectedControllerPlayer(logical);
        break;
      }
    }
  }
  display.setFont(System5x7);
  printCenteredMenuTitle(display, "Analog Test");
  if (!status.connected) {
    display.setRow(3);
    display.setCol(0);
    display.print(F("Connect a controller    "));
    display.setRow(7);
    display.print(F("Right=Back              "));
    return;
  }
  display.setRow(1);
  display.setCol(0);
  display.print(F("P"));
  display.print(g_testPlayer + 1);
  display.print(' ');
  display.print(modern2usbAnalogFamilyName(status.family));
  display.print(status.profile_saved ? F(" measured    ") : F(" raw only    "));
  display.setRow(2);
  display.setCol(0);
  display.print(F("Raw L "));
  display.print(status.raw[0]);
  display.print(',');
  display.print(status.raw[1]);
  display.print(F("       "));
  display.setRow(3);
  display.setCol(0);
  display.print(F("Ctr L "));
  display.print(status.center[0]);
  display.print(',');
  display.print(status.center[1]);
  display.print(F("       "));
  display.setRow(4);
  display.setCol(0);
  display.print(F("Raw R "));
  display.print(status.raw[2]);
  display.print(',');
  display.print(status.raw[3]);
  display.print(F("       "));
  display.setRow(5);
  display.setCol(0);
  display.print(F("Ctr R "));
  display.print(status.center[2]);
  display.print(',');
  display.print(status.center[3]);
  display.print(F("       "));
  display.setRow(6);
  display.setCol(0);
  display.print(F("Jit "));
  display.print(status.noise_peak[0]);
  display.print('/');
  display.print(status.noise_peak[1]);
  display.print(F(" raw         "));
  display.setRow(7);
  display.setCol(0);
  display.print(F("Left=Next Right=Back    "));
#endif
}

const FeatureModule kModern2UsbAnalogFeatureModule = {
  "modern2usb-analog",
  nullptr,
  nullptr,
  handleSerialCommand,
  appendSerialHelp,
  appendSerialState,
#ifdef USE_I2C_DISPLAY
  renderOledTransient,
#else
  nullptr,
#endif
};

#else

void modern2usbAnalogProcessFrame(uint8_t, controller_state_t&) {}
bool modern2usbAnalogStartMeasurement(
    uint8_t, Modern2UsbAnalogMeasurePhase, uint32_t) {
  return false;
}
void modern2usbAnalogCancelMeasurement(uint8_t) {}
bool modern2usbAnalogGetRuntimeSnapshot(
    uint8_t, Modern2UsbAnalogRuntimeSnapshot&) {
  return false;
}
bool modern2usbAnalogResetPlayerProfile(uint8_t) { return false; }
void modern2usbAnalogClearAllProfiles() {}
void modern2usbAnalogRenderTestScreen(bool, bool) {}

const FeatureModule kModern2UsbAnalogFeatureModule = {
  "modern2usb-analog", nullptr, nullptr, nullptr, nullptr, nullptr, nullptr
};

#endif
