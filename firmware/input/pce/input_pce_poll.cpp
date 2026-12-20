#include "Input_Pce.h"
#include "input_pce_runtime_state.h"

#include <cstring>

#include "../shared/input_button_bits.h"
#include "../../core/classic_mouse_motion.h"
#include "../../core/classic_mouse_source.h"
#include "../../core/serial_command_parser.h"

namespace {

PceInputDebugSnapshot pce_debug_snapshot = {};

// PCE mouse tuning (serial PCEM; RAM only, back to these on reboot). The bench
// mouse needs about 5 us to switch nibbles after a SEL/CLR edge: at 2 us 45% of
// moving sweeps tore an X nibble into a 15-16 count jump, at 4 us 22%, at 6, 10
// and 20 us none (2026-11-15). Its counts are coarse, so motion is tripled.
constexpr uint8_t kPceMouseDefaultSettleUs = 10;
constexpr uint8_t kPceMouseDefaultGain = 3;
uint8_t pceMouseSettleUs = kPceMouseDefaultSettleUs;
uint8_t pceMouseGain = kPceMouseDefaultGain;

struct PceMouseCaptureEntry {
  uint8_t port;
  uint8_t raw;
  uint8_t data[4];
  uint8_t buttons[4];
};
constexpr uint16_t kPceMouseCaptureSize = 256;
PceMouseCaptureEntry pceMouseCapture[kPceMouseCaptureSize];
uint16_t pceMouseCaptureCount = 0;
bool pceMouseCaptureActive = false;

int16_t pceMouseAxis(uint8_t high, uint8_t low) {
  // PCE X grows left and Y grows up; USB grows right and down.
  return -int16_t(static_cast<int8_t>((high << 4) | low));
}

}  // namespace

void input_pce_debug_update_slot(uint8_t slot, uint8_t stable_type,
                                 uint8_t observed_type, uint8_t pending_type,
                                 uint16_t pending_count, uint8_t source_port,
                                 uint8_t source_index) {
  if (slot >= MAX_USB_OUT) {
    return;
  }
  PceInputDebugSlot& debug = pce_debug_snapshot.slots[slot];
  debug.stable_type = stable_type;
  debug.observed_type = observed_type;
  debug.pending_type = pending_type;
  debug.pending_count = pending_count;
  debug.source_port = source_port;
  debug.source_index = source_index;
  if (pce_debug_snapshot.slot_count <= slot) {
    pce_debug_snapshot.slot_count = slot + 1;
  }
}

uint8_t input_pce_mouse_settle_us() { return pceMouseSettleUs; }
uint8_t input_pce_mouse_gain() { return pceMouseGain; }

void input_pce_mouse_capture(uint8_t port, uint8_t raw, const uint8_t data[4],
                             const uint8_t buttons[4]) {
  if (!pceMouseCaptureActive) return;
  bool idle = raw == 0;
  for (uint8_t i = 0; i < 4; ++i) idle = idle && data[i] == 0 && buttons[i] == 0x0F;
  if (idle) return;  // keep the buffer for sweeps that carry something
  PceMouseCaptureEntry& entry = pceMouseCapture[pceMouseCaptureCount++];
  entry.port = port;
  entry.raw = raw;
  for (uint8_t i = 0; i < 4; ++i) {
    entry.data[i] = data[i];
    entry.buttons[i] = buttons[i];
  }
  if (pceMouseCaptureCount >= kPceMouseCaptureSize) pceMouseCaptureActive = false;
}

bool input_pce_handle_mouse_serial_command(char* args, Print& out) {
  char* rest = nullptr;
  long value = 0;
  if (serialCommandStartsWith(args, "DELAY", &rest)) {
    if (serialParseLongToken(rest, &value) && value >= 1 && value <= 60) {
      pceMouseSettleUs = static_cast<uint8_t>(value);
    } else {
      out.println(F("ERR:PCEM_DELAY 1-60"));
      return true;
    }
  } else if (serialCommandStartsWith(args, "GAIN", &rest)) {
    if (serialParseLongToken(rest, &value) && value >= 1 && value <= 16) {
      pceMouseGain = static_cast<uint8_t>(value);
    } else {
      out.println(F("ERR:PCEM_GAIN 1-16"));
      return true;
    }
  } else if (serialTextEqualsExact(args, "CAPTURE")) {
    pceMouseCaptureCount = 0;
    pceMouseCaptureActive = true;
  } else if (serialTextEqualsExact(args, "DUMP")) {
    for (uint16_t n = 0; n < pceMouseCaptureCount; ++n) {
      const PceMouseCaptureEntry& entry = pceMouseCapture[n];
      out.print(F("PCEC "));
      out.print(n);
      out.print(F(" P="));
      out.print(entry.port);
      out.print(' ');
      out.print(entry.raw, HEX);
      out.print(' ');
      for (uint8_t i = 0; i < 4; ++i) out.print(entry.data[i], HEX);
      out.print(' ');
      for (uint8_t i = 0; i < 4; ++i) out.print(entry.buttons[i], HEX);
      out.print(F(" DX="));
      out.print(pceMouseAxis(entry.data[0], entry.data[1]));
      out.print(F(" DY="));
      out.println(pceMouseAxis(entry.data[2], entry.data[3]));
    }
  } else if (*args != '\0') {
    out.println(F("ERR:PCEM DELAY <us>|GAIN <n>|CAPTURE|DUMP"));
    return true;
  }
  out.print(F("PCEM DELAY="));
  out.print(pceMouseSettleUs);
  out.print(F(" GAIN="));
  out.print(pceMouseGain);
  out.print(F(" CAPTURE="));
  out.print(pceMouseCaptureCount);
  out.print('/');
  out.print(kPceMouseCaptureSize);
  out.println(pceMouseCaptureActive ? F(" RECORDING") : F(""));
  return true;
}

void input_pce_debug_record_mouse_miss(uint8_t port, uint8_t raw, const uint8_t data[4],
                                       const uint8_t buttons[4], bool open_bus) {
  if (port >= kPceDebugMousePorts) {
    return;
  }
  PceMouseDebugPort& debug = pce_debug_snapshot.mouse[port];
  if (debug.raw_misses < 0xFFFF) ++debug.raw_misses;
  if (open_bus && debug.open_sweeps < 0xFFFF) ++debug.open_sweeps;
  debug.last_raw = raw;
  for (uint8_t i = 0; i < 4; ++i) {
    debug.last_data[i] = data[i];
    debug.last_buttons[i] = buttons[i];
  }
}

void input_pce_debug_clear_slot(uint8_t slot) {
  if (slot >= MAX_USB_OUT) {
    return;
  }
  pce_debug_snapshot.slots[slot] = {};
  if (slot + 1 == pce_debug_snapshot.slot_count) {
    while (pce_debug_snapshot.slot_count > 0 &&
           pce_debug_snapshot.slots[pce_debug_snapshot.slot_count - 1].stable_type == 0 &&
           pce_debug_snapshot.slots[pce_debug_snapshot.slot_count - 1].observed_type == 0 &&
           pce_debug_snapshot.slots[pce_debug_snapshot.slot_count - 1].pending_type == 0) {
      --pce_debug_snapshot.slot_count;
    }
  }
}

PceInputDebugSnapshot input_pce_debug_snapshot() {
  return pce_debug_snapshot;
}

void __not_in_flash_func(RZInputPce::clearPendingDeviceType)(uint8_t slot) {
  if (slot >= MAX_USB_OUT) {
    return;
  }
  pendingDtype[slot] = PCE_DEVICE_NONE;
  pendingDtypeCount[slot] = 0;
}

PceDeviceType_Enum __not_in_flash_func(RZInputPce::stabilizeDeviceType)(
    uint8_t slot,
    PceDeviceType_Enum observedType,
    bool justConnected
) {
  if (slot >= MAX_USB_OUT) {
    return observedType;
  }

  if (justConnected || dtype[slot] == PCE_DEVICE_NONE || observedType == PCE_DEVICE_MOUSE || dtype[slot] == PCE_DEVICE_MOUSE) {
    dtype[slot] = observedType;
    clearPendingDeviceType(slot);
    return dtype[slot];
  }

  if (observedType == dtype[slot]) {
    clearPendingDeviceType(slot);
    return dtype[slot];
  }

  const uint16_t requiredConfirmations =
    (dtype[slot] == PCE_DEVICE_PAD2 && observedType == PCE_DEVICE_PAD6)
      ? TYPE_UPGRADE_CONFIRM_POLLS
      : ((dtype[slot] == PCE_DEVICE_PAD6 && observedType == PCE_DEVICE_PAD2)
          ? TYPE_DOWNGRADE_CONFIRM_POLLS
          : TYPE_CHANGE_CONFIRM_POLLS);

  if (pendingDtype[slot] != observedType) {
    pendingDtype[slot] = observedType;
    pendingDtypeCount[slot] = 1;
  } else if (pendingDtypeCount[slot] < 0xFFFF) {
    ++pendingDtypeCount[slot];
  }

  if (pendingDtypeCount[slot] >= requiredConfirmations) {
    dtype[slot] = observedType;
    clearPendingDeviceType(slot);
  }

  return dtype[slot];
}

uint32_t __not_in_flash_func(RZInputPce::mapDigitalToButtons)(PceDeviceType_Enum type, uint16_t digital) const {
  uint32_t buttons = 0;
  buttons |= ((digital & PCE_PAD_UP) == 0) ? INPUT_PAD_U : 0;
  buttons |= ((digital & PCE_PAD_DOWN) == 0) ? INPUT_PAD_D : 0;
  buttons |= ((digital & PCE_PAD_LEFT) == 0) ? INPUT_PAD_L : 0;
  buttons |= ((digital & PCE_PAD_RIGHT) == 0) ? INPUT_PAD_R : 0;
  buttons |= ((digital & PCE_2) == 0) ? INPUT_A : 0;
  buttons |= ((digital & PCE_1) == 0) ? INPUT_B : 0;
  buttons |= ((digital & PCE_SELECT) == 0) ? INPUT_SELECT : 0;
  buttons |= ((digital & PCE_RUN) == 0) ? INPUT_START : 0;

  if (type == PCE_DEVICE_PAD6) {
    buttons |= ((digital & PCE_5) == 0) ? INPUT_X : 0;
    buttons |= ((digital & PCE_6) == 0) ? INPUT_Y : 0;
    buttons |= ((digital & PCE_4) == 0) ? INPUT_L1 : 0;
    buttons |= ((digital & PCE_3) == 0) ? INPUT_R1 : 0;
  }

  return buttons;
}

void __not_in_flash_func(RZInputPce::stageWebhidRawData)(PceDeviceType_Enum stableType,
                                                         uint16_t digital,
                                                         uint8_t port,
                                                         uint8_t sourceIndex) {
  pendingWebhidRaw[0] = (uint8_t)stableType;
  pendingWebhidRaw[1] = digital >> 8;
  pendingWebhidRaw[2] = digital & 0xFF;
  pendingWebhidRaw[3] = port;
  pendingWebhidRaw[4] = sourceIndex;
  pendingWebhidRawDirty = true;
}

void RZInputPce::flushPendingWebhidRawData() {
  if (!pendingWebhidRawDirty) {
    return;
  }
  uint8_t raw[16] = {0};
  memcpy(raw, pendingWebhidRaw, sizeof(pendingWebhidRaw));
  webhid_store_raw_data(raw, 16);
  pendingWebhidRawDirty = false;
}

bool __not_in_flash_func(RZInputPce::poll)() {
  beginPollCycle();

  const bool singlePort = usesSinglePhysicalPort();
  uint8_t port_controller_count[input_ports] = {0};
  bool port_raw_present[input_ports] = {false};
  uint8_t total_reserved_slots = 0;
#ifdef ENABLE_EXPERIMENTAL_CONSOLE_MOUSE
  bool portSkipped[input_ports] = {};
  bool sweepFresh[input_ports] = {};
  bool sweepPresent[input_ports] = {};
  bool sweepValid[input_ports][PCE_MAX_CTRL] = {};
#endif

  for (uint8_t port = 0; port < input_ports; ++port) {
    if (port < MAX_USB_OUT && physical_port_enabled(port)) {
#ifdef ENABLE_EXPERIMENTAL_CONSOLE_MOUSE
      // A tap cannot prove that an individual mouse slot was unplugged:
      // an empty slot is indistinguishable from repeated -1/-1 reports.
      // Keep the existing fast pad scan and do not identify tap mice.
      const bool tapActive = pce[port]->getMultitapPorts() >= TAP_PCE_PORTS;
      if (tapActive) {
        mouseIdlePending[port] = false;
        for (uint8_t c = 0; c < PCE_MAX_CTRL; ++c) {
          mouseType[port][c] = false;
          mouseConfirm[port][c] = 0;
        }
      }
      bool hasMouse = false;
      for (uint8_t c = 0; c < PCE_MAX_CTRL; ++c) hasMouse |= mouseType[port][c];
      const uint32_t nowUs = micros();
      if (!singlePort && !tapActive && !mouseIdlePending[port] &&
          (hasMouse || uint32_t(nextMouseProbeMs[port] - millis() - 1u) >= 250u)) {
        mouseIdlePending[port] = true;
        mouseIdleStartUs[port] = nowUs;
      }
      if (mouseIdlePending[port]) {
        if (uint32_t(nowUs - mouseIdleStartUs[port]) < 750) {
          portSkipped[port] = true;
        } else {
          mouseIdlePending[port] = false;
          nextMouseProbeMs[port] = millis() + 250;
          pce[port]->setMouseSettleUs(pceMouseSettleUs);
          pce[port]->readMouseSweep(mouseSweep[port]);
          sweepFresh[port] = true;
          const PceMouseSweep& sweep = mouseSweep[port];
          input_pce_mouse_capture(port, sweep.rawNibble, sweep.data[0], sweep.buttons[0]);
          // A recognised mouse can fail the CLR-high read while it moves or
          // clicks; keep it until the bus looks unplugged for a while.
          const bool openBus = pceMouseSweepOpenBus(sweep.rawNibble, sweep.data[0], sweep.buttons[0]);
          if (hasMouse) {
            sweepPresent[port] = mousePresence[port].present(openBus, millis());
            if (!sweep.rawPresent) {
              input_pce_debug_record_mouse_miss(port, sweep.rawNibble, sweep.data[0], sweep.buttons[0], openBus);
            }
          } else {
            mousePresence[port].reset();
            sweepPresent[port] = sweep.rawPresent;
          }
          for (uint8_t c = sweep.count; c < PCE_MAX_CTRL; ++c) {
            mouseType[port][c] = false;
            mouseConfirm[port][c] = 0;
          }
          for (uint8_t c = 0; c < sweep.count; ++c) {
            const uint8_t* d = sweep.data[c];
            const uint8_t* b = sweep.buttons[c];
            const bool equalButtons = b[0] == b[1] && b[1] == b[2] && b[2] == b[3];
            sweepValid[port][c] = sweepPresent[port] && !openBus && equalButtons;
            // Require a stationary packet three times. An ordinary six-button
            // pad alternates zero and direction, so cannot satisfy this.
            const bool stationary = sweep.rawPresent && equalButtons &&
                d[0] == 0 && d[1] == 0 && d[2] == 0 && d[3] == 0;
            if (!mouseType[port][c]) {
              mouseConfirm[port][c] = stationary ? uint8_t(mouseConfirm[port][c] + 1) : 0;
              if (mouseConfirm[port][c] >= 3) {
                mouseType[port][c] = true;
                mouseConfirm[port][c] = 0;
              }
            }
          }
        }
      } else {
        pce[port]->update(!singlePort);
      }
      if (!portSkipped[port]) {
        port_controller_count[port] = pce[port]->getControllerCount();
        port_raw_present[port] = sweepFresh[port] ? sweepPresent[port] : rawControllerPresent(port);
      }
#else
      pce[port]->update(!singlePort);
      port_controller_count[port] = pce[port]->getControllerCount();
      port_raw_present[port] = rawControllerPresent(port);
#endif
      if (!port_raw_present[port]) {
        port_controller_count[port] = 0;
      }
      uint8_t currentTap = pce[port]->getMultitapPorts();
      uint8_t observedCapacity = currentTap ? currentTap : 1;
      if (observedCapacity > portSlotCapacity[port]) {
        portSlotCapacity[port] = observedCapacity;
      }
    }
    total_reserved_slots += portSlotCapacity[port];
  }
  setInputPortCount(min(total_reserved_slots, (uint8_t)MAX_USB_OUT));

  uint8_t slotBase = 0;

  for (uint8_t port = 0; port < input_ports; ++port) {
    if (slotBase >= MAX_USB_OUT)
      break;

    uint8_t slotCapacity = portSlotCapacity[port];
    if (!physical_port_enabled(port)) {
      slotBase += slotCapacity;
      continue;
    }
#ifdef ENABLE_EXPERIMENTAL_CONSOLE_MOUSE
    if (portSkipped[port]) {
      slotBase += min(slotCapacity, (uint8_t)(MAX_USB_OUT - slotBase));
      continue;
    }
    if (!port_raw_present[port]) {
      for (uint8_t c = 0; c < PCE_MAX_CTRL; ++c) {
        mouseType[port][c] = false;
        mouseConfirm[port][c] = 0;
      }
    }
#endif
    uint8_t reservedSlots = min(slotCapacity, (uint8_t)(MAX_USB_OUT - slotBase));
    uint8_t activeSlots = min(port_controller_count[port], reservedSlots);

    for (uint8_t c = 0; c < activeSlots; ++c) {
      uint8_t i = slotBase + c;

      const uint8_t sourceKey = uint8_t(port * PCE_MAX_CTRL + c + 1);
      const bool sourceChanged = slotSourceKey[i] != sourceKey;
      if (sourceChanged) {
        resetClassicMouseMotion(i);
        setClassicMouseInput(i, false);
        slotSourceKey[i] = sourceKey;
      }
      const PceController& sc = pce[port]->getPceController(c);
      slotLastSeenMs[i] = millis();

      controller_state_t& frame = inputFrame(i);
      bool justConnected = !frame.connected;
      if (justConnected) {
        setInputFrameConnected(i, true);
        setUpdated(i);
      }

      PceDeviceType_Enum observedType = sc.deviceType();
#ifdef ENABLE_EXPERIMENTAL_CONSOLE_MOUSE
      if (mouseType[port][c]) observedType = PCE_DEVICE_MOUSE;
      setClassicMouseInput(i, observedType == PCE_DEVICE_MOUSE);

#endif
      const PceDeviceType_Enum previousType = dtype[i];
      const PceDeviceType_Enum stableType =
        stabilizeDeviceType(i, observedType, justConnected);
      input_pce_debug_update_slot(i, (uint8_t)stableType, (uint8_t)observedType,
                                  (uint8_t)pendingDtype[i], pendingDtypeCount[i],
                                  port, c);
      const bool typeChanged = (previousType != stableType);
      if (typeChanged) resetClassicMouseMotion(i);
#ifdef ENABLE_EXPERIMENTAL_CONSOLE_MOUSE
      if (observedType == PCE_DEVICE_MOUSE && sweepFresh[port] && sweepValid[port][c]) {
        const PceMouseSweep& sample = mouseSweep[port];
        // PCE X grows left and Y grows up (BlueRetro wire notes; the owner's
        // mouse moved the pointer the wrong way vertically, 2026-11-15). The
        // mouse counts coarsely, so its motion is scaled for a PC pointer.
        const int16_t gain = pceMouseGain;
        const int16_t dx = int16_t(pceMouseAxis(sample.data[c][0], sample.data[c][1]) * gain);
        const int16_t dy = int16_t(pceMouseAxis(sample.data[c][2], sample.data[c][3]) * gain);
        queueClassicMouseMotion(i, dx, dy);
        if (dx || dy) setUpdated(i);
      }
#endif
      const bool typeObservationPending = (observedType != stableType) && !typeChanged;
      const bool stateChanged = stableType != PCE_DEVICE_MOUSE && sc.stateChanged() && !typeObservationPending;

      if (stateChanged || justConnected || typeChanged || sourceChanged
#ifdef ENABLE_EXPERIMENTAL_CONSOLE_MOUSE
          || (stableType == PCE_DEVICE_MOUSE && sweepFresh[port] && sweepValid[port][c])
#endif
      ) {
        resetState(i);
        if (sc.deviceJustChanged() || justConnected || typeChanged || sourceChanged) {
          setInputFrameConnected(i, stableType != PCE_DEVICE_NONE);
          switch (stableType) {
            case PCE_DEVICE_MOUSE:
              setInputFrameTypeName(i, "PCE Mouse");
              break;
            case PCE_DEVICE_PAD2:
              setInputFrameTypeName(i, "2-Button");
              break;
            case PCE_DEVICE_PAD6:
              setInputFrameTypeName(i, "6-Button");
              break;
            default:
              clearInputFrameTypeName(i);
              break;
          }
        }

        switch (stableType) {
          case PCE_DEVICE_NONE:
          case PCE_DEVICE_NOTSUPPORTED:
            break;
          case PCE_DEVICE_MOUSE:
#ifdef ENABLE_EXPERIMENTAL_CONSOLE_MOUSE
            if (sweepFresh[port] && sweepValid[port][c]) {
              const PceMouseSweep& sample = mouseSweep[port];
              const int16_t mouseX = int16_t(pceMouseAxis(sample.data[c][0], sample.data[c][1]) * pceMouseGain);
              frame.mouse_x = mouseX > 127 ? 127 : (mouseX < -127 ? -127 : mouseX);
              const int16_t mouseY = int16_t(pceMouseAxis(sample.data[c][2], sample.data[c][3]) * pceMouseGain);
              frame.mouse_y = mouseY > 127 ? 127 : (mouseY < -127 ? -127 : mouseY);
              frame.digital_buttons = mapDigitalToButtons(PCE_DEVICE_PAD2, uint16_t(sample.buttons[c][0] << 4) | 0x0f);
              frame.HAS_BTN_START = 1;
              frame.HAS_BTN_SELECT = 1;
              setInputFrameConnected(i, true);
            }
#endif
            break;
          case PCE_DEVICE_PAD6:
          case PCE_DEVICE_PAD2:
            frame.HAS_BTN_START = 1;
            frame.HAS_BTN_SELECT = 1;
            frame.digital_buttons = mapDigitalToButtons(stableType, sc.currentState.digital);
            setInputFrameConnected(i, true);
            break;
        }
        setUpdated(i);

        if (i == 0) {
          stageWebhidRawData(stableType, sc.currentState.digital, port, c);
        }
      }
    }

    for (uint8_t stale = activeSlots; stale < reservedSlots; ++stale) {
      uint8_t i = slotBase + stale;
      if (dtype[i] != PCE_DEVICE_NONE) {
        uint32_t now_ms = millis();
        if (slotLastSeenMs[i] != 0 && (now_ms - slotLastSeenMs[i]) < SLOT_DISCONNECT_DEBOUNCE_MS) {
          continue;
        }
        dtype[i] = PCE_DEVICE_NONE;
        clearPendingDeviceType(i);
        input_pce_debug_clear_slot(i);
        slotLastSeenMs[i] = 0;
        slotSourceKey[i] = 0;
        resetClassicMouseMotion(i);
        setInputFrameConnected(i, false);
        clearInputFrameTypeName(i);
        setUpdated(i);
      }
    }
    slotBase += reservedSlots;
  }

  while (slotBase < MAX_USB_OUT) {
    if (dtype[slotBase] != PCE_DEVICE_NONE) {
      uint32_t now_ms = millis();
      if (slotLastSeenMs[slotBase] != 0 && (now_ms - slotLastSeenMs[slotBase]) < SLOT_DISCONNECT_DEBOUNCE_MS) {
        ++slotBase;
        continue;
      }
      dtype[slotBase] = PCE_DEVICE_NONE;
      clearPendingDeviceType(slotBase);
      input_pce_debug_clear_slot(slotBase);
      slotLastSeenMs[slotBase] = 0;
      slotSourceKey[slotBase] = 0;
      resetClassicMouseMotion(slotBase);
      setInputFrameConnected(slotBase, false);
      clearInputFrameTypeName(slotBase);
      setUpdated(slotBase);
    }
    ++slotBase;
  }

  return endPollCycle();
}

void RZInputPce::afterOutputFrameSent(bool polled, bool updated) {
  (void)polled;
  (void)updated;
  flushPendingWebhidRawData();
}
