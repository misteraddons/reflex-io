#pragma once

#include <stdint.h>

constexpr uint8_t JVS_ANALOG_CONFIG_CHANNELS = 4;
constexpr uint8_t JVS_ANALOG_CONFIG_FORMAT_VERSION = 1;

enum JvsAnalogProfile : uint8_t {
  JVS_ANALOG_PROFILE_LEGACY = 0,
  JVS_ANALOG_PROFILE_TWO_AXIS,
  JVS_ANALOG_PROFILE_DRIVING,
  JVS_ANALOG_PROFILE_CUSTOM,
  JVS_ANALOG_PROFILE_DIGITAL,
  JVS_ANALOG_PROFILE_COUNT,
};

enum JvsAnalogTarget : uint8_t {
  JVS_ANALOG_TARGET_OFF = 0,
  JVS_ANALOG_TARGET_LX,
  JVS_ANALOG_TARGET_LY,
  JVS_ANALOG_TARGET_RX,
  JVS_ANALOG_TARGET_RY,
  JVS_ANALOG_TARGET_LT,
  JVS_ANALOG_TARGET_RT,
  JVS_ANALOG_TARGET_COUNT,
};

// This is deliberately separate from PerModeSettingsRecord. JVS samples are
// native 16-bit cabinet channels, while the shared legacy calibration record
// is an int8 centered-stick format.
struct JvsAnalogConfig {
  uint16_t minimum[JVS_ANALOG_CONFIG_CHANNELS];
  uint16_t center[JVS_ANALOG_CONFIG_CHANNELS];
  uint16_t maximum[JVS_ANALOG_CONFIG_CHANNELS];
  uint16_t board_id_crc;
  uint8_t target[JVS_ANALOG_CONFIG_CHANNELS];
  uint8_t calibrated_mask;
  uint8_t invert_mask;
  uint8_t profile;
  uint8_t expected_channels;
  uint8_t expected_bits;
  uint8_t format_version;
};

static_assert(sizeof(JvsAnalogConfig) == 36,
              "JvsAnalogConfig storage layout changed unexpectedly");

JvsAnalogConfig jvsAnalogDefaultConfig();
void jvsAnalogApplyPreset(JvsAnalogConfig& config, JvsAnalogProfile profile);
void jvsAnalogSanitize(JvsAnalogConfig& config);

const char* jvsAnalogProfileName(JvsAnalogProfile profile);
const char* jvsAnalogTargetName(JvsAnalogTarget target);
uint16_t jvsAnalogBoardIdCrc(const char* boardId);
uint16_t jvsAnalogMinimumTravel(uint8_t significantBits);
bool jvsAnalogCapturedRangeUsable(JvsAnalogTarget target, bool inverted,
                                  uint16_t minimum, uint16_t center,
                                  uint16_t maximum, uint16_t minimumTravel);
bool jvsAnalogChannelCalibrationUsable(const JvsAnalogConfig& config,
                                       uint8_t channel,
                                       uint16_t minimumTravel);
bool jvsAnalogConfigMatchesBoard(const JvsAnalogConfig& config,
                                 const char* boardId,
                                 uint8_t analogChannels,
                                 uint8_t analogBits);
int16_t jvsAnalogMapBipolar(uint16_t sample, uint16_t minimum,
                            uint16_t center, uint16_t maximum,
                            bool inverted);
// The share of a pedal's calibrated travel past its rest that still reads 0.
uint16_t jvsAnalogTriggerRestMargin(uint16_t travel);
uint8_t jvsAnalogMapTrigger(uint16_t sample, uint16_t minimum,
                            uint16_t center, uint16_t maximum,
                            bool inverted);

const JvsAnalogConfig& jvsAnalogGetConfig();
void jvsAnalogLoadConfig();
void jvsAnalogSaveConfig(const JvsAnalogConfig& config);
void jvsAnalogClearConfig();
uint16_t jvsAnalogStorageRequiredEnd();
// A save held during a PS4/PS5 session (core/configuration_persistence.cpp).
void jvsAnalogPersistenceService();
bool jvsAnalogPersistenceFlushNow();
void jvsAnalogPersistenceDiscardDeferred();
bool jvsAnalogPersistenceHasPending();
