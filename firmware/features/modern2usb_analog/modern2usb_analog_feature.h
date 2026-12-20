#pragma once

#include <stdint.h>

#include "../../core/controller_state.h"
#include "../../core/modern2usb_analog_profiles.h"
#include "../feature_module.h"

enum Modern2UsbAnalogMeasurePhase : uint8_t {
  MODERN2USB_ANALOG_MEASURE_IDLE = 0,
  MODERN2USB_ANALOG_MEASURE_CENTER,
  MODERN2USB_ANALOG_MEASURE_RANGE,
};

enum Modern2UsbAnalogMeasureResult : uint8_t {
  MODERN2USB_ANALOG_RESULT_NONE = 0,
  MODERN2USB_ANALOG_RESULT_RUNNING,
  MODERN2USB_ANALOG_RESULT_SAVED,
  MODERN2USB_ANALOG_RESULT_FAILED,
  MODERN2USB_ANALOG_RESULT_CANCELED,
};

struct Modern2UsbAnalogRuntimeSnapshot {
  bool connected;
  bool profile_saved;
  Modern2UsbAnalogProfileKey key;
  Modern2UsbAnalogControllerFamily family;
  Modern2UsbAnalogMeasurePhase phase;
  Modern2UsbAnalogMeasureResult result;
  uint8_t progress_percent;
  uint8_t axis_mask;
  uint16_t sample_count[MODERN2USB_ANALOG_STICK_COUNT];
  int16_t raw[MODERN2USB_ANALOG_AXIS_COUNT];
  int16_t output[MODERN2USB_ANALOG_AXIS_COUNT];
  int16_t center[MODERN2USB_ANALOG_AXIS_COUNT];
  int16_t minimum[MODERN2USB_ANALOG_AXIS_COUNT];
  int16_t maximum[MODERN2USB_ANALOG_AXIS_COUNT];
  uint16_t noise_peak[MODERN2USB_ANALOG_STICK_COUNT];
  uint32_t noise_ppm[MODERN2USB_ANALOG_STICK_COUNT];
};

extern const FeatureModule kModern2UsbAnalogFeatureModule;

void modern2usbAnalogProcessFrame(uint8_t logicalPlayer,
                               controller_state_t& frame);
bool modern2usbAnalogStartMeasurement(uint8_t logicalPlayer,
                                   Modern2UsbAnalogMeasurePhase phase,
                                   uint32_t durationMs);
void modern2usbAnalogCancelMeasurement(uint8_t logicalPlayer);
bool modern2usbAnalogGetRuntimeSnapshot(
    uint8_t logicalPlayer, Modern2UsbAnalogRuntimeSnapshot& snapshot);
bool modern2usbAnalogResetPlayerProfile(uint8_t logicalPlayer);
void modern2usbAnalogClearAllProfiles();
void modern2usbAnalogRenderTestScreen(bool modeButtonJustPressed,
                                   bool navigateButtonJustPressed);
