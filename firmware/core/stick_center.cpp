#include "stick_center.h"

#include <Arduino.h>

StickCenter::StickCenter() {
  reset();
}

void StickCenter::reset() {
  for (uint8_t i = 0; i < MAX_CONTROLLERS; i++) {
    for (AxisRest& axis : axes[i]) axis = AxisRest();
    was_connected[i] = false;
  }
}

bool __not_in_flash_func(StickCenter::update)(uint8_t index, bool connected, int16_t lx, int16_t ly,
                                              int16_t rx, int16_t ry, int16_t maxCalibrationOffset) {
  if (index >= MAX_CONTROLLERS) return false;

  if (!connected) {
    if (was_connected[index]) {
      for (AxisRest& axis : axes[index]) axis = AxisRest();
    }
    was_connected[index] = false;
    return false;
  }
  was_connected[index] = true;

  const AxisRest* axis = axes[index];
  if (axis[0].learned() && axis[1].learned() && axis[2].learned() && axis[3].learned()) {
    return false;
  }
  return watch(index, {lx, ly, rx, ry}, maxCalibrationOffset);
}

bool StickCenter::watch(uint8_t index, const int16_t (&values)[4], int16_t maxCalibrationOffset) {
  const bool calibrated = isCalibrated(index);
  for (uint8_t i = 0; i < 4; i++) {
    AxisRest& axis = axes[index][i];
    if (!axis.learned()) {
      axis.watch(values[i], values[i ^ 1], maxCalibrationOffset, maxCalibrationOffset / 5, STILL_MS);
    }
  }
  return !calibrated && isCalibrated(index);
}

void __not_in_flash_func(StickCenter::apply)(uint8_t index, int16_t& lx, int16_t& ly,
                                             int16_t& rx, int16_t& ry, int16_t restSnapThreshold) {
  if (index >= MAX_CONTROLLERS) return;

  int16_t* const values[4] = {&lx, &ly, &rx, &ry};
  for (uint8_t i = 0; i < 4; i++) {
    const AxisRest& axis = axes[index][i];
    if (!axis.known()) continue;
    *values[i] = clampInt16(static_cast<int32_t>(*values[i]) - axis.center());
    snapAxisToCenter(*values[i], restSnapThreshold);
  }
}

bool StickCenter::hasDrift(uint8_t index) const {
  return getMaxDrift(index) > DEFAULT_DRIFT_WARNING_THRESHOLD;
}

int16_t StickCenter::getMaxDrift(uint8_t index) const {
  const StickOffsets offsets = getOffsets(index);
  int32_t maxDrift = absInt16(offsets.lx);
  maxDrift = max(maxDrift, absInt16(offsets.ly));
  maxDrift = max(maxDrift, absInt16(offsets.rx));
  maxDrift = max(maxDrift, absInt16(offsets.ry));
  return (int16_t)min(maxDrift, (int32_t)INT16_MAX);
}

uint8_t StickCenter::getDriftPercent(uint8_t index) const {
  int16_t maxDrift = getMaxDrift(index);
  uint32_t percent = ((uint32_t)maxDrift * 100u) / INT8_MAX;
  return (uint8_t)min(percent, 100u);
}

bool StickCenter::isCalibrated(uint8_t index) const {
  if (index >= MAX_CONTROLLERS) return false;
  for (const AxisRest& axis : axes[index]) {
    if (!axis.known()) return false;
  }
  return true;
}

StickOffsets StickCenter::getOffsets(uint8_t index) const {
  if (index >= MAX_CONTROLLERS) return { 0, 0, 0, 0, false };
  const AxisRest* axis = axes[index];
  return { axis[0].center(), axis[1].center(), axis[2].center(), axis[3].center(), isCalibrated(index) };
}

int16_t StickCenter::clampInt16(int32_t value) {
  if (value > INT16_MAX) return INT16_MAX;
  if (value < INT16_MIN) return INT16_MIN;
  return static_cast<int16_t>(value);
}

int32_t StickCenter::absInt16(int16_t value) {
  return value < 0 ? -static_cast<int32_t>(value) : static_cast<int32_t>(value);
}

bool __not_in_flash_func(StickCenter::axisWithin)(int16_t value, int16_t threshold) {
  return absInt16(value) <= absInt16(threshold);
}

void StickCenter::snapAxisToCenter(int16_t& value, int16_t threshold) {
  if (axisWithin(value, threshold)) {
    value = 0;
  }
}

StickCenter stickCenter;
