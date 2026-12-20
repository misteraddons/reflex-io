/*
 * SPDX-License-Identifier: MIT
 * SPDX-FileCopyrightText: Copyright (c) 2026 amccomb
 *
 * Nonblocking USB loader for the MT76 radio in Microsoft's 045E:02FE Xbox
 * Wireless Adapter. The proprietary radio image is supplied locally and is
 * never stored in this repository. Register values and wire framing are public
 * hardware-protocol facts; this state machine is an independent implementation.
 */

#include "usb_xbox_wireless_adapter.h"

#if defined(ENABLE_XBOX_WIRELESS_ADAPTER_FIRMWARE_LAB)

#include <hardware/timer.h>
#include <host/hcd.h>
#include <host/usbh.h>
#include <host/usbh_pvt.h>
#include <string.h>

#include "xbox_wireless_firmware.inc"

namespace {

constexpr uint16_t kMicrosoftVid = 0x045E;
constexpr uint16_t kAdapterPid = 0x02FE;
constexpr uint8_t kVendorDeviceMode = 0x01;
constexpr uint8_t kVendorMultiWrite = 0x06;
constexpr uint8_t kVendorMultiRead = 0x07;
constexpr uint8_t kVendorWriteConfig = 0x46;
constexpr uint8_t kVendorReadConfig = 0x47;
constexpr uint16_t kLoadInterruptVectorBlock = 0x12;
constexpr uint16_t kResetInterruptVectorBlock = 0x01;

constexpr uint32_t kRfPatch = 0x0130;
constexpr uint32_t kUsbDmaConfig = 0x9018;
constexpr uint32_t kFcePseControl = 0x0800;
constexpr uint32_t kTxCpuBase = 0x09A0;
constexpr uint32_t kTxCpuMax = 0x09A4;
constexpr uint32_t kTxCpuIndex = 0x09A8;
constexpr uint32_t kFcePdmaConfig = 0x09C4;
constexpr uint32_t kFceSkipFs = 0x0A6C;
constexpr uint32_t kFceDmaAddress = 0x0230;
constexpr uint32_t kFceDmaLength = 0x0234;
constexpr uint32_t kInstructionMemory = 0x080000;
constexpr uint32_t kDataMemory = 0x110800;
constexpr uint32_t kUsbDmaTxRxEnable = (1u << 23) | (1u << 22);
constexpr uint32_t kTxInfoCpuTxPort = 2u << 27;
constexpr uint32_t kTxInfoCommandPacket = 1u << 30;
constexpr uint8_t kMcuCommandFunction = 1;
constexpr uint8_t kMcuCommandLoadCr = 2;
constexpr uint8_t kMcuCommandInternalFirmware = 3;
constexpr uint8_t kMcuCommandBurstWrite = 8;
constexpr uint8_t kMcuCommandPowerSaving = 20;
constexpr uint8_t kMcuCommandSwitchChannel = 30;
constexpr uint8_t kMcuCommandCalibration = 31;
constexpr uint8_t kFirmwareCommandMacAddress = 0;
constexpr uint8_t kFirmwareCommandAddClient = 1;
constexpr uint8_t kFirmwareCommandChannelCandidates = 7;
constexpr uint8_t kCalibrationTemperature = 2;
constexpr uint8_t kCalibrationRxDc = 3;
constexpr uint8_t kCalibrationRc = 4;
constexpr uint32_t kRegisterOffset = 0x410000;
constexpr uint32_t kEfuseControl = 0x0024;
constexpr uint32_t kEfuseDataBase = 0x0028;
constexpr uint32_t kCmbControl = 0x0020;
constexpr uint32_t kXoControl5 = 0x0114;
constexpr uint32_t kXoControl6 = 0x0118;
constexpr uint32_t kBbpAgc8 = 0x2320;
constexpr uint32_t kBbpAgc9 = 0x2324;
constexpr uint32_t kMacSystemControl = 0x1004;
constexpr uint32_t kMacAddressDw0 = 0x1008;
constexpr uint32_t kMacBssidDw0 = 0x1010;
constexpr uint32_t kRfBypass0 = 0x0504;
constexpr uint32_t kRfSetting0 = 0x050C;
constexpr uint32_t kBeaconTimeConfig = 0x1114;
constexpr uint32_t kBeaconBase = 0xC000;
constexpr uint32_t kWcidAddressBase = 0x1800;
constexpr uint32_t kWcidAddressStride = 8;
constexpr uint16_t kEfuseXtalTrim1 = 0x03A;
constexpr uint16_t kEfuseXtalTrim2 = 0x09E;
constexpr uint16_t kEfuseMacAddress = 0x004;
constexpr uint16_t kEfuseTxPower2G = 0x056;
constexpr uint16_t kEfuseTxPower5G = 0x062;
constexpr uint32_t kEfuseModeMask = 3u << 6;
constexpr uint32_t kEfuseAddressMask = 0x3FFu << 16;
constexpr uint32_t kEfuseKick = 1u << 30;
constexpr uint8_t kRadioCommandRetryLimit = 3;
constexpr uint32_t kRadioCommandDelayUs = 1000;
constexpr uint32_t kPairingWindowUs = 30000000;
constexpr uint8_t kBeaconPairingByte = 8;
// Pico-PIO-USB owns one full-speed transaction at a time. Keeping each
// continuously armed MT76 bulk-IN request to one endpoint packet avoids the
// host waiting for an aggregated 512-byte transfer while the adapter emits an
// event-sized packet. Larger WLAN records are reassembled above this transport
// boundary rather than relying on a multi-packet HCD request.
constexpr uint16_t kRadioReadPacketSize = 64;
// XOW uses the MT76 protocol maximum of 0x3800. Keep the complete framed
// transfer below the 64-byte endpoint boundary on RP2040 PIO USB: 48 bytes of
// firmware plus four-byte TXINFO and four-byte terminator make 56 bytes total.
// Exact 64-byte transfers can ACK through the FE1.1S without advancing FCE DMA;
// multi-packet requests can complete short.
constexpr uint32_t kProtocolChunkMax = 0x3800;
constexpr uint32_t kChunkSize = 0x0030;
static_assert(kChunkSize <= kProtocolChunkMax, "MT76 chunk exceeds protocol maximum");
constexpr uint8_t kChunkRetryLimit = 3;
constexpr uint8_t kControlRetryLimit = 3;
constexpr uint8_t kPollLimit = 50;
// Match xow's one-second firmware-start grace. Normal chunk completion keeps
// the shorter 500 ms bound; only the final IVB hand-off needs the full second.
constexpr uint8_t kFinalPollLimit = 100;
constexpr uint8_t kFirmwareStartRetryLimit = 3;
constexpr uint32_t kPollDelayUs = 10000;
constexpr uint32_t kFirmwareHeaderSize = 32;

enum LoaderOperation : uint8_t {
  OP_NONE = 0,
  OP_CHECK,
  OP_RESET_PATCH_READ,
  OP_RESET_PATCH_WRITE,
  OP_RESET_IVB,
  OP_RESET_POLL,
  OP_DMA_INIT,
  OP_BULK_CLEAR_HALT,
  OP_CHUNK_ADDR,
  OP_CHUNK_LEN,
  OP_CHUNK_POLL,
  OP_FINAL_ZERO,
  OP_FINAL_IVB,
  OP_FINAL_POLL,
  OP_RADIO_REGISTER_WRITE,
  OP_RADIO_EFUSE_CTRL_READ,
  OP_RADIO_EFUSE_CTRL_WRITE,
  OP_RADIO_EFUSE_POLL,
  OP_RADIO_EFUSE_DATA_READ,
  OP_RADIO_XO_CTRL5_READ,
  OP_RADIO_CONTROL_WRITE,
  OP_RADIO_BEACON_TIME_READ,
};

enum RadioInitPhase : uint8_t {
  RADIO_INIT_DISABLED = 0,
  RADIO_INIT_SELECT_RX = 1,
  RADIO_INIT_POWER_ON = 2,
  RADIO_INIT_LOAD_RF_BBP = 3,
  RADIO_INIT_REGISTER_WRITE = 4,
  RADIO_INIT_REGISTER_READY = 5,
  RADIO_INIT_EFUSE_CTRL_READ = 6,
  RADIO_INIT_EFUSE_CTRL_WRITE = 7,
  RADIO_INIT_EFUSE_POLL = 8,
  RADIO_INIT_EFUSE_DATA_READ = 9,
  RADIO_INIT_XO_CTRL5_READ = 10,
  RADIO_INIT_XO_CTRL5_WRITE = 11,
  RADIO_INIT_XO_CTRL6_WRITE = 12,
  RADIO_INIT_CMB_WRITE = 13,
  RADIO_INIT_AGC8_WRITE = 14,
  RADIO_INIT_AGC9_WRITE = 15,
  RADIO_INIT_MAC_EFUSE = 16,
  RADIO_INIT_MAC_BURST = 17,
  RADIO_INIT_BSSID_BURST = 18,
  RADIO_INIT_FIRMWARE_MAC = 19,
  RADIO_INIT_RESET_MAC = 20,
  RADIO_INIT_RESET_RF_BYPASS = 21,
  RADIO_INIT_RESET_RF_SETTING = 22,
  RADIO_INIT_CAL_TEMP = 23,
  RADIO_INIT_CAL_RXDC = 24,
  RADIO_INIT_CAL_RC = 25,
  RADIO_INIT_ENABLE_MAC = 26,
  RADIO_INIT_CHANNEL_POWER = 27,
  RADIO_INIT_CHANNEL_WRITE = 28,
  RADIO_INIT_CHANNEL_CANDIDATES = 29,
  RADIO_INIT_BEACON_WRITE_0 = 30,
  RADIO_INIT_BEACON_WRITE_1 = 31,
  RADIO_INIT_BEACON_TIME_READ = 32,
  RADIO_INIT_BEACON_TIME_WRITE = 33,
  RADIO_INIT_BEACON_CAL = 34,
  RADIO_INIT_READY = 35,
  RADIO_INIT_FAILED = 36,
};

enum PairingUpdatePhase : uint8_t {
  PAIRING_UPDATE_IDLE = 0,
  PAIRING_UPDATE_BEACON_0 = 1,
  PAIRING_UPDATE_BEACON_1 = 2,
};
enum ClientUpdatePhase : uint8_t {
  CLIENT_UPDATE_IDLE = 0,
  CLIENT_UPDATE_WCID_WRITE = 1,
  CLIENT_UPDATE_ADD = 2,
  CLIENT_UPDATE_ASSOC_RESPONSE = 3,
  CLIENT_UPDATE_WAIT_PAIR_REQUEST = 4,
  CLIENT_UPDATE_PAIR_RESPONSE = 5,
  CLIENT_UPDATE_PAIRED = 6,
};


enum EfuseContext : uint8_t {
  EFUSE_NONE = 0,
  EFUSE_XTAL_TRIM_2 = 1,
  EFUSE_XTAL_TRIM_1 = 2,
  EFUSE_MAC = 3,
  EFUSE_CHANNEL_POWER = 4,
};

struct ChannelInit {
  uint8_t channel;
  uint8_t bandwidth;
  bool scan;
};

constexpr ChannelInit kChannels[] = {
    {0x01, 0, true},  {0x06, 0, true},  {0x0B, 0, true},
    {0x24, 1, true},  {0x28, 1, false}, {0x2C, 1, true},
    {0x30, 1, false}, {0x95, 2, true},  {0x99, 2, false},
    {0x9D, 2, true},  {0xA1, 2, false}, {0xA5, 2, false},
};

struct RegisterWrite {
  uint32_t address;
  uint32_t value;
  bool config;
};

constexpr RegisterWrite kDmaInitialization[] = {
    {kUsbDmaConfig, kUsbDmaTxRxEnable, true},
    {kFcePseControl, 0x01, false},
    {kTxCpuBase, 0x00400230, false},
    {kTxCpuMax, 0x01, false},
    {kTxCpuIndex, 0x01, false},
    {kFcePdmaConfig, 0x44, false},
    {kFceSkipFs, 0x03, false},
};

// Baseband/MAC initialization transactions captured from the public MT76
// protocol. These are intentionally expressed as a flat wire-level table so
// the RP2040 can issue one nonblocking control transfer per scheduler pass.
constexpr RegisterWrite kBaseRadioInitialization[] = {
    {0x1004, 0x00000003, false}, {0x0238, 0x00000000, false},
    {0x1004, 0x00000000, false}, {0x1204, 0x00000000, false},
    {0x0070, 0x6B006464, false}, {0x0208, 0x00000070, false},
    {0x0214, 0x00002273, false}, {0x0218, 0x00002344, false},
    {0x021C, 0x000034AA, false}, {0x0230, 0x00041200, false},
    {0x0250, 0x00000000, false}, {0x0400, 0x00080C00, false},
    {0x0408, 0x1FBF1F1F, false}, {0x0800, 0x00000001, false},
    {0x1004, 0x0000000C, false}, {0x1404, 0x00000013, false},
    {0x1018, 0x003E3FFF, false}, {0x1030, 0xFFFC9855, false},
    {0x1034, 0x000000FF, false}, {0x1104, 0x00000109, false},
    {0x1204, 0x00000000, false}, {0x1300, 0x00064320, false},
    {0x1304, 0x000A4700, false}, {0x1308, 0x00043238, false},
    {0x130C, 0x0003212F, false}, {0x1328, 0x00150F0F, false},
    {0x1330, 0x00101001, false}, {0x1334, 0x00010000, false},
    {0x1340, 0x0010583F, false}, {0x1348, 0x000A0F90, false},
    {0x134C, 0x47D01F0F, false}, {0x1364, 0x03F40003, false},
    {0x1368, 0x03F40003, false}, {0x136C, 0x01742004, false},
    {0x1374, 0x01742004, false}, {0x1378, 0x03F42084, false},
    {0x1380, 0x002C00DC, false}, {0x13A8, 0x22160A00, false},
    {0x13AC, 0x22160A76, false}, {0x13B0, 0x3F3F1818, false},
    {0x13C0, 0x00000606, false}, {0x13EC, 0x00060FFF, false},
    {0x1400, 0x00017F17, false}, {0x1408, 0x0000017F, false},
    {0x140C, 0x00008003, false}, {0x150C, 0x00000002, false},
    {0x1608, 0x00000002, false}, {0x13E0, 0xE3F42004, false},
    {0x13E4, 0xE3F42084, false}, {0x13E8, 0xE3F42104, false},
    {0x1264, 0x00000000, false}, {0x1228, 0xEE000000, false},
    {0x122C, 0xEE000000, false}, {0x13A0, 0x0F3C3C3C, false},
    {0x13A4, 0x0F3C3C3C, false}, {0x0404, 0x1EFEBCF5, false},
    {0x0A38, 0x0000000A, false}, {0x0504, 0x7F000000, false},
    {0x050C, 0x1A800000, false}, {0x1100, 0x33A40E0A, false},
    {0x080C, 0x03FF0223, false}, {0x1344, 0x00000000, false},
    {0x1114, 0x00000640, false}, {0x141C, 0x0000F0E4, false},
    {0x110C, 0x0000015F, false},
};

struct AdapterRuntime {
  XboxWirelessAdapterStatus status;
  tusb_control_request_t request;
  tuh_xfer_t control_xfer;
  alignas(4) uint8_t control_data[4];
  alignas(4) uint8_t bulk_data[kChunkSize + 8];
  alignas(4) uint8_t command_in_data[512];
  alignas(4) uint8_t wlan_in_data[512];
  alignas(4) uint8_t radio_out_data[128];
  uint16_t radio_out_length;
  bool radio_out_pending;
  bool command_in_pending;
  bool wlan_in_pending;
  bool control_pending;
  uint8_t control_retry_count;
  bool bulk_pending;
  bool bulk_recovery_needed;
  uint8_t bulk_recovery_resume_phase;
  uint8_t full_reload_retry_count;
  uint8_t final_start_retry_count;
  LoaderOperation operation;
  uint8_t init_index;
  uint8_t radio_register_index;
  uint8_t radio_write_retry_count;
  uint16_t efuse_address;
  uint8_t efuse_length;
  uint8_t efuse_data_offset;
  uint8_t efuse_poll_attempt;
  int8_t xtal_offset;
  uint8_t xtal_trim;
  uint32_t efuse_control_value;
  uint32_t beacon_time_value;
  alignas(4) uint8_t efuse_data[16];
  alignas(4) uint8_t beacon_data[76];
  uint8_t firmware_part;
  uint32_t ilm_length;
  uint32_t dlm_length;
  uint32_t part_position;
  uint32_t chunk_length;
  uint32_t chunk_rounded_length;
  uint8_t chunk_retry_count;
  uint32_t rf_patch_value;
  uint32_t next_action_us;
  bool recovery_fallback_used;
  bool pairing_desired;
  bool pairing_button_pending;
  uint32_t pairing_deadline_us;
};

AdapterRuntime runtime = {};

uint32_t readLe32(const uint8_t* data) {
  return static_cast<uint32_t>(data[0]) |
         (static_cast<uint32_t>(data[1]) << 8) |
         (static_cast<uint32_t>(data[2]) << 16) |
         (static_cast<uint32_t>(data[3]) << 24);
}

void writeLe32(uint8_t* data, uint32_t value) {
  data[0] = static_cast<uint8_t>(value);
  data[1] = static_cast<uint8_t>(value >> 8);
  data[2] = static_cast<uint8_t>(value >> 16);
  data[3] = static_cast<uint8_t>(value >> 24);
}

void writeLe16(uint8_t* data, uint16_t value) {
  data[0] = static_cast<uint8_t>(value);
  data[1] = static_cast<uint8_t>(value >> 8);
}

uint8_t clampRadioValue(int16_t value) {
  if (value < 0) return 0;
  if (value > 0x7F) return 0x7F;
  return static_cast<uint8_t>(value);
}

uint8_t channelGroup(uint8_t channel) {
  if (channel >= 184 && channel <= 196) return 0;
  if (channel <= 48) return 1;
  if (channel <= 64) return 2;
  if (channel <= 114) return 3;
  if (channel <= 144) return 4;
  return 5;
}

uint8_t channelSubgroup(uint8_t channel) {
  if (channel >= 192) return 2;
  if (channel >= 184) return 1;
  if (channel < 6) return 1;
  if (channel < 11) return 2;
  if (channel < 15) return 3;
  if (channel < 44) return 1;
  if (channel < 52) return 2;
  if (channel < 58) return 1;
  if (channel < 98) return 2;
  if (channel < 106) return 1;
  if (channel < 116) return 2;
  if (channel < 130) return 1;
  if (channel < 149) return 2;
  if (channel < 157) return 1;
  return 2;
}

uint16_t channelPowerAddress(uint8_t channel) {
  if (channel <= 14) return kEfuseTxPower2G;
  return static_cast<uint16_t>(
      kEfuseTxPower5G + channelGroup(channel) * 5u);
}

uint8_t decodeChannelPower(uint8_t channel, const uint8_t* entry) {
  const bool is_24_ghz = channel <= 14;
  const uint8_t index = is_24_ghz ? 4 : 5;
  const uint8_t target = entry[index];
  const uint8_t encoded_offset = entry[index + channelSubgroup(channel)];
  if ((encoded_offset & 0x80u) == 0) {
    return target > 0x2F ? 0x2F : target;
  }
  const int8_t magnitude = static_cast<int8_t>(encoded_offset & 0x3Fu);
  int16_t power = (encoded_offset & 0x40u) != 0
      ? static_cast<int16_t>(target) + magnitude
      : static_cast<int16_t>(target) - magnitude;
  if (power < 0) power = 0;
  if (power > 0x2F) power = 0x2F;
  return static_cast<uint8_t>(power);
}

void beginEfuseRead(EfuseContext context, uint16_t address,
                    uint8_t length) {
  runtime.status.radio_init_context = static_cast<uint8_t>(context);
  runtime.efuse_address = address;
  runtime.efuse_length = length;
  runtime.efuse_data_offset = 0;
  runtime.efuse_poll_attempt = 0;
  memset(runtime.efuse_data, 0, sizeof(runtime.efuse_data));
  runtime.status.radio_init_phase = RADIO_INIT_EFUSE_CTRL_READ;
}

void prepareBeacon(bool pairing) {
  uint8_t vendor_ie[] = {
      0xDD, 0x10, 0x00, 0x50, 0xF2, 0x11, 0x01, 0x10,
      0x00, 0xA5, 0x30, 0x99, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00};
  vendor_ie[kBeaconPairingByte] = pairing ? 1 : 0;
  static constexpr uint16_t kWlanFrameLength = 24;
  static constexpr uint16_t kBeaconFrameLength = 14;
  static constexpr uint16_t kMpduLength =
      kWlanFrameLength + kBeaconFrameLength + sizeof(vendor_ie);
  static_assert(kMpduLength == 56, "Unexpected Xbox beacon MPDU size");
  static_assert(sizeof(runtime.beacon_data) == 76,
                "Unexpected Xbox beacon buffer size");

  memset(runtime.beacon_data, 0, sizeof(runtime.beacon_data));
  // MT76 TXWI: OFDM, timestamp insertion, hardware sequence number, 56-byte
  // 802.11 management payload.
  writeLe32(runtime.beacon_data + 0, 0x20000008u);
  writeLe32(runtime.beacon_data + 4,
            (static_cast<uint32_t>(kMpduLength) << 16) | 0x02u);

  uint8_t* wlan = runtime.beacon_data + 20;
  writeLe16(wlan, 0x0080);  // Management beacon frame.
  memset(wlan + 4, 0xFF, 6);
  memcpy(wlan + 10, runtime.status.radio_mac, 6);
  memcpy(wlan + 16, runtime.status.radio_mac, 6);

  uint8_t* beacon = wlan + kWlanFrameLength;
  writeLe16(beacon + 8, 0x0064);
  writeLe16(beacon + 10, 0xC631);
  memcpy(beacon + kBeaconFrameLength, vendor_ie, sizeof(vendor_ie));
}

void fail(uint8_t error) {
  runtime.control_pending = false;
  runtime.bulk_pending = false;
  runtime.bulk_recovery_needed = false;
  runtime.operation = OP_NONE;
  runtime.status.error = error;
  runtime.status.phase = XBOX_WIRELESS_FW_FAILED;
  runtime.status.firmware_ready = false;
}

void radioFail(uint8_t error) {
  runtime.control_pending = false;
  runtime.radio_out_pending = false;
  runtime.operation = OP_NONE;
  runtime.status.radio_init_error = error;
  runtime.status.radio_init_phase = RADIO_INIT_FAILED;
}

bool firmwareLayoutValid() {
  if (kXboxWirelessFirmwareSize < kFirmwareHeaderSize) return false;
  runtime.ilm_length = readLe32(kXboxWirelessFirmware);
  runtime.dlm_length = readLe32(kXboxWirelessFirmware + 4);
  const uint64_t expected = static_cast<uint64_t>(kFirmwareHeaderSize) +
                            runtime.ilm_length + runtime.dlm_length;
  if (expected != kXboxWirelessFirmwareSize || runtime.ilm_length == 0 ||
      runtime.dlm_length == 0) {
    return false;
  }
  runtime.status.firmware_total =
      runtime.ilm_length + runtime.dlm_length;
  return true;
}

void prepareChunk() {
  const uint32_t part_length = runtime.firmware_part == 0
      ? runtime.ilm_length
      : runtime.dlm_length;
  const uint32_t remaining = part_length - runtime.part_position;
  runtime.chunk_length = remaining < kChunkSize ? remaining : kChunkSize;
  runtime.chunk_rounded_length = (runtime.chunk_length + 3u) & ~3u;
  const uint32_t source_offset = kFirmwareHeaderSize +
      (runtime.firmware_part == 0 ? 0 : runtime.ilm_length) +
      runtime.part_position;

  memset(runtime.bulk_data, 0, runtime.chunk_rounded_length + 8u);
  // MT76 TXINFO: the low 16 bits are the unpadded payload length and bits
  // 27-29 select CPU_TX_PORT. A length-only word targets WLAN_PORT, so the
  // USB bulk transfer succeeds while the firmware DMA engine ignores it.
  writeLe32(runtime.bulk_data, runtime.chunk_length | kTxInfoCpuTxPort);
  memcpy(runtime.bulk_data + 4, kXboxWirelessFirmware + source_offset,
         runtime.chunk_length);
}

uint32_t currentTargetAddress() {
  return (runtime.firmware_part == 0 ? kInstructionMemory : kDataMemory) +
         runtime.part_position;
}

void advanceChunk() {
  runtime.chunk_retry_count = 0;
  runtime.status.firmware_bytes += runtime.chunk_length;
  runtime.part_position += runtime.chunk_length;
  const uint32_t part_length = runtime.firmware_part == 0
      ? runtime.ilm_length
      : runtime.dlm_length;
  if (runtime.part_position < part_length) {
    prepareChunk();
    runtime.status.phase = XBOX_WIRELESS_FW_CHUNK_ADDR;
    return;
  }
  if (runtime.firmware_part == 0) {
    runtime.firmware_part = 1;
    runtime.part_position = 0;
    prepareChunk();
    runtime.status.phase = XBOX_WIRELESS_FW_CHUNK_ADDR;
    return;
  }
  runtime.status.phase = XBOX_WIRELESS_FW_FINAL_ZERO;
}

void restartFirmwareLoad(uint8_t error) {
  if (++runtime.full_reload_retry_count > kChunkRetryLimit) {
    fail(error);
    return;
  }
  // A short transfer can wedge the receiver's FCE descriptor even after the
  // endpoint toggle is repaired. Reinitialize the complete DMA path and replay
  // the verified image from offset zero; never continue after a partial image.
  runtime.status.firmware_present = false;
  runtime.status.firmware_ready = false;
  runtime.status.firmware_bytes = 0;
  runtime.init_index = 0;
  runtime.firmware_part = 0;
  runtime.part_position = 0;
  runtime.chunk_length = 0;
  runtime.chunk_rounded_length = 0;
  runtime.chunk_retry_count = 0;
  runtime.final_start_retry_count = 0;
  runtime.status.poll_attempt = 0;
  runtime.bulk_recovery_needed = true;
  runtime.bulk_recovery_resume_phase = XBOX_WIRELESS_FW_DMA_INIT;
  runtime.next_action_us = time_us_32() + 5000;
  runtime.status.phase = XBOX_WIRELESS_FW_DMA_INIT;
}

void completeEfuseRead() {
  const EfuseContext context =
      static_cast<EfuseContext>(runtime.status.radio_init_context);
  switch (context) {
    case EFUSE_XTAL_TRIM_2: {
      const uint16_t raw = static_cast<uint16_t>(runtime.efuse_data[2]) |
                           (static_cast<uint16_t>(runtime.efuse_data[3]) << 8);
      int8_t offset = static_cast<int8_t>(raw & 0x7Fu);
      if ((raw & 0xFFu) == 0xFFu) {
        offset = 0;
      } else if ((raw & 0x80u) != 0) {
        offset = static_cast<int8_t>(-offset);
      }
      runtime.xtal_offset = offset;
      const uint8_t trim = static_cast<uint8_t>(raw >> 8);
      if (trim == 0 || trim == 0xFF) {
        beginEfuseRead(EFUSE_XTAL_TRIM_1, kEfuseXtalTrim1, 4);
      } else {
        runtime.xtal_trim = clampRadioValue(
            static_cast<int16_t>(trim & 0x7Fu) + runtime.xtal_offset);
        runtime.status.radio_init_context = EFUSE_NONE;
        runtime.status.radio_init_phase = RADIO_INIT_XO_CTRL5_READ;
      }
      break;
    }
    case EFUSE_XTAL_TRIM_1: {
      const uint16_t raw = static_cast<uint16_t>(runtime.efuse_data[2]) |
                           (static_cast<uint16_t>(runtime.efuse_data[3]) << 8);
      uint8_t trim = static_cast<uint8_t>(raw);
      if (trim == 0 || trim == 0xFF) trim = 0x14;
      runtime.xtal_trim = clampRadioValue(
          static_cast<int16_t>(trim & 0x7Fu) + runtime.xtal_offset);
      runtime.status.radio_init_context = EFUSE_NONE;
      runtime.status.radio_init_phase = RADIO_INIT_XO_CTRL5_READ;
      break;
    }
    case EFUSE_MAC:
      memcpy(runtime.status.radio_mac, runtime.efuse_data,
             sizeof(runtime.status.radio_mac));
      if (runtime.status.radio_mac[0] != 0x62) {
        runtime.status.radio_mac[0] = 0x62;
        runtime.status.radio_mac[1] = 0x45;
        runtime.status.radio_mac[2] = 0xBD;
        runtime.status.radio_mac_corrected = true;
      }
      runtime.status.radio_init_context = EFUSE_NONE;
      runtime.status.radio_init_phase = RADIO_INIT_MAC_BURST;
      break;
    case EFUSE_CHANNEL_POWER: {
      const uint8_t index = runtime.status.radio_channel_index;
      if (index >= sizeof(kChannels) / sizeof(kChannels[0])) {
        radioFail(0x51);
        break;
      }
      runtime.status.radio_channel_power =
          decodeChannelPower(kChannels[index].channel, runtime.efuse_data);
      runtime.status.radio_init_context = EFUSE_NONE;
      runtime.status.radio_init_phase = RADIO_INIT_CHANNEL_WRITE;
      break;
    }
    default:
      radioFail(0x52);
      break;
  }
  runtime.next_action_us = time_us_32() + kRadioCommandDelayUs;
}

bool isRadioControlOperation(LoaderOperation operation) {
  return operation >= OP_RADIO_REGISTER_WRITE;
}

void controlComplete(tuh_xfer_t* xfer) {
  runtime.control_pending = false;
  if (xfer == nullptr || xfer->result != XFER_RESULT_SUCCESS ||
      (runtime.request.wLength != 0 &&
       xfer->actual_len != runtime.request.wLength)) {
    runtime.status.control_fail_count++;
    if (++runtime.control_retry_count <= kControlRetryLimit) {
      // Register reads and writes are idempotent. Retry a transient PIO-USB
      // control failure without advancing the loader phase.
      runtime.operation = OP_NONE;
      runtime.next_action_us = time_us_32() + 1000;
      return;
    }
    runtime.control_retry_count = 0;
    if (!runtime.recovery_fallback_used &&
        (runtime.operation == OP_RESET_IVB ||
         runtime.operation == OP_RESET_POLL)) {
      // A prior RP2040 reset can leave a partially transferred image in the
      // still-powered dongle. Its DMA address looks nonzero, but IVB reset
      // stalls. Recover once by overwriting ILM/DLM from the verified blob.
      runtime.recovery_fallback_used = true;
      runtime.operation = OP_NONE;
      runtime.status.firmware_present = false;
      runtime.status.firmware_bytes = 0;
      runtime.init_index = 0;
      runtime.firmware_part = 0;
      runtime.part_position = 0;
      runtime.next_action_us = time_us_32() + 1000;
      runtime.status.phase = XBOX_WIRELESS_FW_DMA_INIT;
      return;
    }
    if (isRadioControlOperation(runtime.operation)) {
      radioFail(static_cast<uint8_t>(0x20u + runtime.operation));
      return;
    }
    fail(20 + static_cast<uint8_t>(runtime.operation));
    return;
  }
  runtime.status.control_success_count++;
  runtime.control_retry_count = 0;
  const uint32_t value = readLe32(runtime.control_data);
  runtime.status.last_register = value;

  switch (runtime.operation) {
    case OP_BULK_CLEAR_HALT: {
      tuh_bus_info_t bus_info = {};
      if (!tuh_bus_info_get(runtime.status.dev_addr, &bus_info) ||
          !hcd_edpt_clear_stall(bus_info.rhport, runtime.status.dev_addr,
                                runtime.status.ep_firmware_out)) {
        fail(63);
        return;
      }
      runtime.bulk_recovery_needed = false;
      runtime.next_action_us = time_us_32() + 1000;
      runtime.status.phase = runtime.bulk_recovery_resume_phase != 0
          ? runtime.bulk_recovery_resume_phase
          : XBOX_WIRELESS_FW_CHUNK_ADDR;
      runtime.bulk_recovery_resume_phase = 0;
      break;
    }
    case OP_CHECK:
      runtime.status.firmware_present = value != 0;
      runtime.status.phase = value != 0
          ? XBOX_WIRELESS_FW_RESET_PATCH_READ
          : XBOX_WIRELESS_FW_DMA_INIT;
      break;
    case OP_RESET_PATCH_READ:
      runtime.rf_patch_value = value;
      runtime.status.phase = XBOX_WIRELESS_FW_RESET_PATCH_WRITE;
      break;
    case OP_RESET_PATCH_WRITE:
      runtime.status.phase = XBOX_WIRELESS_FW_RESET_IVB;
      break;
    case OP_RESET_IVB:
      runtime.status.poll_attempt = 0;
      runtime.next_action_us = time_us_32() + kPollDelayUs;
      runtime.status.phase = XBOX_WIRELESS_FW_RESET_POLL;
      break;
    case OP_RESET_POLL:
      runtime.status.poll_count++;
      if (value == 0x80000000u) {
        runtime.status.firmware_present = false;
        runtime.status.firmware_ready = false;
        runtime.status.firmware_bytes = 0;
        runtime.init_index = 0;
        runtime.firmware_part = 0;
        runtime.part_position = 0;
        runtime.next_action_us = time_us_32() + 1000;
        runtime.status.phase = XBOX_WIRELESS_FW_DMA_INIT;
      } else if (++runtime.status.poll_attempt >= kPollLimit) {
        if (!runtime.recovery_fallback_used) {
          // Some still-powered adapters never acknowledge the warm reset.
          // Reinitialize FCE once and overwrite the image from offset zero.
          runtime.recovery_fallback_used = true;
          runtime.status.firmware_present = false;
          runtime.status.firmware_ready = false;
          runtime.status.firmware_bytes = 0;
          runtime.init_index = 0;
          runtime.firmware_part = 0;
          runtime.part_position = 0;
          runtime.chunk_retry_count = 0;
          runtime.next_action_us = time_us_32() + 1000;
          runtime.status.phase = XBOX_WIRELESS_FW_DMA_INIT;
        } else {
          fail(40);
        }
      } else {
        runtime.next_action_us = time_us_32() + kPollDelayUs;
        runtime.status.phase = XBOX_WIRELESS_FW_RESET_POLL;
      }
      break;
    case OP_DMA_INIT:
      if (++runtime.init_index <
          sizeof(kDmaInitialization) / sizeof(kDmaInitialization[0])) {
        runtime.status.phase = XBOX_WIRELESS_FW_DMA_INIT;
      } else {
        runtime.firmware_part = 0;
        runtime.part_position = 0;
        prepareChunk();
        runtime.status.phase = XBOX_WIRELESS_FW_CHUNK_ADDR;
      }
      break;
    case OP_CHUNK_ADDR:
      runtime.status.phase = XBOX_WIRELESS_FW_CHUNK_LEN;
      break;
    case OP_CHUNK_LEN:
      runtime.status.phase = XBOX_WIRELESS_FW_CHUNK_BULK;
      break;
    case OP_CHUNK_POLL: {
      runtime.status.poll_count++;
      const uint32_t expected =
          0xC0000000u | (runtime.chunk_length << 16);
      if (value == expected) {
        advanceChunk();
      } else if (++runtime.status.poll_attempt >= kPollLimit) {
        if (++runtime.chunk_retry_count <= kChunkRetryLimit) {
          // A completed USB OUT can still fail to advance the receiver's DMA
          // engine. Clear the endpoint state, rewrite this chunk's address and
          // length, and retransmit the same bytes without advancing source.
          runtime.bulk_recovery_needed = true;
          runtime.bulk_recovery_resume_phase =
              XBOX_WIRELESS_FW_CHUNK_ADDR;
          runtime.status.poll_attempt = 0;
          runtime.next_action_us = time_us_32() + 2000;
          runtime.status.phase = XBOX_WIRELESS_FW_CHUNK_ADDR;
        } else {
          restartFirmwareLoad(41);
        }
      } else {
        runtime.next_action_us = time_us_32() + kPollDelayUs;
        runtime.status.phase = XBOX_WIRELESS_FW_CHUNK_POLL;
      }
      break;
    }
    case OP_FINAL_ZERO:
      runtime.status.phase = XBOX_WIRELESS_FW_FINAL_IVB;
      break;
    case OP_FINAL_IVB:
      runtime.status.poll_attempt = 0;
      runtime.next_action_us = time_us_32() + kPollDelayUs;
      runtime.status.phase = XBOX_WIRELESS_FW_FINAL_POLL;
      break;
    case OP_FINAL_POLL:
      runtime.status.poll_count++;
      // MT76 leaves 0x00000001 in FCE_DMA_ADDR while the uploaded image is
      // starting. Firmware is ready only after that sentinel changes; testing
      // bit zero inverted the protocol and made warm reloads time out at zero.
      if (value != 0x00000001u) {
        runtime.status.firmware_present = true;
        runtime.status.firmware_ready = true;
        runtime.status.phase = XBOX_WIRELESS_FW_READY;
        runtime.status.radio_init_phase = RADIO_INIT_SELECT_RX;
        runtime.next_action_us = time_us_32() + kRadioCommandDelayUs;
      } else if (++runtime.status.poll_attempt >= kFinalPollLimit) {
        if (++runtime.final_start_retry_count <=
            kFirmwareStartRetryLimit) {
          // The complete image is already acknowledged by FCE. Retry only the
          // final vector-block hand-off before spending another full upload.
          runtime.status.poll_attempt = 0;
          runtime.next_action_us = time_us_32() + kPollDelayUs;
          runtime.status.phase = XBOX_WIRELESS_FW_FINAL_ZERO;
        } else {
          // If the IVB hand-off remains stuck, reinitialize FCE and replay the
          // verified image in place. Keep the USB device mounted so a recovery
          // cannot disturb the hub or unrelated controllers.
          restartFirmwareLoad(42);
        }
      } else {
        runtime.next_action_us = time_us_32() + kPollDelayUs;
        runtime.status.phase = XBOX_WIRELESS_FW_FINAL_POLL;
      }
      break;
    case OP_RADIO_REGISTER_WRITE:
      if (++runtime.radio_register_index <
          sizeof(kBaseRadioInitialization) /
              sizeof(kBaseRadioInitialization[0])) {
        runtime.status.radio_init_phase = RADIO_INIT_REGISTER_WRITE;
        runtime.next_action_us = time_us_32() + kRadioCommandDelayUs;
      } else {
        runtime.status.radio_init_phase = RADIO_INIT_REGISTER_READY;
        runtime.next_action_us = time_us_32() + kRadioCommandDelayUs;
      }
      break;
    case OP_RADIO_EFUSE_CTRL_READ:
      runtime.efuse_control_value =
          (value & ~(kEfuseModeMask | kEfuseAddressMask | kEfuseKick)) |
          (static_cast<uint32_t>(runtime.efuse_address & ~0x0Fu) << 16) |
          kEfuseKick;
      runtime.status.radio_init_phase = RADIO_INIT_EFUSE_CTRL_WRITE;
      break;
    case OP_RADIO_EFUSE_CTRL_WRITE:
      runtime.efuse_poll_attempt = 0;
      runtime.status.radio_init_phase = RADIO_INIT_EFUSE_POLL;
      runtime.next_action_us = time_us_32() + kPollDelayUs;
      break;
    case OP_RADIO_EFUSE_POLL:
      runtime.status.radio_efuse_poll_count++;
      if ((value & kEfuseKick) == 0) {
        runtime.efuse_data_offset = 0;
        runtime.status.radio_init_phase = RADIO_INIT_EFUSE_DATA_READ;
      } else if (++runtime.efuse_poll_attempt >= kPollLimit) {
        radioFail(0x53);
      } else {
        runtime.status.radio_init_phase = RADIO_INIT_EFUSE_POLL;
        runtime.next_action_us = time_us_32() + kPollDelayUs;
      }
      break;
    case OP_RADIO_EFUSE_DATA_READ:
      if (runtime.efuse_data_offset + 4 > sizeof(runtime.efuse_data)) {
        radioFail(0x54);
        break;
      }
      writeLe32(runtime.efuse_data + runtime.efuse_data_offset, value);
      runtime.efuse_data_offset =
          static_cast<uint8_t>(runtime.efuse_data_offset + 4);
      if (runtime.efuse_data_offset < runtime.efuse_length) {
        runtime.status.radio_init_phase = RADIO_INIT_EFUSE_DATA_READ;
      } else {
        completeEfuseRead();
      }
      break;
    case OP_RADIO_XO_CTRL5_READ:
      runtime.efuse_control_value =
          (value & ~(0x7Fu << 8)) |
          (static_cast<uint32_t>(runtime.xtal_trim) << 8);
      runtime.status.radio_init_phase = RADIO_INIT_XO_CTRL5_WRITE;
      break;
    case OP_RADIO_CONTROL_WRITE:
      switch (runtime.status.radio_init_phase) {
        case RADIO_INIT_XO_CTRL5_WRITE:
          runtime.status.radio_init_phase = RADIO_INIT_XO_CTRL6_WRITE;
          break;
        case RADIO_INIT_XO_CTRL6_WRITE:
          runtime.status.radio_init_phase = RADIO_INIT_CMB_WRITE;
          break;
        case RADIO_INIT_CMB_WRITE:
          runtime.status.radio_init_phase = RADIO_INIT_AGC8_WRITE;
          break;
        case RADIO_INIT_AGC8_WRITE:
          runtime.status.radio_init_phase = RADIO_INIT_AGC9_WRITE;
          break;
        case RADIO_INIT_AGC9_WRITE:
          runtime.status.radio_init_phase = RADIO_INIT_MAC_EFUSE;
          break;
        case RADIO_INIT_RESET_MAC:
          runtime.status.radio_init_phase = RADIO_INIT_RESET_RF_BYPASS;
          break;
        case RADIO_INIT_RESET_RF_BYPASS:
          runtime.status.radio_init_phase = RADIO_INIT_RESET_RF_SETTING;
          break;
        case RADIO_INIT_RESET_RF_SETTING:
          runtime.status.radio_init_phase = RADIO_INIT_CAL_TEMP;
          break;
        case RADIO_INIT_ENABLE_MAC:
          runtime.status.radio_init_phase = RADIO_INIT_CHANNEL_POWER;
          break;
        case RADIO_INIT_BEACON_TIME_WRITE:
          runtime.status.radio_init_phase = RADIO_INIT_BEACON_CAL;
          break;
        default:
          radioFail(0x55);
          break;
      }
      runtime.next_action_us = time_us_32() + kRadioCommandDelayUs;
      break;
    case OP_RADIO_BEACON_TIME_READ:
      runtime.beacon_time_value =
          (value & ~(0x1Fu << 16)) | (0x1Fu << 16);
      runtime.status.radio_init_phase = RADIO_INIT_BEACON_TIME_WRITE;
      break;
    default:
      fail(43);
      break;
  }
  runtime.operation = OP_NONE;
}

bool submitControl(uint8_t request, bool input, uint32_t address,
                   uint32_t value, uint16_t w_value,
                   LoaderOperation operation) {
  if (runtime.control_pending || runtime.bulk_pending) return false;
  runtime.request = {};
  runtime.request.bmRequestType = input ? 0xC0 : 0x40;
  runtime.request.bRequest = request;
  runtime.request.wValue = w_value != 0 ? w_value
                                        : static_cast<uint16_t>(address >> 16);
  runtime.request.wIndex = static_cast<uint16_t>(address);
  runtime.request.wLength = request == kVendorDeviceMode ? 0 : 4;
  if (!input) writeLe32(runtime.control_data, value);

  runtime.control_xfer = {};
  runtime.control_xfer.daddr = runtime.status.dev_addr;
  runtime.control_xfer.ep_addr = 0;
  runtime.control_xfer.setup = &runtime.request;
  runtime.control_xfer.buffer = runtime.request.wLength == 0
      ? nullptr
      : runtime.control_data;
  runtime.control_xfer.complete_cb = controlComplete;
  runtime.operation = operation;
  runtime.control_pending = true;
  runtime.status.control_submit_count++;
  if (!tuh_control_xfer(&runtime.control_xfer)) {
    runtime.control_pending = false;
    runtime.operation = OP_NONE;
    runtime.status.control_fail_count++;
    // TinyUSB may still own EP0 for the just-completed bulk transaction.
    // A busy submit is not a device/protocol failure; retry from task().
    runtime.next_action_us = time_us_32() + 1000;
    return false;
  }
  return true;
}

bool submitClearEndpointHalt() {
  if (runtime.control_pending || runtime.bulk_pending ||
      runtime.status.ep_firmware_out == 0) {
    return false;
  }
  runtime.request = {};
  runtime.request.bmRequestType = 0x02;
  runtime.request.bRequest = TUSB_REQ_CLEAR_FEATURE;
  runtime.request.wValue = TUSB_REQ_FEATURE_EDPT_HALT;
  runtime.request.wIndex = runtime.status.ep_firmware_out;
  runtime.request.wLength = 0;

  runtime.control_xfer = {};
  runtime.control_xfer.daddr = runtime.status.dev_addr;
  runtime.control_xfer.ep_addr = 0;
  runtime.control_xfer.setup = &runtime.request;
  runtime.control_xfer.buffer = nullptr;
  runtime.control_xfer.complete_cb = controlComplete;
  runtime.operation = OP_BULK_CLEAR_HALT;
  runtime.control_pending = true;
  runtime.status.control_submit_count++;
  if (!tuh_control_xfer(&runtime.control_xfer)) {
    runtime.control_pending = false;
    runtime.operation = OP_NONE;
    runtime.status.control_fail_count++;
    runtime.next_action_us = time_us_32() + 1000;
    return false;
  }
  return true;
}

bool readRegister(uint32_t address, bool config, LoaderOperation operation) {
  return submitControl(config ? kVendorReadConfig : kVendorMultiRead, true,
                       address, 0, 0, operation);
}

bool writeRegister(uint32_t address, uint32_t value, bool config,
                   LoaderOperation operation) {
  return submitControl(config ? kVendorWriteConfig : kVendorMultiWrite, false,
                       address, value, 0, operation);
}

bool loadIvb(LoaderOperation operation) {
  const uint16_t mode = operation == OP_RESET_IVB
      ? kResetInterruptVectorBlock
      : kLoadInterruptVectorBlock;
  return submitControl(kVendorDeviceMode, false, 0, 0, mode, operation);
}

bool submitBulkChunk() {
  if (runtime.control_pending || runtime.bulk_pending ||
      runtime.status.ep_firmware_out == 0) {
    return false;
  }
  if (!usbh_edpt_claim(runtime.status.dev_addr,
                       runtime.status.ep_firmware_out)) {
    return false;
  }
  runtime.bulk_pending = true;
  runtime.status.bulk_submit_count++;
  runtime.status.last_bulk_result = 0xFE;
  runtime.status.last_bulk_actual = 0;
  runtime.status.last_bulk_expected = runtime.chunk_rounded_length + 8u;
  runtime.status.last_bulk_payload = runtime.chunk_length;
  if (!usbh_edpt_xfer(runtime.status.dev_addr,
                      runtime.status.ep_firmware_out,
                      runtime.bulk_data,
                      static_cast<uint16_t>(runtime.chunk_rounded_length + 8u))) {
    runtime.bulk_pending = false;
    usbh_edpt_release(runtime.status.dev_addr,
                      runtime.status.ep_firmware_out);
    runtime.status.bulk_fail_count++;
    runtime.status.last_bulk_result = 0xFF;
    // Preserve the prepared chunk and retry a transient endpoint submit.
    runtime.next_action_us = time_us_32() + 1000;
    return false;
  }
  return true;
}

bool actionDue() {
  return static_cast<int32_t>(time_us_32() - runtime.next_action_us) >= 0;
}

bool queueRadioCommand(uint8_t command, const uint8_t* data,
                       uint16_t length) {
  if (runtime.radio_out_pending ||
      runtime.status.ep_firmware_out == 0) {
    return false;
  }
  const uint16_t padded_length = (length + 3u) & ~3u;
  const uint16_t transfer_length = padded_length + 8u;
  if (transfer_length > sizeof(runtime.radio_out_data)) {
    runtime.status.radio_init_error = 1;
    runtime.status.radio_init_phase = RADIO_INIT_FAILED;
    return false;
  }

  memset(runtime.radio_out_data, 0, transfer_length);
  const uint32_t tx_info =
      padded_length |
      (static_cast<uint32_t>(command) << 20) |
      kTxInfoCpuTxPort | kTxInfoCommandPacket;
  writeLe32(runtime.radio_out_data, tx_info);
  if (length != 0 && data != nullptr) {
    memcpy(runtime.radio_out_data + 4, data, length);
  }

  if (!usbh_edpt_claim(runtime.status.dev_addr,
                       runtime.status.ep_firmware_out)) {
    runtime.status.radio_write_fail_count++;
    runtime.next_action_us = time_us_32() + kRadioCommandDelayUs;
    return false;
  }
  runtime.radio_out_length = transfer_length;
  runtime.radio_out_pending = true;
  runtime.status.radio_write_submit_count++;
  if (!usbh_edpt_xfer(runtime.status.dev_addr,
                      runtime.status.ep_firmware_out,
                      runtime.radio_out_data, transfer_length)) {
    runtime.radio_out_pending = false;
    usbh_edpt_release(runtime.status.dev_addr,
                      runtime.status.ep_firmware_out);
    runtime.status.radio_write_fail_count++;
    runtime.next_action_us = time_us_32() + kRadioCommandDelayUs;
    return false;
  }
  return true;
}
bool queueWlanFrame(const uint8_t* data, uint16_t length) {
  if (runtime.radio_out_pending || runtime.status.ep_firmware_out == 0 ||
      data == nullptr || length == 0) {
    return false;
  }
  const uint16_t padded_length = (length + 3u) & ~3u;
  const uint16_t transfer_length = padded_length + 8u;
  if (transfer_length > sizeof(runtime.radio_out_data)) {
    runtime.status.radio_client_error_count++;
    return false;
  }

  memset(runtime.radio_out_data, 0, transfer_length);
  // MT76 WLAN-port message: EDCA queue, wireless-info-valid, native 802.11.
  const uint32_t tx_info = padded_length | (2u << 25) | (1u << 24) |
                           (1u << 19);
  writeLe32(runtime.radio_out_data, tx_info);
  memcpy(runtime.radio_out_data + 4, data, length);

  if (!usbh_edpt_claim(runtime.status.dev_addr,
                       runtime.status.ep_firmware_out)) {
    runtime.status.radio_write_fail_count++;
    runtime.next_action_us = time_us_32() + kRadioCommandDelayUs;
    return false;
  }
  runtime.radio_out_length = transfer_length;
  runtime.radio_out_pending = true;
  runtime.status.radio_write_submit_count++;
  if (!usbh_edpt_xfer(runtime.status.dev_addr,
                      runtime.status.ep_firmware_out,
                      runtime.radio_out_data, transfer_length)) {
    runtime.radio_out_pending = false;
    usbh_edpt_release(runtime.status.dev_addr,
                      runtime.status.ep_firmware_out);
    runtime.status.radio_write_fail_count++;
    runtime.next_action_us = time_us_32() + kRadioCommandDelayUs;
    return false;
  }
  return true;
}

bool queueBurstWrite(uint32_t address, const uint8_t* data,
                     uint8_t length) {
  if (length > 48) {
    radioFail(0x56);
    return false;
  }
  uint8_t payload[52] = {};
  writeLe32(payload, address + kRegisterOffset);
  if (length != 0) memcpy(payload + 4, data, length);
  return queueRadioCommand(kMcuCommandBurstWrite, payload,
                           static_cast<uint16_t>(length + 4));
}

bool queueFirmwareCommand(uint8_t command, const uint8_t* data,
                          uint8_t length) {
  if (length > 56) {
    radioFail(0x57);
    return false;
  }
  uint8_t payload[60] = {};
  writeLe32(payload, command);
  if (length != 0) memcpy(payload + 4, data, length);
  return queueRadioCommand(kMcuCommandInternalFirmware, payload,
                           static_cast<uint16_t>(length + 4));
}

void prepareClientTxWi(uint8_t* txwi, uint16_t mpdu_length) {
  memset(txwi, 0, 20);
  writeLe16(txwi + 0, 0x0080);  // MPDU density 4.
  writeLe16(txwi + 2, 0x2000);  // OFDM PHY.
  txwi[4] = 0x01;               // Request acknowledgment.
  txwi[5] = 0xFF;               // Ignore WCID for management frames.
  writeLe16(txwi + 6, mpdu_length);
}

void prepareClientHeader(uint8_t* wlan, uint16_t frame_control) {
  memset(wlan, 0, 24);
  writeLe16(wlan, frame_control);
  memcpy(wlan + 4, runtime.status.radio_client_address, 6);
  memcpy(wlan + 10, runtime.status.radio_mac, 6);
  memcpy(wlan + 16, runtime.status.radio_mac, 6);
}

bool queueAssociationResponse() {
  static constexpr uint16_t kMpduLength = 24 + 6 + 8;
  uint8_t packet[20 + kMpduLength] = {};
  prepareClientTxWi(packet, kMpduLength);
  uint8_t* wlan = packet + 20;
  prepareClientHeader(wlan, 0x0010);  // Association response.
  uint8_t* response = wlan + 24;
  writeLe16(response + 2, 0x0110);  // Native status code.
  writeLe16(response + 4, 0x0F00);  // Native association ID.
  return queueWlanFrame(packet, sizeof(packet));
}

bool queuePairResponse() {
  static constexpr uint8_t kPairPayload[] = {
      0x00, 0x45, 0x55, 0x01, 0x0F, 0x8F, 0xFF, 0x87, 0x1F};
  static constexpr uint16_t kMpduLength =
      24 + 2 + sizeof(kPairPayload);
  uint8_t packet[20 + kMpduLength] = {};
  prepareClientTxWi(packet, kMpduLength);
  uint8_t* wlan = packet + 20;
  prepareClientHeader(wlan, 0x0070);  // Xbox reserved management frame.
  wlan[24] = 0x70;
  wlan[25] = 0x02;  // Pair response.
  memcpy(wlan + 26, kPairPayload, sizeof(kPairPayload));
  return queueWlanFrame(packet, sizeof(packet));
}

bool sameClientAddress(const uint8_t* address) {
  return address != nullptr &&
         memcmp(address, runtime.status.radio_client_address, 6) == 0;
}

void beginClientAssociation(const uint8_t* address) {
  if (address == nullptr ||
      (!runtime.status.pairing_active && !runtime.pairing_desired)) {
    return;
  }
  const uint8_t phase = runtime.status.radio_client_phase;
  if (phase != CLIENT_UPDATE_IDLE) return;
  memcpy(runtime.status.radio_client_address, address, 6);
  runtime.status.radio_client_wcid = 1;
  runtime.status.radio_client_phase = CLIENT_UPDATE_WCID_WRITE;
}

void serviceClientUpdate() {
  if (runtime.radio_out_pending || !actionDue()) return;
  switch (runtime.status.radio_client_phase) {
    case CLIENT_UPDATE_WCID_WRITE:
      queueBurstWrite(
          kWcidAddressBase +
              runtime.status.radio_client_wcid * kWcidAddressStride,
          runtime.status.radio_client_address, 6);
      break;
    case CLIENT_UPDATE_ADD: {
      uint8_t payload[8] = {};
      payload[0] = runtime.status.radio_client_wcid - 1;
      payload[4] = 0x40;
      payload[5] = 0x1F;
      queueFirmwareCommand(kFirmwareCommandAddClient, payload,
                           sizeof(payload));
      break;
    }
    case CLIENT_UPDATE_ASSOC_RESPONSE:
      queueAssociationResponse();
      break;
    case CLIENT_UPDATE_PAIR_RESPONSE:
      queuePairResponse();
      break;
    default:
      break;
  }
}

bool queueCalibration(uint8_t calibration, uint32_t value) {
  uint8_t payload[8] = {};
  writeLe32(payload, calibration);
  writeLe32(payload + 4, value);
  return queueRadioCommand(kMcuCommandCalibration, payload, sizeof(payload));
}

bool queueChannel(const ChannelInit& channel, uint8_t power) {
  uint8_t payload[20] = {};
  payload[0] = channel.channel;
  writeLe16(payload + 4, 0x0101);
  payload[16] = channel.bandwidth;
  payload[17] = power;
  payload[18] = channel.scan ? 1 : 0;
  return queueRadioCommand(kMcuCommandSwitchChannel, payload,
                           sizeof(payload));
}

bool queueChannelCandidates() {
  static constexpr uint8_t candidates[] = {
      0x01, 0xA5, 0x0B, 0x01, 0x06, 0x0B, 0x24,
      0x28, 0x2C, 0x30, 0x95, 0x99, 0x9D, 0xA1};
  uint8_t payload[sizeof(candidates) * 4] = {};
  for (uint8_t index = 0; index < sizeof(candidates); ++index) {
    writeLe32(payload + index * 4, candidates[index]);
  }
  return queueFirmwareCommand(kFirmwareCommandChannelCandidates,
                              payload, sizeof(payload));
}

bool scheduleRadioInitCommand() {
  static constexpr uint8_t select_rx_ring[] = {
      0x01, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00};
  static constexpr uint8_t radio_on[] = {
      0x31, 0x00, 0x00, 0x00};
  static constexpr uint8_t load_rf_bbp[] = {
      0x02, 0x00, 0x00, 0x00};

  switch (runtime.status.radio_init_phase) {
    case RADIO_INIT_SELECT_RX:
      return queueRadioCommand(kMcuCommandFunction, select_rx_ring,
                               sizeof(select_rx_ring));
    case RADIO_INIT_POWER_ON:
      return queueRadioCommand(kMcuCommandPowerSaving, radio_on,
                               sizeof(radio_on));
    case RADIO_INIT_LOAD_RF_BBP:
      return queueRadioCommand(kMcuCommandLoadCr, load_rf_bbp,
                               sizeof(load_rf_bbp));
    case RADIO_INIT_REGISTER_WRITE: {
      const RegisterWrite& write =
          kBaseRadioInitialization[runtime.radio_register_index];
      return writeRegister(write.address, write.value, write.config,
                           OP_RADIO_REGISTER_WRITE);
    }
    case RADIO_INIT_REGISTER_READY:
      beginEfuseRead(EFUSE_XTAL_TRIM_2, kEfuseXtalTrim2, 4);
      return true;
    case RADIO_INIT_EFUSE_CTRL_READ:
      return readRegister(kEfuseControl, false, OP_RADIO_EFUSE_CTRL_READ);
    case RADIO_INIT_EFUSE_CTRL_WRITE:
      return writeRegister(kEfuseControl, runtime.efuse_control_value, false,
                           OP_RADIO_EFUSE_CTRL_WRITE);
    case RADIO_INIT_EFUSE_POLL:
      return readRegister(kEfuseControl, false, OP_RADIO_EFUSE_POLL);
    case RADIO_INIT_EFUSE_DATA_READ:
      return readRegister(
          kEfuseDataBase + (runtime.efuse_address & 0x0Cu) +
              runtime.efuse_data_offset,
          false, OP_RADIO_EFUSE_DATA_READ);
    case RADIO_INIT_XO_CTRL5_READ:
      return readRegister(kXoControl5, false, OP_RADIO_XO_CTRL5_READ);
    case RADIO_INIT_XO_CTRL5_WRITE:
      return writeRegister(kXoControl5, runtime.efuse_control_value, true,
                           OP_RADIO_CONTROL_WRITE);
    case RADIO_INIT_XO_CTRL6_WRITE:
      return writeRegister(kXoControl6, 0x00007F00u, true,
                           OP_RADIO_CONTROL_WRITE);
    case RADIO_INIT_CMB_WRITE:
      return writeRegister(kCmbControl, 0x0091A7FFu, false,
                           OP_RADIO_CONTROL_WRITE);
    case RADIO_INIT_AGC8_WRITE:
      return writeRegister(kBbpAgc8, 0x18365EFAu, false,
                           OP_RADIO_CONTROL_WRITE);
    case RADIO_INIT_AGC9_WRITE:
      return writeRegister(kBbpAgc9, 0x18365EFAu, false,
                           OP_RADIO_CONTROL_WRITE);
    case RADIO_INIT_MAC_EFUSE:
      beginEfuseRead(EFUSE_MAC, kEfuseMacAddress, 6);
      return true;
    case RADIO_INIT_MAC_BURST: {
      uint8_t mac[8] = {};
      memcpy(mac, runtime.status.radio_mac, sizeof(runtime.status.radio_mac));
      return queueBurstWrite(kMacAddressDw0, mac, sizeof(mac));
    }
    case RADIO_INIT_BSSID_BURST: {
      uint8_t mac[8] = {};
      memcpy(mac, runtime.status.radio_mac, sizeof(runtime.status.radio_mac));
      return queueBurstWrite(kMacBssidDw0, mac, sizeof(mac));
    }
    case RADIO_INIT_FIRMWARE_MAC:
      return queueFirmwareCommand(kFirmwareCommandMacAddress,
                                  runtime.status.radio_mac,
                                  sizeof(runtime.status.radio_mac));
    case RADIO_INIT_RESET_MAC:
      return writeRegister(kMacSystemControl, 0, false,
                           OP_RADIO_CONTROL_WRITE);
    case RADIO_INIT_RESET_RF_BYPASS:
      return writeRegister(kRfBypass0, 0, false, OP_RADIO_CONTROL_WRITE);
    case RADIO_INIT_RESET_RF_SETTING:
      return writeRegister(kRfSetting0, 0, false, OP_RADIO_CONTROL_WRITE);
    case RADIO_INIT_CAL_TEMP:
      return queueCalibration(kCalibrationTemperature, 0);
    case RADIO_INIT_CAL_RXDC:
      return queueCalibration(kCalibrationRxDc, 1);
    case RADIO_INIT_CAL_RC:
      return queueCalibration(kCalibrationRc, 0);
    case RADIO_INIT_ENABLE_MAC:
      return writeRegister(kMacSystemControl, 0x0C, false,
                           OP_RADIO_CONTROL_WRITE);
    case RADIO_INIT_CHANNEL_POWER: {
      const uint8_t index = runtime.status.radio_channel_index;
      if (index >= sizeof(kChannels) / sizeof(kChannels[0])) {
        radioFail(0x58);
        return false;
      }
      beginEfuseRead(EFUSE_CHANNEL_POWER,
                     channelPowerAddress(kChannels[index].channel), 8);
      return true;
    }
    case RADIO_INIT_CHANNEL_WRITE:
      return queueChannel(kChannels[runtime.status.radio_channel_index],
                          runtime.status.radio_channel_power);
    case RADIO_INIT_CHANNEL_CANDIDATES:
      return queueChannelCandidates();
    case RADIO_INIT_BEACON_WRITE_0:
      prepareBeacon(false);
      return queueBurstWrite(kBeaconBase, runtime.beacon_data, 48);
    case RADIO_INIT_BEACON_WRITE_1:
      return queueBurstWrite(kBeaconBase + 48, runtime.beacon_data + 48, 28);
    case RADIO_INIT_BEACON_TIME_READ:
      return readRegister(kBeaconTimeConfig, false,
                          OP_RADIO_BEACON_TIME_READ);
    case RADIO_INIT_BEACON_TIME_WRITE:
      return writeRegister(kBeaconTimeConfig, runtime.beacon_time_value, false,
                           OP_RADIO_CONTROL_WRITE);
    case RADIO_INIT_BEACON_CAL:
      return queueCalibration(kCalibrationRxDc, 0);
    default:
      return false;
  }
}
bool queueRadioRead(uint8_t ep_addr, uint8_t* buffer, bool& pending) {
  if (pending || ep_addr == 0 || buffer == nullptr) return pending;
  if (!usbh_edpt_claim(runtime.status.dev_addr, ep_addr)) {
    runtime.status.radio_read_fail_count++;
    return false;
  }
  pending = true;
  runtime.status.radio_read_submit_count++;
  if (!usbh_edpt_xfer(runtime.status.dev_addr, ep_addr, buffer,
                      kRadioReadPacketSize)) {
    pending = false;
    usbh_edpt_release(runtime.status.dev_addr, ep_addr);
    runtime.status.radio_read_fail_count++;
    runtime.status.last_radio_result = 0xFF;
    return false;
  }
  return true;
}

void queueRadioReads() {
  queueRadioRead(runtime.status.ep_command_in, runtime.command_in_data,
                 runtime.command_in_pending);
  queueRadioRead(runtime.status.ep_wlan_in, runtime.wlan_in_data,
                 runtime.wlan_in_pending);
}

void requestPairing(bool enable, bool count_request) {
  if (enable) {
    if (count_request) runtime.status.pairing_request_count++;
    runtime.pairing_deadline_us = time_us_32() + kPairingWindowUs;
  } else {
    if (count_request &&
        (runtime.pairing_desired || runtime.status.pairing_active)) {
      runtime.status.pairing_cancel_count++;
    }
    runtime.pairing_deadline_us = 0;
  }
  runtime.pairing_desired = enable;
  runtime.status.pairing_requested = enable;
}

void servicePairing() {
  if (runtime.pairing_button_pending) {
    runtime.pairing_button_pending = false;
    requestPairing(true, true);
  }
  if (runtime.pairing_desired && runtime.pairing_deadline_us != 0 &&
      static_cast<int32_t>(time_us_32() - runtime.pairing_deadline_us) >= 0) {
    runtime.status.pairing_timeout_count++;
    requestPairing(false, false);
  }
  if (runtime.status.pairing_update_phase == PAIRING_UPDATE_IDLE &&
      runtime.pairing_desired != runtime.status.pairing_active) {
    prepareBeacon(runtime.pairing_desired);
    runtime.status.pairing_update_phase = PAIRING_UPDATE_BEACON_0;
  }
  if (runtime.radio_out_pending || !actionDue()) return;
  if (runtime.status.pairing_update_phase == PAIRING_UPDATE_BEACON_0) {
    queueBurstWrite(kBeaconBase, runtime.beacon_data, 48);
  } else if (runtime.status.pairing_update_phase ==
             PAIRING_UPDATE_BEACON_1) {
    queueBurstWrite(kBeaconBase + 48, runtime.beacon_data + 48, 28);
  }
}

void inspectWlanFrame(const uint8_t* packet, uint32_t length) {
  static constexpr uint32_t kRxWiLength = 32;
  static constexpr uint32_t kWlanHeaderLength = 24;
  if (packet == nullptr ||
      length < kRxWiLength + kWlanHeaderLength) {
    return;
  }
  runtime.status.radio_last_wcid = packet[4];
  const uint8_t* wlan = packet + kRxWiLength;
  const uint16_t frame_control =
      static_cast<uint16_t>(wlan[0]) |
      (static_cast<uint16_t>(wlan[1]) << 8);
  const uint8_t type = static_cast<uint8_t>((frame_control >> 2) & 0x03u);
  const uint8_t subtype =
      static_cast<uint8_t>((frame_control >> 4) & 0x0Fu);
  runtime.status.radio_last_frame_type = type;
  runtime.status.radio_last_frame_subtype = subtype;
  memcpy(runtime.status.radio_last_destination, wlan + 4, 6);
  memcpy(runtime.status.radio_last_source, wlan + 10, 6);
  if (type == 0 && subtype == 0) {
    runtime.status.radio_association_request_count++;
    beginClientAssociation(wlan + 10);
  } else if (type == 0 && subtype == 7) {
    const uint8_t* body = wlan + kWlanHeaderLength;
    uint32_t body_length = length - kRxWiLength - kWlanHeaderLength;
    if (body_length >= 4 && body[0] != 0x70 && body[2] == 0x70) {
      body += 2;  // MT76 L2 padding after the 802.11 header.
      body_length -= 2;
    }
    if (body_length >= 2 && body[0] == 0x70 && body[1] == 0x01) {
      runtime.status.radio_pair_request_count++;
      if (sameClientAddress(wlan + 10) &&
          runtime.status.radio_client_phase ==
              CLIENT_UPDATE_WAIT_PAIR_REQUEST) {
        runtime.status.radio_client_phase = CLIENT_UPDATE_PAIR_RESPONSE;
      }
    }
  } else if (type == 2 && subtype == 8) {
    runtime.status.radio_data_packet_count++;
  }
}

void inspectRadioTransfer(const uint8_t* data, uint32_t length) {
  if (data == nullptr || length <= 8) return;
  const uint32_t header = readLe32(data);
  const uint8_t port = static_cast<uint8_t>((header >> 27) & 0x07u);
  if (port == 1) {
    const uint8_t event_type =
        static_cast<uint8_t>((header >> 20) & 0x0Fu);
    runtime.status.radio_last_event_type = event_type;
    switch (event_type) {
      case 0:
        runtime.status.radio_event_done_count++;
        break;
      case 4:
        runtime.status.radio_event_button_count++;
        runtime.pairing_button_pending = true;
        break;
      case 12:
        runtime.status.radio_event_packet_count++;
        inspectWlanFrame(data + 4, length - 8);
        break;
      case 14:
        runtime.status.radio_event_lost_count++;
        runtime.status.radio_last_wcid = data[4];
        break;
      default:
        break;
    }
  } else if (port == 0 && ((header >> 19) & 0x01u) != 0) {
    inspectWlanFrame(data + 4, length - 8);
  }
}

}  // namespace

void usb_xbox_wireless_adapter_init() {
  memset(&runtime, 0, sizeof(runtime));
  runtime.status.enabled = true;
  runtime.status.phase = XBOX_WIRELESS_FW_DISABLED;
}

bool usb_xbox_wireless_adapter_open(
    uint8_t dev_addr, const tusb_desc_interface_t* desc_itf,
    uint16_t max_len) {
  uint16_t vid = 0;
  uint16_t pid = 0;
  if (desc_itf == nullptr || !tuh_vid_pid_get(dev_addr, &vid, &pid) ||
      vid != kMicrosoftVid || pid != kAdapterPid ||
      desc_itf->bInterfaceNumber != 0) {
    return false;
  }

  XboxWirelessAdapterStatus previous = runtime.status;
  memset(&runtime, 0, sizeof(runtime));
  runtime.status.enabled = true;
  runtime.status.opened = true;
  runtime.status.dev_addr = dev_addr;
  runtime.status.itf_num = desc_itf->bInterfaceNumber;
  runtime.status.phase = XBOX_WIRELESS_FW_OPEN;
  runtime.status.control_submit_count = previous.control_submit_count;
  runtime.status.control_success_count = previous.control_success_count;
  runtime.status.control_fail_count = previous.control_fail_count;
  runtime.status.bulk_submit_count = previous.bulk_submit_count;
  runtime.status.bulk_success_count = previous.bulk_success_count;
  runtime.status.bulk_fail_count = previous.bulk_fail_count;
  runtime.status.poll_count = previous.poll_count;

  const uint8_t* ptr = reinterpret_cast<const uint8_t*>(desc_itf) +
                       desc_itf->bLength;
  const uint8_t* end = reinterpret_cast<const uint8_t*>(desc_itf) + max_len;
  uint8_t opened = 0;
  while (ptr + 2 <= end && ptr[0] >= 2 && ptr + ptr[0] <= end &&
         opened < desc_itf->bNumEndpoints) {
    if (ptr[1] == TUSB_DESC_INTERFACE) break;
    if (ptr[1] == TUSB_DESC_ENDPOINT &&
        ptr[0] >= sizeof(tusb_desc_endpoint_t)) {
      const auto* ep = reinterpret_cast<const tusb_desc_endpoint_t*>(ptr);
      if (!tuh_edpt_open(dev_addr, ep)) {
        fail(60);
        return false;
      }
      const uint8_t address = ep->bEndpointAddress;
      // MT76 endpoint 5 carries MCU events; endpoint 4 carries raw WLAN frames.
      // The interface descriptor lists endpoint 4 first, so bind by number.
      if (address == 0x85) runtime.status.ep_command_in = address;
      if (address == 0x84) runtime.status.ep_wlan_in = address;
      if (address == 0x04) runtime.status.ep_firmware_out = address;
      opened++;
    }
    ptr += ptr[0];
  }
  if (runtime.status.ep_command_in == 0 ||
      runtime.status.ep_wlan_in == 0 ||
      runtime.status.ep_firmware_out == 0 ||
      !firmwareLayoutValid()) {
    fail(61);
    return false;
  }
  return true;
}

bool usb_xbox_wireless_adapter_set_config(uint8_t dev_addr,
                                           uint8_t itf_num) {
  if (!usb_xbox_wireless_adapter_owns(dev_addr) ||
      runtime.status.itf_num != itf_num) {
    return false;
  }
  runtime.status.mounted = true;
  runtime.status.phase = XBOX_WIRELESS_FW_CHECK;
  runtime.next_action_us = time_us_32();
  usbh_driver_set_config_complete(dev_addr, itf_num);
  return true;
}

bool usb_xbox_wireless_adapter_xfer_cb(uint8_t dev_addr, uint8_t ep_addr,
                                        xfer_result_t result,
                                        uint32_t xferred_bytes) {
  if (!usb_xbox_wireless_adapter_owns(dev_addr)) return false;

  bool* radio_pending = nullptr;
  const uint8_t* radio_buffer = nullptr;
  if (ep_addr == runtime.status.ep_command_in) {
    radio_pending = &runtime.command_in_pending;
    radio_buffer = runtime.command_in_data;
  } else if (ep_addr == runtime.status.ep_wlan_in) {
    radio_pending = &runtime.wlan_in_pending;
    radio_buffer = runtime.wlan_in_data;
  }

  if (radio_pending != nullptr) {
    if (!*radio_pending) return false;
    *radio_pending = false;
    runtime.status.last_radio_result = static_cast<uint8_t>(result);
    if (result == XFER_RESULT_SUCCESS) {
      runtime.status.radio_read_success_count++;
      inspectRadioTransfer(radio_buffer, xferred_bytes);
      runtime.status.last_radio_ep = ep_addr;
      runtime.status.last_radio_len =
          static_cast<uint16_t>(xferred_bytes > 0xFFFFu ? 0xFFFFu
                                                        : xferred_bytes);
      memset(runtime.status.last_radio_head, 0,
             sizeof(runtime.status.last_radio_head));
      const uint32_t copy_length =
          xferred_bytes < sizeof(runtime.status.last_radio_head)
              ? xferred_bytes
              : sizeof(runtime.status.last_radio_head);
      if (copy_length != 0) {
        memcpy(runtime.status.last_radio_head, radio_buffer, copy_length);
      }
      if (ep_addr == runtime.status.ep_command_in) {
        runtime.status.radio_command_success_count++;
        runtime.status.last_command_len = runtime.status.last_radio_len;
        memset(runtime.status.last_command_head, 0,
               sizeof(runtime.status.last_command_head));
        const uint32_t command_copy =
            xferred_bytes < sizeof(runtime.status.last_command_head)
                ? xferred_bytes : sizeof(runtime.status.last_command_head);
        memcpy(runtime.status.last_command_head, radio_buffer, command_copy);
      } else {
        runtime.status.radio_wlan_success_count++;
        runtime.status.last_wlan_len = runtime.status.last_radio_len;
        memset(runtime.status.last_wlan_head, 0,
               sizeof(runtime.status.last_wlan_head));
        const uint32_t wlan_copy =
            xferred_bytes < sizeof(runtime.status.last_wlan_head)
                ? xferred_bytes : sizeof(runtime.status.last_wlan_head);
        memcpy(runtime.status.last_wlan_head, radio_buffer, wlan_copy);
      }
    } else {
      runtime.status.radio_read_fail_count++;
    }
    return true;
  }

  if (ep_addr == runtime.status.ep_firmware_out &&
      runtime.radio_out_pending) {
    runtime.radio_out_pending = false;
    if (result != XFER_RESULT_SUCCESS ||
        xferred_bytes != runtime.radio_out_length) {
      runtime.status.radio_write_fail_count++;
      if (++runtime.radio_write_retry_count > kRadioCommandRetryLimit) {
        if (runtime.status.radio_init_phase == RADIO_INIT_READY &&
            runtime.status.pairing_update_phase != PAIRING_UPDATE_IDLE) {
          runtime.status.pairing_error_count++;
          runtime.status.pairing_update_phase = PAIRING_UPDATE_IDLE;
          runtime.pairing_desired = runtime.status.pairing_active;
          runtime.status.pairing_requested =
              runtime.status.pairing_active;
          runtime.radio_write_retry_count = 0;
        } else {
          runtime.status.radio_init_error = 2;
          runtime.status.radio_init_phase = RADIO_INIT_FAILED;
        }
      } else {
        runtime.next_action_us = time_us_32() + kRadioCommandDelayUs;
      }
      return true;
    }
    runtime.radio_write_retry_count = 0;
    runtime.status.radio_write_success_count++;
    if (runtime.status.radio_client_phase == CLIENT_UPDATE_WCID_WRITE) {
      runtime.status.radio_client_phase = CLIENT_UPDATE_ADD;
      runtime.next_action_us = time_us_32() + kRadioCommandDelayUs;
      return true;
    }
    if (runtime.status.radio_client_phase == CLIENT_UPDATE_ADD) {
      runtime.status.radio_client_phase = CLIENT_UPDATE_ASSOC_RESPONSE;
      runtime.next_action_us = time_us_32() + kRadioCommandDelayUs;
      return true;
    }
    if (runtime.status.radio_client_phase == CLIENT_UPDATE_ASSOC_RESPONSE) {
      runtime.status.radio_client_phase = CLIENT_UPDATE_WAIT_PAIR_REQUEST;
      runtime.status.radio_association_response_count++;
      runtime.next_action_us = time_us_32() + kRadioCommandDelayUs;
      return true;
    }
    if (runtime.status.radio_client_phase == CLIENT_UPDATE_PAIR_RESPONSE) {
      runtime.status.radio_client_phase = CLIENT_UPDATE_PAIRED;
      runtime.status.radio_pair_response_count++;
      requestPairing(false, false);
      runtime.next_action_us = time_us_32() + kRadioCommandDelayUs;
      return true;
    }
    if (runtime.status.radio_init_phase == RADIO_INIT_READY &&
        runtime.status.pairing_update_phase != PAIRING_UPDATE_IDLE) {
      if (runtime.status.pairing_update_phase == PAIRING_UPDATE_BEACON_0) {
        runtime.status.pairing_update_phase = PAIRING_UPDATE_BEACON_1;
      } else {
        runtime.status.pairing_update_phase = PAIRING_UPDATE_IDLE;
        runtime.status.pairing_active = runtime.pairing_desired;
        runtime.status.pairing_beacon_update_count++;
      }
      runtime.next_action_us = time_us_32() + kRadioCommandDelayUs;
      return true;
    }
    switch (runtime.status.radio_init_phase) {
      case RADIO_INIT_SELECT_RX:
        runtime.status.radio_init_phase = RADIO_INIT_POWER_ON;
        break;
      case RADIO_INIT_POWER_ON:
        runtime.status.radio_init_phase = RADIO_INIT_LOAD_RF_BBP;
        break;
      case RADIO_INIT_LOAD_RF_BBP:
        runtime.radio_register_index = 0;
        runtime.status.radio_init_phase = RADIO_INIT_REGISTER_WRITE;
        break;
      case RADIO_INIT_MAC_BURST:
        runtime.status.radio_init_phase = RADIO_INIT_BSSID_BURST;
        break;
      case RADIO_INIT_BSSID_BURST:
        runtime.status.radio_init_phase = RADIO_INIT_FIRMWARE_MAC;
        break;
      case RADIO_INIT_FIRMWARE_MAC:
        runtime.status.radio_init_phase = RADIO_INIT_RESET_MAC;
        break;
      case RADIO_INIT_CAL_TEMP:
        runtime.status.radio_init_phase = RADIO_INIT_CAL_RXDC;
        break;
      case RADIO_INIT_CAL_RXDC:
        runtime.status.radio_init_phase = RADIO_INIT_CAL_RC;
        break;
      case RADIO_INIT_CAL_RC:
        runtime.status.radio_channel_index = 0;
        runtime.status.radio_init_phase = RADIO_INIT_ENABLE_MAC;
        break;
      case RADIO_INIT_CHANNEL_WRITE:
        if (++runtime.status.radio_channel_index <
            sizeof(kChannels) / sizeof(kChannels[0])) {
          runtime.status.radio_init_phase = RADIO_INIT_CHANNEL_POWER;
        } else {
          runtime.status.radio_init_phase = RADIO_INIT_CHANNEL_CANDIDATES;
        }
        break;
      case RADIO_INIT_CHANNEL_CANDIDATES:
        runtime.status.radio_init_phase = RADIO_INIT_BEACON_WRITE_0;
        break;
      case RADIO_INIT_BEACON_WRITE_0:
        runtime.status.radio_init_phase = RADIO_INIT_BEACON_WRITE_1;
        break;
      case RADIO_INIT_BEACON_WRITE_1:
        runtime.status.radio_init_phase = RADIO_INIT_BEACON_TIME_READ;
        break;
      case RADIO_INIT_BEACON_CAL:
        runtime.status.radio_init_phase = RADIO_INIT_READY;
        break;
      default:
        runtime.status.radio_init_error = 3;
        runtime.status.radio_init_phase = RADIO_INIT_FAILED;
        return true;
    }
    runtime.next_action_us = time_us_32() + kRadioCommandDelayUs;
    return true;
  }

  if (ep_addr != runtime.status.ep_firmware_out || !runtime.bulk_pending) {
    return false;
  }
  runtime.bulk_pending = false;
  const uint32_t expected = runtime.chunk_rounded_length + 8u;
  runtime.status.last_bulk_result = static_cast<uint8_t>(result);
  runtime.status.last_bulk_actual = xferred_bytes;
  runtime.status.last_bulk_expected = expected;
  runtime.status.last_bulk_payload = runtime.chunk_length;
  if (result != XFER_RESULT_SUCCESS || xferred_bytes != expected) {
    runtime.status.bulk_fail_count++;
    if (++runtime.chunk_retry_count <= kChunkRetryLimit) {
      // A PIO-USB/hub transaction can occasionally complete short. Clear the
      // device halt and reset the host data toggle before re-arming the same
      // MT76 DMA address and retransmitting the whole chunk. Never advance the
      // firmware source offset after a short write.
      runtime.bulk_recovery_needed = true;
      runtime.bulk_recovery_resume_phase =
          XBOX_WIRELESS_FW_CHUNK_ADDR;
      runtime.next_action_us = time_us_32() + 2000;
      runtime.status.phase = XBOX_WIRELESS_FW_CHUNK_ADDR;
    } else {
      restartFirmwareLoad(62);
    }
    return true;
  }
  runtime.status.bulk_success_count++;
  runtime.status.poll_attempt = 0;
  runtime.next_action_us = time_us_32() + kPollDelayUs;
  runtime.status.phase = XBOX_WIRELESS_FW_CHUNK_POLL;
  return true;
}

void usb_xbox_wireless_adapter_task() {
  if (!runtime.status.mounted ||
      runtime.status.phase == XBOX_WIRELESS_FW_FAILED) {
    return;
  }
  if (runtime.status.firmware_ready) {
    if (runtime.status.radio_init_phase == RADIO_INIT_READY) {
      servicePairing();
      serviceClientUpdate();
      queueRadioReads();
      return;
    }
    if (runtime.status.radio_init_phase == RADIO_INIT_FAILED) return;
    if (!runtime.radio_out_pending && !runtime.control_pending && actionDue()) {
      scheduleRadioInitCommand();
    }
    return;
  }
  if (runtime.control_pending || runtime.bulk_pending || !actionDue()) return;
  if (runtime.bulk_recovery_needed) {
    submitClearEndpointHalt();
    return;
  }

  switch (runtime.status.phase) {
    case XBOX_WIRELESS_FW_CHECK:
      readRegister(kFceDmaAddress, true, OP_CHECK);
      break;
    case XBOX_WIRELESS_FW_RESET_PATCH_READ:
      readRegister(kRfPatch, true, OP_RESET_PATCH_READ);
      break;
    case XBOX_WIRELESS_FW_RESET_PATCH_WRITE:
      writeRegister(kRfPatch, runtime.rf_patch_value & ~(1u << 19), true,
                    OP_RESET_PATCH_WRITE);
      break;
    case XBOX_WIRELESS_FW_RESET_IVB:
      loadIvb(OP_RESET_IVB);
      break;
    case XBOX_WIRELESS_FW_RESET_POLL:
      readRegister(kFceDmaAddress, true, OP_RESET_POLL);
      break;
    case XBOX_WIRELESS_FW_DMA_INIT: {
      const RegisterWrite& command = kDmaInitialization[runtime.init_index];
      writeRegister(command.address, command.value, command.config,
                    OP_DMA_INIT);
      break;
    }
    case XBOX_WIRELESS_FW_CHUNK_ADDR:
      writeRegister(kFceDmaAddress, currentTargetAddress(), true,
                    OP_CHUNK_ADDR);
      break;
    case XBOX_WIRELESS_FW_CHUNK_LEN:
      writeRegister(kFceDmaLength, runtime.chunk_length << 16, true,
                    OP_CHUNK_LEN);
      break;
    case XBOX_WIRELESS_FW_CHUNK_BULK:
      submitBulkChunk();
      break;
    case XBOX_WIRELESS_FW_CHUNK_POLL:
      readRegister(kFceDmaLength, true, OP_CHUNK_POLL);
      break;
    case XBOX_WIRELESS_FW_FINAL_ZERO:
      writeRegister(kFceDmaAddress, 0, true, OP_FINAL_ZERO);
      break;
    case XBOX_WIRELESS_FW_FINAL_IVB:
      loadIvb(OP_FINAL_IVB);
      break;
    case XBOX_WIRELESS_FW_FINAL_POLL:
      readRegister(kFceDmaAddress, true, OP_FINAL_POLL);
      break;
    default:
      break;
  }
}

void usb_xbox_wireless_adapter_close(uint8_t dev_addr) {
  if (!usb_xbox_wireless_adapter_owns(dev_addr)) return;
  XboxWirelessAdapterStatus previous = runtime.status;
  memset(&runtime, 0, sizeof(runtime));
  runtime.status.enabled = true;
  runtime.status.phase = XBOX_WIRELESS_FW_DISABLED;
  runtime.status.control_submit_count = previous.control_submit_count;
  runtime.status.control_success_count = previous.control_success_count;
  runtime.status.control_fail_count = previous.control_fail_count;
  runtime.status.bulk_submit_count = previous.bulk_submit_count;
  runtime.status.bulk_success_count = previous.bulk_success_count;
  runtime.status.bulk_fail_count = previous.bulk_fail_count;
  runtime.status.poll_count = previous.poll_count;
}

bool usb_xbox_wireless_adapter_owns(uint8_t dev_addr) {
  return runtime.status.opened && runtime.status.dev_addr == dev_addr;
}

bool usb_xbox_wireless_adapter_transport_ready() {
  return runtime.status.mounted && runtime.status.firmware_ready &&
         runtime.status.radio_init_phase == RADIO_INIT_READY &&
         runtime.status.radio_init_error == 0;
}

bool usb_xbox_wireless_adapter_bus_exclusive() {
  return runtime.status.mounted &&
         runtime.status.phase != XBOX_WIRELESS_FW_FAILED &&
         (!runtime.status.firmware_ready ||
          runtime.status.radio_init_phase != RADIO_INIT_READY);
}

bool usb_xbox_wireless_adapter_set_pairing(bool enable) {
  if (!usb_xbox_wireless_adapter_transport_ready()) return false;
  requestPairing(enable, true);
  return true;
}

uint32_t usb_xbox_wireless_adapter_pairing_remaining_ms() {
  if (!runtime.pairing_desired || runtime.pairing_deadline_us == 0) return 0;
  const uint32_t now = time_us_32();
  if (static_cast<int32_t>(now - runtime.pairing_deadline_us) >= 0) return 0;
  return (runtime.pairing_deadline_us - now + 999u) / 1000u;
}

XboxWirelessAdapterStatus usb_xbox_wireless_adapter_status() {
  return runtime.status;
}

#else

void usb_xbox_wireless_adapter_init() {}
bool usb_xbox_wireless_adapter_open(
    uint8_t, const tusb_desc_interface_t*, uint16_t) { return false; }
bool usb_xbox_wireless_adapter_set_config(uint8_t, uint8_t) { return false; }
bool usb_xbox_wireless_adapter_xfer_cb(
    uint8_t, uint8_t, xfer_result_t, uint32_t) { return false; }
void usb_xbox_wireless_adapter_task() {}
void usb_xbox_wireless_adapter_close(uint8_t) {}
bool usb_xbox_wireless_adapter_owns(uint8_t) { return false; }
bool usb_xbox_wireless_adapter_bus_exclusive() { return false; }
bool usb_xbox_wireless_adapter_transport_ready() { return false; }
bool usb_xbox_wireless_adapter_set_pairing(bool) { return false; }
uint32_t usb_xbox_wireless_adapter_pairing_remaining_ms() { return 0; }
XboxWirelessAdapterStatus usb_xbox_wireless_adapter_status() {
  XboxWirelessAdapterStatus status = {};
  return status;
}

#endif
