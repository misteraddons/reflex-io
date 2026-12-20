/*
 * SPDX-License-Identifier: MIT
 *
 * Xbox One/Series controller-host initialization packets. The protocol
 * values are interoperability facts cross-checked against the supplied MIT
 * RetroZordRebornNew XInput host and current upstream xpad behavior.
 */
#pragma once

#include <stdint.h>
#include <string.h>

struct XboxOneHostInitPacketSpec {
  uint16_t vid;
  uint16_t pid;
  const uint8_t* data;
  uint8_t len;
};

namespace xboxone_host_init {

constexpr uint16_t kAnyId = 0;

static const uint8_t kHoriIdentifyAck[] = {
    0x01, 0x20, 0x00, 0x09, 0x00, 0x04, 0x20,
    0x3A, 0x00, 0x00, 0x00, 0x80, 0x00};
static const uint8_t kPowerOn[] = {0x05, 0x20, 0x00, 0x01, 0x00};
static const uint8_t kXboxOneSInit[] = {
    0x05, 0x20, 0x00, 0x0F, 0x06, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x55, 0x53, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00};
static const uint8_t kEliteExtraInput[] = {
    0x4D, 0x10, 0x00, 0x02, 0x07, 0x00};
static const uint8_t kLedOn[] = {
    0x0A, 0x20, 0x00, 0x03, 0x00, 0x01, 0x14};
static const uint8_t kAuthDone[] = {
    0x06, 0x20, 0x00, 0x02, 0x01, 0x00};
static const uint8_t kPowerARumbleBegin[] = {
    0x09, 0x00, 0x00, 0x09, 0x00, 0x0F, 0x00,
    0x00, 0x1D, 0x1D, 0xFF, 0x00, 0x00};
static const uint8_t kPowerARumbleEnd[] = {
    0x09, 0x00, 0x00, 0x09, 0x00, 0x0F, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00};

// Order matters. Some Hori/PDP pads need their vendor setup before ordinary
// input starts, while PowerA pads need the short begin/end rumble pair.
static const XboxOneHostInitPacketSpec kPacketSpecs[] = {
    {0x0E6F, 0x0165, kHoriIdentifyAck, sizeof(kHoriIdentifyAck)},
    {0x0F0D, 0x0067, kHoriIdentifyAck, sizeof(kHoriIdentifyAck)},
    {kAnyId, kAnyId, kPowerOn, sizeof(kPowerOn)},
    // Match upstream xpad's device-qualified wired-mode workaround. Sending
    // this packet to a Series 0x0B12 pad prevents it from returning input
    // reports; only One S and Elite Series 2 require it after Bluetooth use.
    {0x045E, 0x02EA, kXboxOneSInit, sizeof(kXboxOneSInit)},
    {0x045E, 0x0B00, kXboxOneSInit, sizeof(kXboxOneSInit)},
    {0x045E, 0x0B00, kEliteExtraInput, sizeof(kEliteExtraInput)},
    // Current xpad sends both to every ordinary GIP input controller. The
    // authentication-donor view below deliberately omits AUTH_DONE so the
    // donor remains available for the console security exchange.
    {kAnyId, kAnyId, kLedOn, sizeof(kLedOn)},
    {kAnyId, kAnyId, kAuthDone, sizeof(kAuthDone)},
    {0x24C6, 0x541A, kPowerARumbleBegin, sizeof(kPowerARumbleBegin)},
    {0x24C6, 0x542A, kPowerARumbleBegin, sizeof(kPowerARumbleBegin)},
    {0x24C6, 0x543A, kPowerARumbleBegin, sizeof(kPowerARumbleBegin)},
    {0x24C6, 0x541A, kPowerARumbleEnd, sizeof(kPowerARumbleEnd)},
    {0x24C6, 0x542A, kPowerARumbleEnd, sizeof(kPowerARumbleEnd)},
    {0x24C6, 0x543A, kPowerARumbleEnd, sizeof(kPowerARumbleEnd)},
};

inline bool applies(const XboxOneHostInitPacketSpec& spec, uint16_t vid,
                    uint16_t pid) {
  return (spec.vid == kAnyId || spec.vid == vid) &&
         (spec.pid == kAnyId || spec.pid == pid);
}

inline bool appliesToAuthDonor(const XboxOneHostInitPacketSpec& spec,
                               uint16_t vid, uint16_t pid) {
  // AUTH_DONE is correct for an ordinary input controller, but it tells an
  // authentication donor that the security exchange is already complete.
  return applies(spec, vid, pid) && spec.data != kAuthDone;
}

inline uint8_t packetCount(uint16_t vid, uint16_t pid) {
  uint8_t count = 0;
  for (const auto& spec : kPacketSpecs) {
    if (applies(spec, vid, pid)) {
      count++;
    }
  }
  return count;
}

inline uint8_t authDonorPacketCount(uint16_t vid, uint16_t pid) {
  uint8_t count = 0;
  for (const auto& spec : kPacketSpecs) {
    if (appliesToAuthDonor(spec, vid, pid)) {
      count++;
    }
  }
  return count;
}

inline bool packetAtImpl(uint16_t vid, uint16_t pid, uint8_t ordinal,
                         uint8_t sequence, uint8_t* out,
                         uint8_t out_capacity, uint8_t* out_len,
                         bool auth_donor) {
  if (out == nullptr || out_len == nullptr) {
    return false;
  }
  uint8_t match = 0;
  for (const auto& spec : kPacketSpecs) {
    const bool selected = auth_donor
        ? appliesToAuthDonor(spec, vid, pid)
        : applies(spec, vid, pid);
    if (!selected) {
      continue;
    }
    if (match++ != ordinal) {
      continue;
    }
    if (spec.len > out_capacity || spec.len < 3) {
      return false;
    }
    memcpy(out, spec.data, spec.len);
    out[2] = sequence;
    *out_len = spec.len;
    return true;
  }
  return false;
}

inline bool packetAt(uint16_t vid, uint16_t pid, uint8_t ordinal,
                     uint8_t sequence, uint8_t* out, uint8_t out_capacity,
                     uint8_t* out_len) {
  return packetAtImpl(vid, pid, ordinal, sequence, out, out_capacity,
                      out_len, false);
}

inline bool authDonorPacketAt(uint16_t vid, uint16_t pid, uint8_t ordinal,
                              uint8_t sequence, uint8_t* out,
                              uint8_t out_capacity, uint8_t* out_len) {
  return packetAtImpl(vid, pid, ordinal, sequence, out, out_capacity,
                      out_len, true);
}

}  // namespace xboxone_host_init
