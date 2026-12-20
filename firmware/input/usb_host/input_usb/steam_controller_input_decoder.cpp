#include "steam_controller_input_decoder.h"

#include <limits.h>
#include <string.h>

namespace {

constexpr uint8_t kReportVersion = 0x01;
constexpr uint8_t kEventInputData = 0x01;
constexpr uint8_t kEventConnect = 0x03;
constexpr uint8_t kConnectStateDisconnected = 0x01;
constexpr uint8_t kConnectStateConnected = 0x02;

constexpr uint8_t kIdClearDigitalMappings = 0x81;
constexpr uint8_t kIdSetSettingsValues = 0x87;
constexpr uint8_t kSettingLeftTrackpadMode = 0x07;
constexpr uint8_t kSettingRightTrackpadMode = 0x08;
constexpr uint8_t kTrackpadModeNone = 0x07;

// Neutral extra-button bits consumed by copyDeviceReportToFrame():
// 0x08 -> GL (left grip), 0x10 -> GR (right grip).
constexpr uint8_t kReservedBtnLeftGrip = 0x08u;
constexpr uint8_t kReservedBtnRightGrip = 0x10u;

int16_t readLeInt16(const uint8_t* data, uint16_t offset) {
  const uint16_t raw = static_cast<uint16_t>(data[offset]) |
                       (static_cast<uint16_t>(data[offset + 1]) << 8);
  return static_cast<int16_t>(raw);
}

int16_t invertSignedAxis16(int16_t raw) {
  return raw == INT16_MIN ? INT16_MAX : static_cast<int16_t>(-raw);
}

uint16_t normalizeSignedTouchX(int16_t raw) {
  return static_cast<uint16_t>(static_cast<int32_t>(raw) + 32768);
}

uint16_t normalizeSignedTouchY(int16_t raw) {
  return static_cast<uint16_t>(32767 - static_cast<int32_t>(raw));
}

}  // namespace

bool inputusb_is_steam_controller_device(uint16_t vid, uint16_t pid) {
  return vid == kSteamControllerVid &&
         (pid == kSteamControllerWiredPid || pid == kSteamControllerDonglePid);
}

const char* inputusb_steam_controller_device_name(uint16_t vid, uint16_t pid) {
  return inputusb_is_steam_controller_device(vid, pid) ? "Steam Pad" : nullptr;
}

bool inputusb_steam_controller_next_lizard_feature(
    SteamControllerDecoderState& state,
    bool is_dongle,
    bool slot_connected,
    uint32_t now_ms,
    uint8_t out_feature[kSteamControllerFeatureReportLength]) {
  if (out_feature == nullptr) {
    return false;
  }

  if (state.lizard_phase >= 2) {
    const bool shouldRefresh = !is_dongle || slot_connected || !state.initial_lizard_sent;
    if (!shouldRefresh ||
        (state.initial_lizard_sent &&
         static_cast<uint32_t>(now_ms - state.last_lizard_refresh_ms) <
             kSteamControllerLizardRefreshMs)) {
      return false;
    }
    state.lizard_phase = 0;
  }

  memset(out_feature, 0, kSteamControllerFeatureReportLength);
  if (state.lizard_phase == 0) {
    out_feature[0] = kIdClearDigitalMappings;
    return true;
  }

  out_feature[0] = kIdSetSettingsValues;
  out_feature[1] = 0x06;  // 2 register writes x 3 bytes
  out_feature[2] = kSettingLeftTrackpadMode;
  out_feature[3] = kTrackpadModeNone;
  out_feature[4] = 0x00;
  out_feature[5] = kSettingRightTrackpadMode;
  out_feature[6] = kTrackpadModeNone;
  out_feature[7] = 0x00;
  return true;
}

void inputusb_steam_controller_note_lizard_submitted(
    SteamControllerDecoderState& state, uint32_t now_ms) {
  if (state.lizard_phase == 0) {
    state.lizard_phase = 1;
    return;
  }
  state.lizard_phase = 2;
  state.last_lizard_refresh_ms = now_ms;
  state.initial_lizard_sent = true;
}

SteamControllerReportResult inputusb_process_steam_controller_report(
    SteamControllerDecoderState& state,
    const uint8_t* report,
    uint16_t len,
    uint32_t now_ms,
    usb_input_report_t* out) {
  if (report == nullptr || len < 4 || report[0] != kReportVersion) {
    return STEAM_CONTROLLER_REPORT_IGNORED;
  }

  const uint8_t eventType = report[2];
  if (eventType == kEventConnect) {
    if (len < 5) {
      return STEAM_CONTROLLER_REPORT_IGNORED;
    }
    if (report[4] == kConnectStateDisconnected) {
      state.resetInput();
      return STEAM_CONTROLLER_REPORT_DISCONNECTED;
    }
    if (report[4] == kConnectStateConnected) {
      state.lizard_phase = 0;
      return STEAM_CONTROLLER_REPORT_CONNECTED;
    }
    return STEAM_CONTROLLER_REPORT_IGNORED;
  }

  if (out == nullptr || eventType != kEventInputData ||
      len < kSteamControllerMinInputReportLength) {
    return STEAM_CONTROLLER_REPORT_IGNORED;
  }

  usb_input_report_t decoded = {};
  const uint8_t b0 = report[8];
  const uint8_t b1 = report[9];
  const uint8_t b2 = report[10];

  decoded.A = (b0 & 0x80u) != 0;
  decoded.X = (b0 & 0x40u) != 0;
  decoded.B = (b0 & 0x20u) != 0;
  decoded.Y = (b0 & 0x10u) != 0;
  decoded.L1 = (b0 & 0x08u) != 0;
  decoded.R1 = (b0 & 0x04u) != 0;

  decoded.SELECT = (b1 & 0x10u) != 0;
  decoded.HOME = (b1 & 0x20u) != 0;
  decoded.START = (b1 & 0x40u) != 0;

  uint8_t reservedBtns = 0;
  if ((b1 & 0x80u) != 0) reservedBtns |= kReservedBtnLeftGrip;
  if ((b2 & 0x01u) != 0) reservedBtns |= kReservedBtnRightGrip;
  decoded.reserved_btns = reservedBtns;

  const bool rpadClick = (b2 & 0x04u) != 0;
  const bool lpadTouch = (b2 & 0x08u) != 0;
  const bool rpadTouch = (b2 & 0x10u) != 0;
  decoded.R3 = rpadClick ? 1 : 0;

  if (lpadTouch) {
    state.last_pad_touch_ms = now_ms;
    state.pad_touch_seen = true;
  }
  const bool padEngaged =
      state.pad_touch_seen &&
      static_cast<uint32_t>(now_ms - state.last_pad_touch_ms) <
          kSteamControllerLeftPadDebounceMs;
  const bool leftClick = (b2 & 0x02u) != 0;
  const bool padDpad = leftClick && padEngaged;
  decoded.L3 = (leftClick && !padEngaged) ? 1 : 0;

  const int16_t lxRaw = readLeInt16(report, 16);
  const int16_t lyRaw = readLeInt16(report, 18);
  const int16_t rpadXRaw = readLeInt16(report, 20);
  const int16_t rpadYRaw = readLeInt16(report, 22);

  if (padDpad) {
    decoded.PAD_U = lyRaw > kSteamControllerPadDpadDeadzone;
    decoded.PAD_D = lyRaw < -kSteamControllerPadDpadDeadzone;
    decoded.PAD_L = lxRaw < -kSteamControllerPadDpadDeadzone;
    decoded.PAD_R = lxRaw > kSteamControllerPadDpadDeadzone;
    if (!decoded.PAD_U && !decoded.PAD_D && !decoded.PAD_L && !decoded.PAD_R) {
      decoded.PAD_U = (b1 & 0x01u) != 0;
      decoded.PAD_R = (b1 & 0x02u) != 0;
      decoded.PAD_L = (b1 & 0x04u) != 0;
      decoded.PAD_D = (b1 & 0x08u) != 0;
    }
  } else if (!lpadTouch) {
    state.held_lx = lxRaw;
    state.held_ly = invertSignedAxis16(lyRaw);
  }

  decoded.LX.value = state.held_lx;
  decoded.LX.precision = 16;
  decoded.LY.value = state.held_ly;
  decoded.LY.precision = 16;

  decoded.RX.value = rpadTouch ? rpadXRaw : 0;
  decoded.RX.precision = 16;
  decoded.RY.value = rpadTouch ? invertSignedAxis16(rpadYRaw) : 0;
  decoded.RY.precision = 16;

  const uint8_t l2 = report[11];
  const uint8_t r2 = report[12];
  const bool l2Click = (b0 & 0x02u) != 0;
  const bool r2Click = (b0 & 0x01u) != 0;
  decoded.CONFIG.HAS_ANALOG_TRIGGERS = 1;
  decoded.ANALOG_L2.value = (l2Click && l2 == 0) ? 255 : l2;
  decoded.ANALOG_L2.precision = 8;
  decoded.ANALOG_R2.value = (r2Click && r2 == 0) ? 255 : r2;
  decoded.ANALOG_R2.precision = 8;
  decoded.L2 = (l2 >= kSteamControllerDigitalTriggerThreshold || l2Click) ? 1 : 0;
  decoded.R2 = (r2 >= kSteamControllerDigitalTriggerThreshold || r2Click) ? 1 : 0;

  const uint8_t touchMask =
      (lpadTouch ? 0x01u : 0u) | (rpadTouch ? 0x02u : 0u);
  if (lpadTouch && (state.prev_touch_mask & 0x01u) == 0) {
    state.lpad_touch_id = static_cast<uint8_t>((state.lpad_touch_id + 1u) & 0x3Fu);
  }
  if (rpadTouch && (state.prev_touch_mask & 0x02u) == 0) {
    state.rpad_touch_id =
        static_cast<uint8_t>(0x40u | ((state.rpad_touch_id + 1u) & 0x3Fu));
  }
  state.prev_touch_mask = touchMask;

  if (lpadTouch) {
    decoded.touch[0].active = 1;
    decoded.touch[0].id = state.lpad_touch_id;
    decoded.touch[0].x = normalizeSignedTouchX(lxRaw);
    decoded.touch[0].y = normalizeSignedTouchY(lyRaw);
  }
  if (rpadTouch) {
    decoded.touch[1].active = 1;
    decoded.touch[1].id = state.rpad_touch_id;
    decoded.touch[1].x = normalizeSignedTouchX(rpadXRaw);
    decoded.touch[1].y = normalizeSignedTouchY(rpadYRaw);
  }

  decoded.CONFIG.DEVICE_TYPE = DEVICE_TYPE_DUALSTICK;
  decoded.CONFIG.HAS_BTN_HOME = 1;
  *out = decoded;
  return STEAM_CONTROLLER_REPORT_INPUT;
}
