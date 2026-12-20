#include "Input_Dreamcast.h"

#include "../../core/classic_analog_range.h"
#include "../../core/classic_keyboard_state.h"
#include "../../core/classic_mouse_motion.h"
#include "../../core/classic_mouse_source.h"
#include "../../core/controller_settings_state.h"
#include "../../platform/latency_trace_gpio.h"

namespace {
constexpr uint16_t kAutoVmuScanDelayMs = 250;

constexpr uint8_t kDreamcastAxisCenter = 128;
constexpr uint32_t kDreamcastCapAnalog2X = 1UL << 12;
constexpr uint32_t kDreamcastCapAnalog2Y = 1UL << 13;
constexpr uint32_t kDreamcastCapRTrigger = 1UL << 16;
constexpr uint32_t kDreamcastCapLTrigger = 1UL << 17;
constexpr uint32_t kDreamcastCapAnalogX = 1UL << 18;
constexpr uint32_t kDreamcastCapAnalogY = 1UL << 19;
constexpr uint16_t kDreamcastBtnDpad2Up = 1u << 12;
constexpr uint16_t kDreamcastBtnDpad2Down = 1u << 13;
constexpr uint16_t kDreamcastBtnDpad2Left = 1u << 14;
constexpr uint16_t kDreamcastBtnDpad2Right = 1u << 15;

int16_t dreamcastAxisFromRaw(uint8_t raw) {
  return (int16_t)raw - (int16_t)kDreamcastAxisCenter;
}

bool dreamcastButtonPressed(const DreamcastControllerCondition& dc, uint16_t button) {
  return (dc.buttons & button) == 0;
}

uint16_t dreamcastSecondaryDpadButtons(const DreamcastControllerCondition& dc) {
  uint16_t extra = 0;
  if (dreamcastButtonPressed(dc, kDreamcastBtnDpad2Up)) extra |= (1u << 0);
  if (dreamcastButtonPressed(dc, kDreamcastBtnDpad2Down)) extra |= (1u << 1);
  if (dreamcastButtonPressed(dc, kDreamcastBtnDpad2Left)) extra |= (1u << 2);
  if (dreamcastButtonPressed(dc, kDreamcastBtnDpad2Right)) extra |= (1u << 3);
  return extra;
}

bool dreamcastHasControllerCapability(const MapleDeviceInfo& info, uint32_t capability) {
  return (info.func_data[0] & capability) != 0;
}

bool dreamcastIsWheelController(const MapleDeviceInfo& info) {
  return dreamcastHasControllerCapability(info, kDreamcastCapAnalogX) &&
         !dreamcastHasControllerCapability(info, kDreamcastCapAnalogY) &&
         dreamcastHasControllerCapability(info, DC_BTN_LEFT) &&
         dreamcastHasControllerCapability(info, DC_BTN_RIGHT);
}
}  // namespace

void RZInputDreamcast::quietVmuPolling(uint8_t port, uint16_t ms) {
  if (port >= MAX_USB_OUT) {
    return;
  }
  // Zero means no hold, so a hold that would end at zero ends 1 ms later.
  const uint32_t until = millis() + ms;
  vmuPollQuietUntil[port] = until != 0 ? until : 1;
}

bool RZInputDreamcast::isVmuPollingQuiet(uint8_t port, uint32_t now) {
  if (port >= MAX_USB_OUT || vmuPollQuietUntil[port] == 0) {
    return false;
  }
  if ((int32_t)(vmuPollQuietUntil[port] - now) > 0) {
    return true;
  }
  // Over: forget it. millis() wraps every 49.7 days, and the signed comparison
  // reads a time left in place, or the zero a session starts with, as a hold
  // again 24.9 days later. poll() skips the controller update during a hold,
  // so the pad then stopped responding for the next 24.9 days.
  vmuPollQuietUntil[port] = 0;
  return false;
}

void RZInputDreamcast::scheduleAutoVmuScan(uint8_t port, uint32_t now) {
  if (port >= MAX_USB_OUT) {
    return;
  }
  autoVmuScanDone[port] = false;
  autoVmuScanDueAt[port] = now + kAutoVmuScanDelayMs;
}

void RZInputDreamcast::serviceAutoVmuScan(uint8_t port, uint32_t now) {
  if (port >= input_ports || port >= MAX_USB_OUT || autoVmuScanDone[port] || !maple[port]) {
    return;
  }
  if ((int32_t)(now - autoVmuScanDueAt[port]) < 0) {
    return;
  }

  VMUInfo info{};
  const bool slotA = refreshVmuInfo(port, 0, &info);
  if (!slotA) {
    refreshVmuInfo(port, 1, nullptr);
  }
  autoVmuScanDone[port] = true;
}

bool RZInputDreamcast::poll() {
  beginPollCycle();
  uint32_t now = millis();
  const bool singlePort = !physical_port_enabled(0) || !physical_port_enabled(1);

  for (uint8_t i = 0; i < input_ports && i < MAX_USB_OUT; ++i) {
    if (!maple[i]) continue;
    controller_state_t& frame = inputFrame(i);
    if (!isVmuPollingQuiet(i, now)) {
      LatencyPhaseTraceScope dcUpdateTrace(LATENCY_TRACE_PHASE_DREAMCAST_UPDATE);
      maple[i]->update();
    }

    const bool busConnected = maple[i]->isConnected();
    const bool unsupported = singlePort && busConnected &&
                             !supportsMixedController(maple[i]->getDeviceInfo());
    const bool isFishing = busConnected && isFishingController(maple[i]->getDeviceInfo());
    // The generic pad starts with both trigger bytes at zero. On the rod
    // this would look like a full cast before the first real sample.
    const bool isConnected = busConnected && !unsupported &&
                             (!isFishing || maple[i]->hasControllerCondition());
    const bool isMouse = isConnected && maple[i]->hasFunction(MAPLE_FUNC_MOUSE) &&
                         !maple[i]->hasFunction(MAPLE_FUNC_CONTROLLER);
    const bool isKeyboard = isConnected && maple[i]->hasFunction(MAPLE_FUNC_KEYBOARD) &&
                            !maple[i]->hasFunction(MAPLE_FUNC_CONTROLLER | MAPLE_FUNC_MOUSE);
    setClassicMouseInput(i, isMouse);
    setInputFrameConnected(frame, isConnected);
    if (isConnected) {
      lastConnectedMs[i] = now;
    }

    if (isConnected && !wasConnected[i]) {
      if (!singlePort && !isMouse && !isKeyboard) scheduleAutoVmuScan(i, now);
      resetClassicMouseMotion(i);
      resetClassicAnalogLearnState(RZORD_DREAMCAST, i);
    }
    if (!singlePort && isConnected && !isMouse && !isKeyboard) {
      serviceAutoVmuScan(i, now);
    }

    {
      LatencyPhaseTraceScope dcLabelTrace(LATENCY_TRACE_PHASE_DREAMCAST_LABEL);
      if (isConnected) {
        setInputFrameTypeName(frame, isMouse ? "DC Mouse" : isKeyboard ? "DC Keyboard" : getControllerDeviceLabel(maple[i]->getDeviceInfo(), maple[i]->getAccessoryFunctionMask()));
      } else if (unsupported) {
        setInputFrameTypeName(frame, "Unsupported");
      } else {
        uint32_t seen_func = maple[i]->getLastSeenFunction();
        seen_func |= maple[i]->getAccessoryFunctionMask();
        if (seen_func != 0) {
          setInputFrameTypeName(frame, getDeviceLabel(seen_func));
        } else {
          setInputFrameTypeName(frame, getDebugStatus(i));
        }
      }
    }

    if (isConnected != wasConnected[i]) {
      wasConnected[i] = isConnected;
      if (!isConnected) {
        autoVmuScanDone[i] = false;
        autoVmuScanDueAt[i] = 0;
        resetState(i);
        resetClassicMouseMotion(i);
      }
      clearClassicKeyboardKeys(i);
      clearClassicKeyboardText(i);

      setPortLed(i, isConnected ? HIGH : (initSuccess[i] ? LOW : HIGH));
      setUpdated(i);
    }

    if (!isConnected) {
      continue;
    }

    if (isKeyboard) {
      // A keyboard drives no controller buttons: the frame stays connected
      // and empty, and its keys go to the keyboard store, which Keyboard and
      // KB+Mouse output send. A change asks for a report.
      resetState(i);
      frame.HAS_BTN_START = false;
      frame.HAS_BTN_SELECT = false;
      frame.HAS_ANALOG_STICK_MAIN = false;
      frame.HAS_ANALOG_STICK_AUX = false;
      frame.HAS_ANALOG_TRIGGERS = false;
      frame.HAS_ANALOG_MAIN_BUTTONS = false;
      frame.HAS_ANALOG_DPAD = false;
      frame.analog_sticks = 0;
      frame.analog_buttons = 0;
      frame.analog_pad = 0;
      const DreamcastKeyboardCondition& keys = maple[i]->getKeyboardCondition();
      if (setClassicKeyboardKeys(i, keys.modifiers, keys.keys)) {
        setUpdated(i);
      }
      continue;
    }
    if (isMouse) {
      DreamcastMouseCondition sample;
      const bool fresh = maple[i]->takeMouseCondition(sample);
      const DreamcastMouseCondition& current = maple[i]->getMouseCondition();
      resetState(i);
      frame.HAS_BTN_START = false;
      frame.HAS_BTN_SELECT = false;
      frame.HAS_ANALOG_STICK_MAIN = false;
      frame.HAS_ANALOG_STICK_AUX = false;
      frame.HAS_ANALOG_TRIGGERS = false;
      frame.HAS_ANALOG_MAIN_BUTTONS = false;
      frame.HAS_ANALOG_DPAD = false;
      frame.analog_sticks = 0;
      frame.analog_buttons = 0;
      frame.analog_pad = 0;
      frame.paddle = 128;
      frame.spinner = 0;
      frame.A = !(current.buttons & (1u << 2));
      frame.B = !(current.buttons & (1u << 1));
      frame.X = !(current.buttons & (1u << 0));
      frame.START = !(current.buttons & (1u << 3));
      if (fresh) {
        queueClassicMouseMotion(i, sample.x, sample.y, sample.wheel);
        setUpdated(i);
      }
      continue;
    }
    frame.HAS_BTN_START = true;
    frame.HAS_BTN_SELECT = false;

    {
      LatencyPhaseTraceScope dcMapTrace(LATENCY_TRACE_PHASE_DREAMCAST_MAP);
      const DreamcastControllerCondition& dc = maple[i]->getController();
      const MapleDeviceInfo& deviceInfo = maple[i]->getDeviceInfo();

      resetState(i);

      frame.PAD_U = maple[i]->buttonPressed(DC_BTN_UP);
      frame.PAD_D = maple[i]->buttonPressed(DC_BTN_DOWN);
      const bool isWheelController = dreamcastIsWheelController(deviceInfo);
      frame.PAD_L = !isWheelController && maple[i]->buttonPressed(DC_BTN_LEFT);
      frame.PAD_R = !isWheelController && maple[i]->buttonPressed(DC_BTN_RIGHT);

      frame.A = maple[i]->buttonPressed(DC_BTN_A);
      frame.B = maple[i]->buttonPressed(DC_BTN_B);
      frame.X = maple[i]->buttonPressed(DC_BTN_X);
      frame.Y = maple[i]->buttonPressed(DC_BTN_Y);

      frame.L1 = maple[i]->buttonPressed(DC_BTN_Z);
      frame.R1 = maple[i]->buttonPressed(DC_BTN_C);
      if (dreamcastButtonPressed(dc, DC_BTN_D)) {
        frame.EXTRA |= (1u << 4);
      }
      frame.EXTRA |= dreamcastSecondaryDpadButtons(dc);

      frame.START = maple[i]->buttonPressed(DC_BTN_START);

      if (isFishing) {
        // Preserve all six raw channels even on rods reporting no equipment
        // bits. A1 and A2 carry reel speed and centered Z motion, never L/R.
        frame.HAS_ANALOG_TRIGGERS = false;
        frame.ANALOG_L2 = 0;
        frame.ANALOG_R2 = 0;
        frame.reel_speed = dc.rtrigger;
        frame.motion_z = dreamcastAxisFromRaw(dc.ltrigger);
        frame.HAS_ANALOG_STICK_MAIN = true;
        frame.LX = dreamcastAxisFromRaw(dc.joyx);
        frame.LY = dreamcastAxisFromRaw(dc.joyy);
        frame.HAS_ANALOG_STICK_AUX = true;
        frame.RX = dreamcastAxisFromRaw(dc.joyx2);
        frame.RY = dreamcastAxisFromRaw(dc.joyy2);
        setUpdated(i);
        continue;
      }

      const bool hasLeftTrigger =
        dreamcastHasControllerCapability(deviceInfo, kDreamcastCapLTrigger);
      const bool hasRightTrigger =
        dreamcastHasControllerCapability(deviceInfo, kDreamcastCapRTrigger);
      frame.ANALOG_L2 = hasLeftTrigger ? dc.ltrigger : 0;
      frame.ANALOG_R2 = hasRightTrigger ? dc.rtrigger : 0;
      frame.HAS_ANALOG_TRIGGERS = hasLeftTrigger || hasRightTrigger;

      frame.L2 = hasLeftTrigger && dc.ltrigger > 128;
      frame.R2 = hasRightTrigger && dc.rtrigger > 128;

      constexpr DeviceEnum analogMode = RZORD_DREAMCAST;
      const bool hasMainX =
        dreamcastHasControllerCapability(deviceInfo, kDreamcastCapAnalogX);
      const bool hasMainY =
        dreamcastHasControllerCapability(deviceInfo, kDreamcastCapAnalogY);
      frame.HAS_ANALOG_STICK_MAIN = hasMainX || hasMainY;
      frame.LX = 0;
      frame.LY = 0;
      if (hasMainX) {
        const int16_t raw_lx = dreamcastAxisFromRaw(dc.joyx);
        frame.LX = wii_analog_range == CLASSIC_ANALOG_RANGE_LEARN
                     ? applyClassicAnalogLearnAxis(analogMode, i, CLASSIC_ANALOG_AXIS_LX, raw_lx)
                     : raw_lx;
        recordClassicAnalogRangeAxis(analogMode, i, CLASSIC_ANALOG_AXIS_LX,
                                     raw_lx, frame.LX);
      }
      if (hasMainY) {
        const int16_t raw_ly = dreamcastAxisFromRaw(dc.joyy);
        frame.LY = wii_analog_range == CLASSIC_ANALOG_RANGE_LEARN
                     ? applyClassicAnalogLearnAxis(analogMode, i, CLASSIC_ANALOG_AXIS_LY, raw_ly)
                     : raw_ly;
        recordClassicAnalogRangeAxis(analogMode, i, CLASSIC_ANALOG_AXIS_LY,
                                     raw_ly, frame.LY);
      }
      if (isWheelController) {
        frame.paddle = dc.joyx;
      }

      const bool hasAuxX =
        dreamcastHasControllerCapability(deviceInfo, kDreamcastCapAnalog2X);
      const bool hasAuxY =
        dreamcastHasControllerCapability(deviceInfo, kDreamcastCapAnalog2Y);
      frame.RX = 0;
      frame.RY = 0;
      if (hasAuxX) {
        int16_t raw_rx = dreamcastAxisFromRaw(dc.joyx2);
        frame.RX = (wii_analog_range == CLASSIC_ANALOG_RANGE_LEARN)
                     ? applyClassicAnalogLearnAxis(analogMode, i, CLASSIC_ANALOG_AXIS_RX, raw_rx)
                     : raw_rx;
        recordClassicAnalogRangeAxis(analogMode, i, CLASSIC_ANALOG_AXIS_RX, raw_rx, frame.RX);
      }
      if (hasAuxY) {
        int16_t raw_ry = dreamcastAxisFromRaw(dc.joyy2);
        frame.RY = (wii_analog_range == CLASSIC_ANALOG_RANGE_LEARN)
                     ? applyClassicAnalogLearnAxis(analogMode, i, CLASSIC_ANALOG_AXIS_RY, raw_ry)
                     : raw_ry;
        recordClassicAnalogRangeAxis(analogMode, i, CLASSIC_ANALOG_AXIS_RY, raw_ry, frame.RY);
      }
      frame.HAS_ANALOG_STICK_AUX = hasAuxX || hasAuxY;

      setUpdated(i);
    }
  }

  pendingWebHidDebugFrame = true;
  pendingSerialDebugNow = now;

  return endPollCycle();
}

void RZInputDreamcast::afterOutputFrameSent(bool polled, bool updated) {
  (void)polled;
  (void)updated;
  if (pendingWebHidDebugFrame) {
    LatencyPhaseTraceScope dcWebhidTrace(LATENCY_TRACE_PHASE_DREAMCAST_WEBHID);
    storeWebHidDebugFrame();
    printSerialDebug(pendingSerialDebugNow);
    pendingWebHidDebugFrame = false;
  }
}

bool RZInputDreamcast::hasPhysicalConnectionForHotSwap() const {
  const uint32_t now = millis();
  for (uint8_t i = 0; i < input_ports && i < MAX_USB_OUT; ++i) {
    if (wasConnected[i]) {
      return true;
    }
    if (lastConnectedMs[i] != 0 &&
        (uint32_t)(now - lastConnectedMs[i]) <= HOTSWAP_RECENT_CONNECTION_GRACE_MS) {
      return true;
    }
  }
  return false;
}
