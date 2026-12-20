#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "input_usb.h"

constexpr uint16_t kSteamControllerVid = 0x28DE;
constexpr uint16_t kSteamControllerWiredPid = 0x1102;
constexpr uint16_t kSteamControllerDonglePid = 0x1142;

constexpr uint16_t kSteamControllerFeatureReportLength = 64;
constexpr uint16_t kSteamControllerMinInputReportLength = 24;
constexpr uint32_t kSteamControllerLizardRefreshMs = 1000;
constexpr uint32_t kSteamControllerLeftPadDebounceMs = 80;
constexpr int16_t kSteamControllerPadDpadDeadzone = 6000;
constexpr uint8_t kSteamControllerDigitalTriggerThreshold = 40;

enum SteamControllerReportResult : uint8_t {
  STEAM_CONTROLLER_REPORT_IGNORED = 0,
  STEAM_CONTROLLER_REPORT_INPUT = 1,
  STEAM_CONTROLLER_REPORT_CONNECTED = 2,
  STEAM_CONTROLLER_REPORT_DISCONNECTED = 3,
};

struct SteamControllerDecoderState {
  int16_t held_lx = 0;
  int16_t held_ly = 0;
  uint32_t last_pad_touch_ms = 0;
  uint32_t last_lizard_refresh_ms = 0;
  uint8_t lizard_phase = 0;
  uint8_t lpad_touch_id = 0;
  uint8_t rpad_touch_id = 64;
  uint8_t prev_touch_mask = 0;
  bool pad_touch_seen = false;
  bool initial_lizard_sent = false;

  void resetInput() {
    held_lx = 0;
    held_ly = 0;
    last_pad_touch_ms = 0;
    prev_touch_mask = 0;
    pad_touch_seen = false;
  }

  void reset() { *this = SteamControllerDecoderState{}; }
};

bool inputusb_is_steam_controller_device(uint16_t vid, uint16_t pid);

const char* inputusb_steam_controller_device_name(uint16_t vid, uint16_t pid);

// Fills `out_feature` with the next 64-byte HID Feature report (0x81 clear
// digital mappings, then 0x87 disable trackpad mouse emulation) when due.
bool inputusb_steam_controller_next_lizard_feature(
    SteamControllerDecoderState& state,
    bool is_dongle,
    bool slot_connected,
    uint32_t now_ms,
    uint8_t out_feature[kSteamControllerFeatureReportLength]);

void inputusb_steam_controller_note_lizard_submitted(
    SteamControllerDecoderState& state, uint32_t now_ms);

SteamControllerReportResult inputusb_process_steam_controller_report(
    SteamControllerDecoderState& state,
    const uint8_t* report,
    uint16_t len,
    uint32_t now_ms,
    usb_input_report_t* out);
