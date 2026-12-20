#include "Input_UsbBt.h"

#ifdef ENABLE_INPUT_USB_BT

#include <atomic>
#include <cstdio>
#include <cstring>

#include "../../core/controller_delivery_state.h"
#include "../../core/controller_frame_state.h"
#include "../../core/controller_settings_state.h"
#include "../../core/controller_feedback_config.h"
#include "../../core/device_runtime_state.h"
#include "../../core/rumble_test_runtime.h"
#include "../../menu/menu_ui_state.h"
#include "../../output/bluetooth/modern2usb_bt_output.h"
#include "../../output/output_runtime_state.h"
#include "../../output/runtime/input_runtime_output_bridge.h"
#include "../esp32_spi/esp32_spi_protocol.h"
#include "../runtime/input_frame_runtime.h"
#if defined(ADAPT_CAP_JVS_DUAL_ROLE)
#include "../../features/jvs_dual_role/jvs_dual_role_runtime.h"
#endif
#include "usb_bt_identity.h"
#include "usb_bt_single_player_router.h"

#ifdef ENABLE_EXPERIMENTAL_XBOXONE_OUTPUT
extern "C" bool xboxone_windows_multi_enabled();
#endif

static_assert(USB_BT_COMPOSITE_PLAYER_COUNT <= MAX_USB_OUT,
              "USB + BT logical players must fit the neutral frame array");

namespace {

UsbBtSlotOwner publishedOwners[USB_BT_COMPOSITE_PLAYER_COUNT] = {};
UsbBtSinglePlayerRouter singlePlayerRouter;
bool handoverReportActive = false;

void clearFrame(controller_state_t& frame) {
  frame = {};
  frame.sticks_precision_bits = ANALOG_STICK_PRECISION_16;
}

bool ownerChanged(const UsbBtSlotOwner& before, const UsbBtSlotOwner& after) {
  return before.source != after.source || before.source_slot != after.source_slot;
}

void buildUsbPreferredLogicalSlots(
    uint8_t (&preferred)[USB_BT_COMPOSITE_PLAYER_COUNT]) {
  for (uint8_t slot = 0; slot < USB_BT_COMPOSITE_PLAYER_COUNT; ++slot) {
    preferred[slot] = USB_BT_COMPOSITE_NO_SLOT;
  }

#if defined(ADAPT_USB_HOST_LEFT_ROOT_PORT) && defined(ADAPT_USB_HOST_RIGHT_ROOT_PORT)
  uint8_t selected[2] = {USB_BT_COMPOSITE_NO_SLOT,
                         USB_BT_COMPOSITE_NO_SLOT};
  uint32_t selectedOrder[2] = {0, 0};
  for (uint8_t sourceSlot = 0;
       sourceSlot < USB_BT_COMPOSITE_PLAYER_COUNT; ++sourceSlot) {
    const usb_input_device_t* device = get_usb_device(sourceSlot);
    if (device == nullptr || !device->connected) continue;
    uint8_t logical = USB_BT_COMPOSITE_NO_SLOT;
    if (device->topology_root_port == ADAPT_USB_HOST_LEFT_ROOT_PORT) logical = 0;
    if (device->topology_root_port == ADAPT_USB_HOST_RIGHT_ROOT_PORT) logical = 1;
    if (logical >= 2) continue;
    if (selected[logical] == USB_BT_COMPOSITE_NO_SLOT ||
        (device->connection_order != 0 &&
         (selectedOrder[logical] == 0 ||
          device->connection_order < selectedOrder[logical]))) {
      selected[logical] = sourceSlot;
      selectedOrder[logical] = device->connection_order;
    }
  }
  for (uint8_t logical = 0; logical < 2; ++logical) {
    if (selected[logical] < USB_BT_COMPOSITE_PLAYER_COUNT) {
      preferred[selected[logical]] = logical;
    }
  }
#endif
}

void publishOwners(const UsbBtSlotAllocator& allocator) {
  for (uint8_t logical = 0; logical < USB_BT_COMPOSITE_PLAYER_COUNT; ++logical) {
    publishedOwners[logical] = allocator.owner(logical);
  }
}

uint8_t suppressDuplicateSonyBluetoothSources(
    UsbBtSlotAllocator& allocator, uint8_t usbMask, uint8_t bluetoothMask,
    const Esp32SpiRuntimeStatus& bluetoothStatus, uint8_t& sameControllerHandoffs) {
  uint8_t filteredMask = bluetoothMask;
  for (uint8_t bluetoothSlot = 0;
       bluetoothSlot < USB_BT_COMPOSITE_PLAYER_COUNT; ++bluetoothSlot) {
    if ((bluetoothMask & static_cast<uint8_t>(1u << bluetoothSlot)) == 0) {
      continue;
    }
    const uint8_t bluetoothType =
        bluetoothStatus.controller_type[bluetoothSlot];
    if (bluetoothType != ESP32_SPI_CONTROLLER_DUALSHOCK3 &&
        bluetoothType != ESP32_SPI_CONTROLLER_DUALSHOCK4 &&
        bluetoothType != ESP32_SPI_CONTROLLER_DUALSENSE) {
      continue;
    }

    for (uint8_t usbSlot = 0;
         usbSlot < USB_BT_COMPOSITE_PLAYER_COUNT; ++usbSlot) {
      if ((usbMask & static_cast<uint8_t>(1u << usbSlot)) == 0) continue;
      const usb_input_device_t* usb = get_usb_device(usbSlot);
      const bool matchingSonyFamily =
          usb != nullptr &&
          ((bluetoothType == ESP32_SPI_CONTROLLER_DUALSHOCK3 &&
            usb->report.CONFIG.DEVICE_TYPE == DEVICE_TYPE_PS3) ||
           (bluetoothType == ESP32_SPI_CONTROLLER_DUALSHOCK4 &&
            usb->report.CONFIG.DEVICE_TYPE == DEVICE_TYPE_PS4) ||
           (bluetoothType == ESP32_SPI_CONTROLLER_DUALSENSE &&
            usb->report.CONFIG.DEVICE_TYPE == DEVICE_TYPE_PS5));
      if (!matchingSonyFamily || !usb->identity_valid ||
          !usbBtIdentityMatches(usb->identity_addr,
                                bluetoothStatus.identity_addr[bluetoothSlot])) {
        continue;
      }

      const uint8_t logical = allocator.logicalSlot(USB_BT_INPUT_BLUETOOTH, bluetoothSlot);
      if (allocator.handoff(USB_BT_INPUT_BLUETOOTH, bluetoothSlot,
                            USB_BT_INPUT_USB, usbSlot)) {
        sameControllerHandoffs |= 1u << logical;
      }
      filteredMask &= static_cast<uint8_t>(~(1u << bluetoothSlot));
      break;
    }
  }
  return filteredMask;
}

}  // namespace

bool usbBtUsesSinglePlayerOutput(outputMode_t mode) {
#ifdef ENABLE_EXPERIMENTAL_XBOXONE_OUTPUT
  if (mode == OUTPUT_XBOXONE && xboxone_windows_multi_enabled()) return false;
#endif
  return get_max_output_for_mode(mode) == 1;
}

bool usbBtSinglePlayerOutput() {
  return deviceMode == RZORD_USB && !modern2usbBtOutputIsActive() &&
      usbBtUsesSinglePlayerOutput(get_effective_output_mode());
}

uint8_t usbBtActivePlayer() {
  return usbBtSinglePlayerOutput() ? singlePlayerRouter.active() : USB_BT_COMPOSITE_NO_SLOT;
}

uint8_t usbBtSinglePlayerSourcePort() {
  const uint8_t active = singlePlayerRouter.active();
  return active < USB_BT_COMPOSITE_PLAYER_COUNT ? active : 0;
}

bool usbBtHandoverReportActive() { return handoverReportActive; }
bool usbBtHandoverPending() { return usbBtSinglePlayerOutput() && singlePlayerRouter.neutralPending(); }

UsbBtHandoverReport::UsbBtHandoverReport(uint8_t sourcePort)
    : source_(sourcePort), neutral_(usbBtHandoverPending() && !controller_frame_delivery_deferred) {
  if (!neutral_) return;
  previous_ = controllerFrameConst(source_);
  neutralizeInputFrameState(controllerFrame(source_));
  handoverReportActive = true;
}

UsbBtHandoverReport::~UsbBtHandoverReport() {
  if (!neutral_) return;
  handoverReportActive = false;
  controllerFrame(source_) = previous_;
  // Every successful persona send clears the delivery bit. An endpoint busy
  // or a signing retry leaves the neutral ahead of the new owner's input.
  if (controllerFrameNeedsDelivery(source_)) return;
  singlePlayerRouter.neutralSubmitted();
  if (previous_.connected) requestControllerFrameDelivery(source_);
}

UsbBtSlotOwner usbBtLogicalPlayerOwner(uint8_t logicalPlayer) {
  return logicalPlayer < USB_BT_COMPOSITE_PLAYER_COUNT
      ? publishedOwners[logicalPlayer]
      : UsbBtSlotOwner{};
}

#if defined(ADAPT_FEATURE_NATIVE_PS3_OUTPUT) && defined(ADAPT_CAP_ESP32_CONTROLLER_BRIDGE) && \
    defined(ADAPT_CAP_MULTI_SOURCE_CONTROLLER_INPUT)
constexpr uint32_t kPs3PowerOffPending = 1u << 31;
constexpr uint32_t kPs3PowerOffRequestMaxAgeMs = 30;
static std::atomic<uint32_t> ps3PowerOffRequest{0};

extern "C" void requestPs3ControllerPowerOff() {
  // TinyUSB can run this from its IRQ. Publish only an event here, since the
  // input poll owns controller frames, slot selection and the SPI queue.
  ps3PowerOffRequest.store(kPs3PowerOffPending | millis(), std::memory_order_relaxed);
}

static void servicePs3ControllerPowerOff() {
  if (ps3PowerOffRequest.load(std::memory_order_relaxed) == 0) return;
  const uint32_t timestamp = ps3PowerOffRequest.exchange(0, std::memory_order_relaxed);
  const uint32_t elapsed = (millis() - timestamp) & ~kPs3PowerOffPending;
  if (timestamp == 0 || elapsed >= kPs3PowerOffRequestMaxAgeMs ||
      get_effective_output_mode() != OUTPUT_PS3) return;

  const uint8_t player = usbBtActivePlayer();
  if (player >= USB_BT_COMPOSITE_PLAYER_COUNT || usbBtHandoverPending() ||
      !controllerFrameConst(player).connected) return;
  const UsbBtSlotOwner owner = usbBtLogicalPlayerOwner(player);
  if (owner.source == USB_BT_INPUT_BLUETOOTH) {
    esp32SpiRequestDisconnectPad(owner.source_slot);
  }
}
#endif

bool usbBtGetPlayerInfo(uint8_t logicalPlayer, UsbBtPlayerInfo* info) {
  if (info == nullptr || logicalPlayer >= USB_BT_COMPOSITE_PLAYER_COUNT) {
    return false;
  }
  *info = {};
  const UsbBtSlotOwner owner = publishedOwners[logicalPlayer];
  info->source = owner.source;
  info->source_slot = owner.source_slot;
  const controller_state_t& frame = controllerFrameConst(logicalPlayer);
  info->connected = frame.connected;
  strncpy(info->type_name, frame.controller_type_name,
          sizeof(info->type_name) - 1u);
  if (owner.source == USB_BT_INPUT_USB &&
      owner.source_slot < USB_BT_COMPOSITE_PLAYER_COUNT) {
    const usb_input_device_t* device = get_usb_device(owner.source_slot);
    if (device != nullptr) {
      info->device_type = device->report.CONFIG.DEVICE_TYPE;
      info->vid = device->vid;
      info->pid = device->pid;
    }
  } else if (owner.source == USB_BT_INPUT_BLUETOOTH &&
             owner.source_slot < USB_BT_COMPOSITE_PLAYER_COUNT) {
    const Esp32SpiRuntimeStatus status = esp32SpiRuntimeStatus();
    info->device_type = status.controller_type[owner.source_slot];
    info->battery_percent = status.battery_percent[owner.source_slot];
  }
  return true;
}

bool usbBtPlayerHasSavedDinputMapping(uint8_t logicalPlayer) {
  const UsbBtSlotOwner owner = usbBtLogicalPlayerOwner(logicalPlayer);
  return owner.source == USB_BT_INPUT_USB &&
         owner.source_slot < MAX_USB_DEVICES &&
         inputusb_generic_has_saved_mapping(owner.source_slot);
}

bool usbBtPlayerCanMapDinput(uint8_t logicalPlayer) {
  const UsbBtSlotOwner owner = usbBtLogicalPlayerOwner(logicalPlayer);
  return owner.source == USB_BT_INPUT_USB &&
         owner.source_slot < MAX_USB_DEVICES &&
         inputusb_generic_can_map(owner.source_slot);
}

bool usbBtCapturePlayerDinputMapping(
    uint8_t logicalPlayer, usb_hid_mapping_target_t* target) {
  if (target == nullptr) {
    return false;
  }
  const UsbBtSlotOwner owner = usbBtLogicalPlayerOwner(logicalPlayer);
  return owner.source == USB_BT_INPUT_USB &&
         owner.source_slot < MAX_USB_DEVICES &&
         inputusb_generic_capture_mapping(owner.source_slot, target);
}

bool usbBtResetCapturedDinputMapping(
    const usb_hid_mapping_target_t* target) {
  return inputusb_generic_reset_mapping(target);
}

bool usbBtPrepareCapturedDinputRemap(
    const usb_hid_mapping_target_t* target) {
  return inputusb_generic_prepare_remap(target);
}

uint8_t usbBtPlayerRumbleMotorCount(uint8_t logicalPlayer) {
  UsbBtPlayerInfo info{};
  if (!usbBtGetPlayerInfo(logicalPlayer, &info) || !info.connected) return 0;
  if (info.source == USB_BT_INPUT_USB) {
    return info.device_type == DEVICE_TYPE_XINPUT ||
           info.device_type == DEVICE_TYPE_XID ||
           info.device_type == DEVICE_TYPE_PS3 ||
           info.device_type == DEVICE_TYPE_PS4 ||
           info.device_type == DEVICE_TYPE_PS5 ||
           info.device_type == DEVICE_TYPE_SWITCH ? 2 : 0;
  }
  if (info.source == USB_BT_INPUT_BLUETOOTH) {
    switch (info.device_type) {
      case ESP32_SPI_CONTROLLER_DUALSHOCK3:
      case ESP32_SPI_CONTROLLER_DUALSHOCK4:
      case ESP32_SPI_CONTROLLER_DUALSENSE:
      case ESP32_SPI_CONTROLLER_SWITCH:
      case ESP32_SPI_CONTROLLER_SWITCH_JOYCON:
      case ESP32_SPI_CONTROLLER_SWITCH2:
      case ESP32_SPI_CONTROLLER_XBOX:
        return 2;
      case ESP32_SPI_CONTROLLER_WII:
      case ESP32_SPI_CONTROLLER_WII_U_PRO:
      case ESP32_SPI_CONTROLLER_SWITCH_N64:
      case ESP32_SPI_CONTROLLER_SWITCH_NES:
      case ESP32_SPI_CONTROLLER_SWITCH_SNES:
      case ESP32_SPI_CONTROLLER_SWITCH_GENESIS:
        return 1;
      default:
        return 0;
    }
  }
  return 0;
}

bool usbBtPlayerSupportsRgbLed(uint8_t logicalPlayer) {
  UsbBtPlayerInfo info{};
  if (!usbBtGetPlayerInfo(logicalPlayer, &info) || !info.connected) {
    return false;
  }
  if (info.source == USB_BT_INPUT_USB) {
    return info.device_type == DEVICE_TYPE_PS4 ||
           info.device_type == DEVICE_TYPE_PS5;
  }
  if (info.source == USB_BT_INPUT_BLUETOOTH) {
    return info.device_type == ESP32_SPI_CONTROLLER_DUALSHOCK4 ||
           info.device_type == ESP32_SPI_CONTROLLER_DUALSENSE;
  }
  return false;
}

RZInputUsbBt::RZInputUsbBt() : RZInputModule() {}

const char* RZInputUsbBt::getUsbId() {
  return "RZRUsbBt";
}

void RZInputUsbBt::configureBcdDeviceVersion() {
  bcd_device_version.platform = 0;
  bcd_device_version.platform_sub = 0;
}

const char* RZInputUsbBt::getDescription() {
  static char description[20];
  uint8_t usb_count = 0;
  uint8_t bluetooth_count = 0;
  for (uint8_t slot = 0; slot < USB_BT_COMPOSITE_PLAYER_COUNT; ++slot) {
    if (usb_frames_[slot].connected) {
      ++usb_count;
    }
    if (bluetooth_frames_[slot].connected) {
      ++bluetooth_count;
    }
  }
  snprintf(description, sizeof(description), "USB+BT U:%u B:%u",
           (unsigned)usb_count, (unsigned)bluetooth_count);
  return description;
}

void RZInputUsbBt::captureSourceFrames(
    controller_state_t (&destination)[MAX_USB_OUT]) {
  for (uint8_t slot = 0; slot < MAX_USB_OUT; ++slot) {
    destination[slot] = inputFrame(slot);
  }
}

void RZInputUsbBt::restoreSourceFrames(
    const controller_state_t (&source)[MAX_USB_OUT]) {
  for (uint8_t slot = 0; slot < MAX_USB_OUT; ++slot) {
    inputFrame(slot) = source[slot];
  }
}

uint8_t RZInputUsbBt::connectedMask(
    const controller_state_t (&source)[MAX_USB_OUT]) const {
  uint8_t mask = 0;
  for (uint8_t slot = 0; slot < USB_BT_COMPOSITE_PLAYER_COUNT; ++slot) {
    if (source[slot].connected) {
      mask |= static_cast<uint8_t>(1u << slot);
    }
  }
  return mask;
}

void RZInputUsbBt::routeLogicalRumbleToSource(
    UsbBtInputSource source,
    const uint8_t (&logical_left)[MAX_USB_OUT],
    const uint8_t (&logical_right)[MAX_USB_OUT]) {
  const bool singlePlayer = usbBtSinglePlayerOutput();
  const uint8_t active = singlePlayerRouter.active();
  for (uint8_t source_slot = 0; source_slot < MAX_USB_OUT; ++source_slot) {
    rumble_left[source_slot] = 0;
    rumble_right[source_slot] = 0;
    if (source_slot >= USB_BT_COMPOSITE_PLAYER_COUNT) {
      continue;
    }

    const uint8_t logical = allocator_.logicalSlot(source, source_slot);
    uint8_t feedbackPlayer = source_slot;
    if (logical != USB_BT_COMPOSITE_NO_SLOT && logical < MAX_USB_OUT) {
      if (!singlePlayer) {
        feedbackPlayer = logical;
        rumble_left[source_slot] = logical_left[logical];
        rumble_right[source_slot] = logical_right[logical];
      } else {
        const bool drivesHost = logical == active;
        feedbackPlayer = drivesHost ? 0 : CONTROLLER_FEEDBACK_NO_PLAYER;
        if (!rumbleRuntimeGetTestFeedback(logical, rumble_left[source_slot], rumble_right[source_slot]) &&
            drivesHost && !singlePlayerRouter.neutralPending()) {
          rumbleRuntimeGetHostFeedback(0, rumble_left[source_slot], rumble_right[source_slot]);
        }
      }
    } else if (singlePlayer) {
      feedbackPlayer = CONTROLLER_FEEDBACK_NO_PLAYER;
    }
    if (source == USB_BT_INPUT_USB) {
      input_usb_set_logical_player_for_device(source_slot, feedbackPlayer);
    } else {
      esp32SpiSetLogicalPlayerForSource(source_slot, feedbackPlayer);
    }
  }
}

void RZInputUsbBt::buildAggregateFrames(
    controller_state_t (&aggregate)[MAX_USB_OUT]) const {
  for (uint8_t logical = 0; logical < MAX_USB_OUT; ++logical) {
    clearFrame(aggregate[logical]);
    if (logical >= USB_BT_COMPOSITE_PLAYER_COUNT) {
      continue;
    }

    const UsbBtSlotOwner owner = allocator_.owner(logical);
    if (owner.source_slot >= USB_BT_COMPOSITE_PLAYER_COUNT) {
      continue;
    }
    if (owner.source == USB_BT_INPUT_USB) {
      aggregate[logical] = usb_frames_[owner.source_slot];
    } else if (owner.source == USB_BT_INPUT_BLUETOOTH) {
      aggregate[logical] = bluetooth_frames_[owner.source_slot];
    }
  }
}

void RZInputUsbBt::setup() {
  allocator_.reset();
  singlePlayerRouter = {};
  publishOwners(allocator_);
  bluetooth_updated_pending_ = false;
  for (uint8_t slot = 0; slot < MAX_USB_OUT; ++slot) {
    clearFrame(usb_frames_[slot]);
    clearFrame(bluetooth_frames_[slot]);
  }

  setInputPortCount(USB_BT_COMPOSITE_PLAYER_COUNT);
  restoreSourceFrames(usb_frames_);
  usb_input_.setup();
  captureSourceFrames(usb_frames_);

  setInputPortCount(USB_BT_COMPOSITE_PLAYER_COUNT);
  restoreSourceFrames(bluetooth_frames_);
  bluetooth_input_.setup();
  captureSourceFrames(bluetooth_frames_);

  for (uint8_t slot = 0; slot < MAX_USB_OUT; ++slot) {
    clearFrame(inputFrame(slot));
  }
  setInputPortCount(USB_BT_COMPOSITE_PLAYER_COUNT);
  pollInterval = 1000;
}

void RZInputUsbBt::setup2() {
  controller_state_t aggregate[MAX_USB_OUT];
  captureSourceFrames(aggregate);

  setInputPortCount(USB_BT_COMPOSITE_PLAYER_COUNT);
  restoreSourceFrames(usb_frames_);
  usb_input_.setup2();
  captureSourceFrames(usb_frames_);

  setInputPortCount(USB_BT_COMPOSITE_PLAYER_COUNT);
  restoreSourceFrames(bluetooth_frames_);
  bluetooth_input_.setup2();
  captureSourceFrames(bluetooth_frames_);

  restoreSourceFrames(aggregate);
  setInputPortCount(USB_BT_COMPOSITE_PLAYER_COUNT);
  pollInterval = 1000;
}

bool RZInputUsbBt::poll() {
#if defined(ADAPT_FEATURE_NATIVE_PS3_OUTPUT) && defined(ADAPT_CAP_ESP32_CONTROLLER_BRIDGE) && \
    defined(ADAPT_CAP_MULTI_SOURCE_CONTROLLER_INPUT)
  // Read the previously published owner before swapping in per-source frames.
  servicePs3ControllerPowerOff();
#endif
  controller_state_t previous[MAX_USB_OUT];
  controller_state_t aggregate[MAX_USB_OUT];
  uint8_t logical_rumble_left[MAX_USB_OUT];
  uint8_t logical_rumble_right[MAX_USB_OUT];
  bool prior_delivery[MAX_USB_OUT];
  UsbBtSlotOwner prior_owners[USB_BT_COMPOSITE_PLAYER_COUNT];

  captureSourceFrames(previous);
  for (uint8_t slot = 0; slot < MAX_USB_OUT; ++slot) {
    logical_rumble_left[slot] = rumble_left[slot];
    logical_rumble_right[slot] = rumble_right[slot];
    prior_delivery[slot] = controllerFrameNeedsDelivery(slot);
    if (slot < USB_BT_COMPOSITE_PLAYER_COUNT) {
      prior_owners[slot] = allocator_.owner(slot);
    }
  }

  setInputPortCount(USB_BT_COMPOSITE_PLAYER_COUNT);
  restoreSourceFrames(usb_frames_);
  routeLogicalRumbleToSource(USB_BT_INPUT_USB,
                             logical_rumble_left, logical_rumble_right);
  const bool usb_updated = usb_input_.poll();
  captureSourceFrames(usb_frames_);

  const bool bluetooth_updated = bluetooth_updated_pending_;
  bluetooth_updated_pending_ = false;
  const Esp32SpiRuntimeStatus bluetoothStatus = esp32SpiRuntimeStatus();
  if (modern2usbBtOutputIsActive()) {
    // While the RP transport is latched to BLE output, always overwrite the
    // selected wired source with the SPI status, including zeros after ESP/SPI
    // loss, so a stale nonzero motor command cannot remain latched.
    for (uint8_t slot = 0; slot < MAX_USB_OUT; ++slot) {
      logical_rumble_left[slot] = 0;
      logical_rumble_right[slot] = 0;
    }
    const uint8_t outputSource = modern2usbBtOutputSourceSlot();
    if (outputSource < MAX_USB_OUT &&
        bluetoothStatus.bt_output_active &&
        bluetoothStatus.bt_output_status_valid) {
      logical_rumble_left[outputSource] =
          bluetoothStatus.bt_output_rumble_left;
      logical_rumble_right[outputSource] =
          bluetoothStatus.bt_output_rumble_right;
    }
  }
  const uint8_t usbMask = connectedMask(usb_frames_);
  const uint8_t bluetoothMask = connectedMask(bluetooth_frames_);
  uint8_t sameControllerHandoffs = 0;
  const uint8_t filteredBluetoothMask =
      suppressDuplicateSonyBluetoothSources(
          allocator_, usbMask, bluetoothMask, bluetoothStatus, sameControllerHandoffs);

  uint8_t usbPreferred[USB_BT_COMPOSITE_PLAYER_COUNT];
  buildUsbPreferredLogicalSlots(usbPreferred);
  allocator_.updateSourceWithPreferences(
      USB_BT_INPUT_USB, usbMask, usbPreferred);
  allocator_.updateSource(USB_BT_INPUT_BLUETOOTH,
                          filteredBluetoothMask);

  for (uint8_t slot = 0; slot < MAX_USB_OUT; ++slot) {
    rumble_left[slot] = logical_rumble_left[slot];
    rumble_right[slot] = logical_rumble_right[slot];
    if (prior_delivery[slot]) {
      requestControllerFrameDelivery(slot);
    } else {
      completeControllerFrameDelivery(slot);
    }
  }

  buildAggregateFrames(aggregate);
#if defined(ADAPT_CAP_JVS_DUAL_ROLE)
  const bool jvs_updated = jvsDualRoleMergeMasterFrames(aggregate);
#else
  constexpr bool jvs_updated = false;
#endif
  uint8_t changedOwners = 0;
  uint8_t homeHeld = 0;
  for (uint8_t logical = 0; logical < USB_BT_COMPOSITE_PLAYER_COUNT; ++logical) {
    if (aggregate[logical].connected && aggregate[logical].HOME) homeHeld |= 1u << logical;
    if (ownerChanged(prior_owners[logical], allocator_.owner(logical))) changedOwners |= 1u << logical;
  }
  if (singlePlayerRouter.update(usbBtSinglePlayerOutput(), !menuOwnsControllerInput(),
                                connectedMask(aggregate), changedOwners & ~sameControllerHandoffs, homeHeld)) {
    rumbleRuntimeSetHostFeedback(0, 0, 0, false);
    requestControllerFrameDelivery(usbBtSinglePlayerSourcePort());
  }
  for (uint8_t logical = 0; logical < USB_BT_COMPOSITE_PLAYER_COUNT; ++logical) {
    if (singlePlayerRouter.consumedHome() & (1u << logical)) aggregate[logical].HOME = false;
  }
  publishOwners(allocator_);
  restoreSourceFrames(aggregate);
  setInputPortCount(USB_BT_COMPOSITE_PLAYER_COUNT);
  pollInterval = 1000;

  // Child drivers own their local poll bookkeeping. Rebuild the public poll
  // result exclusively from unified logical frames and ownership changes.
  beginPollCycle();
  bool aggregate_updated = false;
  for (uint8_t logical = 0; logical < USB_BT_COMPOSITE_PLAYER_COUNT; ++logical) {
    const bool frame_changed =
        std::memcmp(&previous[logical], &aggregate[logical],
                    sizeof(controller_state_t)) != 0;
    const bool source_changed =
        ownerChanged(prior_owners[logical], allocator_.owner(logical));
    if (frame_changed || source_changed) {
      markInputFrameUpdated(logical);
      aggregate_updated = true;
    }
  }
  if (!aggregate_updated && (usb_updated || bluetooth_updated || jvs_updated)) {
    markPollUpdated();
  }
  return endPollCycle();
}

void RZInputUsbBt::afterOutputFrameSent(bool polled, bool updated) {
  (void)updated;
  if (!polled) {
    return;
  }

  controller_state_t aggregate[MAX_USB_OUT];
  uint8_t logical_rumble_left[MAX_USB_OUT];
  uint8_t logical_rumble_right[MAX_USB_OUT];
  bool prior_delivery[MAX_USB_OUT];

  captureSourceFrames(aggregate);
  for (uint8_t slot = 0; slot < MAX_USB_OUT; ++slot) {
    logical_rumble_left[slot] = rumble_left[slot];
    logical_rumble_right[slot] = rumble_right[slot];
    prior_delivery[slot] = controllerFrameNeedsDelivery(slot);
  }

  // The wired frame has already been submitted to the output transport.
  // Service the blocking full-duplex ESP32 exchange afterward so it cannot
  // delay USB input-to-output latency, while the resulting Bluetooth frame is
  // ready for the next 1 ms aggregate cycle.
  setInputPortCount(USB_BT_COMPOSITE_PLAYER_COUNT);
  restoreSourceFrames(bluetooth_frames_);
  routeLogicalRumbleToSource(USB_BT_INPUT_BLUETOOTH,
                             logical_rumble_left, logical_rumble_right);
  const bool bluetooth_updated = bluetooth_input_.poll();
  bluetooth_updated_pending_ |= bluetooth_updated;
  captureSourceFrames(bluetooth_frames_);

  restoreSourceFrames(aggregate);
  setInputPortCount(USB_BT_COMPOSITE_PLAYER_COUNT);
  bluetooth_input_.afterOutputFrameSent(true, bluetooth_updated);
  for (uint8_t slot = 0; slot < MAX_USB_OUT; ++slot) {
    rumble_left[slot] = logical_rumble_left[slot];
    rumble_right[slot] = logical_rumble_right[slot];
    if (prior_delivery[slot]) {
      requestControllerFrameDelivery(slot);
    } else {
      completeControllerFrameDelivery(slot);
    }
  }
  pollInterval = 1000;
}

#endif
