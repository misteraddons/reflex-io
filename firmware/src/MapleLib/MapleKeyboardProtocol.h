#pragma once
#include <stdint.h>

// Dreamcast keyboard (function 0x40) GET_CONDITION reply: a header, the
// function word and two payload words, then the checksum. The payload is the
// HID boot-keyboard layout: modifiers, LEDs and six USB usage codes (KOS
// kbd_cond_t). Each payload word holds its four bytes high byte first, as
// readPacket leaves them: modifiers in bits 31:24 of word 0, then LEDs, key 1
// and key 2; keys 3-6 in word 1. Measured on the owner's Sega keyboard
// (2026-11-28): held keys fill bits 15:8, 7:0, then word 1's 31:24 and 23:16,
// and the modifier keys set bits 31:24 of word 0. The
// mouse's axes sit the other way round (MapleMouseProtocol.h): its words are
// 16-bit pairs.
constexpr uint8_t kMapleKeyboardConditionLength = 3;

inline bool mapleKeyboardChecksumValid(const uint32_t* words, uint32_t received,
                                       bool ended) {
  constexpr uint32_t kWords = kMapleKeyboardConditionLength + 1;
  if (!ended || received != kWords + 1 ||
      (words[0] & 0xff) != kMapleKeyboardConditionLength) return false;
  uint8_t checksum = 0;
  for (uint32_t i = 0; i < kWords; ++i) {
    const uint32_t word = words[i];
    checksum ^= uint8_t(word) ^ uint8_t(word >> 8) ^
                uint8_t(word >> 16) ^ uint8_t(word >> 24);
  }
  return (words[kWords] & 0xffffff00u) == 0 && uint8_t(words[kWords]) == checksum;
}

// Returns false for a frame that is not a keyboard condition. A rollover
// report (more keys held than the keyboard can tell apart: usage 0x01 in the
// key slots) is a valid frame but carries no key state, so it sets rollover
// and leaves out unchanged; the caller keeps the keys it last saw.
inline bool decodeMapleKeyboardCondition(const uint32_t* words, uint8_t len,
                                         uint8_t sender, DreamcastKeyboardCondition& out,
                                         bool* rollover = nullptr) {
  if (rollover != nullptr) *rollover = false;
  if (len != kMapleKeyboardConditionLength + 1 ||
      (words[0] >> 24) != MAPLE_CMD_DATA_TRANSFER ||
      (words[0] & 0xff) != kMapleKeyboardConditionLength ||
      ((words[0] >> 16) & 0xff) != 0 ||
      ((words[0] >> 8) & 0xff) != sender) return false;
  if (words[1] != MAPLE_FUNC_KEYBOARD &&
      __builtin_bswap32(words[1]) != MAPLE_FUNC_KEYBOARD) return false;
  const uint8_t bytes[8] = {
    uint8_t(words[2] >> 24), uint8_t(words[2] >> 16), uint8_t(words[2] >> 8), uint8_t(words[2]),
    uint8_t(words[3] >> 24), uint8_t(words[3] >> 16), uint8_t(words[3] >> 8), uint8_t(words[3]),
  };
  DreamcastKeyboardCondition decoded;
  decoded.modifiers = bytes[0];
  decoded.leds = bytes[1];
  for (uint8_t i = 0; i < 6; ++i) {
    const uint8_t key = bytes[2 + i];
    if (key == 0x01) {  // ErrorRollOver
      if (rollover != nullptr) *rollover = true;
      return true;
    }
    // 0x02/0x03 are POST and undefined errors; 0x00 is no key.
    decoded.keys[i] = key >= 0x04 ? key : 0;
  }
  out = decoded;
  return true;
}
