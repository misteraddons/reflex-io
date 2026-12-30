#pragma once

#include <stdint.h>

// Family BASIC keyboard (HVC-007), on the Famicom expansion port. The console
// drives OUT0 (row counter reset), OUT1 (column half; its falling edge steps
// the row counter) and OUT2 (matrix enable), and reads four key lines, D1-D4.
// Sources: NESdev "Family BASIC Keyboard" and "Expansion port", and the
// keyboard schematic and matrix at cmpslv3.stars.ne.jp/Famic/Fambas.htm.
// https://www.nesdev.org/wiki/Family_BASIC_Keyboard
//
// Line levels here are physical, before the console inverts D1-D4: a held key
// reads high. With the matrix off, all four lines read high; on the keyless
// tenth row, all four read low. An empty port is pulled high throughout, so
// those two reads identify the keyboard on every scan.
//
// The common Famicom adapter cable does not carry OUT2 or D2 and joins OUT1 to
// D3, so the keyboard needs the rewired plug described in
// docs/internal/classic2usb/famicom-keyboard.md. HDMI pins with that plug:
// OUT1 1, OUT0 2, D2 3, OUT2 4, D3 5, D4 6, D1 7.
namespace famicom_keyboard {

constexpr uint8_t kRows = 9;
constexpr uint8_t kReportKeys = 6;

// One scan: reset, two column halves for each of the nine key rows and the
// keyless tenth, then a read with the matrix off.
constexpr uint8_t kResetStep = 0;
constexpr uint8_t kFirstColumnStep = 1;
constexpr uint8_t kKeylessStep = kFirstColumnStep + kRows * 2;
constexpr uint8_t kDisabledStep = kKeylessStep + 2;
constexpr uint8_t kSteps = kDisabledStep + 1;

// NESdev gives about 50 CPU cycles (28 us) for the key lines to settle.
constexpr uint32_t kSettleUs = 60;
constexpr uint8_t kConnectScans = 3;
constexpr uint8_t kDisconnectScans = 8;

struct Outputs {
  bool reset;
  bool column;
  bool enable;
};

inline constexpr Outputs outputsForStep(uint8_t step) {
  return {step == kResetStep,
          step != kResetStep && (step == kDisabledStep || ((step - kFirstColumnStep) & 1) != 0),
          step != kDisabledStep};
}

// HID usages by matrix position: D1-D4 of the first column half, then D1-D4 of
// the second. Keys that a US keyboard also has send that key. The rest take
// the unused keys: STOP, at the right end of the number row, is Backspace,
// ^ is =, the yen key is backslash, : is ', _ is `, @ is Tab and KANA is Caps
// Lock. All but @ and KANA match the MiSTer NES core's keyboard option.
constexpr uint8_t kUsage[kRows][8] = {
  {0x41, 0x28, 0x2F, 0x30, 0x39, 0xE5, 0x31, 0x2A},  // F8 RETURN [ ]        KANA RSHIFT YEN STOP
  {0x40, 0x2B, 0x34, 0x33, 0x35, 0x38, 0x2D, 0x2E},  // F7 @ : ;             _ / - ^
  {0x3F, 0x12, 0x0F, 0x0E, 0x37, 0x36, 0x13, 0x27},  // F6 O L K             . , P 0
  {0x3E, 0x0C, 0x18, 0x0D, 0x10, 0x11, 0x26, 0x25},  // F5 I U J             M N 9 8
  {0x3D, 0x1C, 0x0A, 0x0B, 0x05, 0x19, 0x24, 0x23},  // F4 Y G H             B V 7 6
  {0x3C, 0x17, 0x15, 0x07, 0x09, 0x06, 0x22, 0x21},  // F3 T R D             F C 5 4
  {0x3B, 0x1A, 0x16, 0x04, 0x1B, 0x1D, 0x08, 0x20},  // F2 W S A             X Z E 3
  {0x3A, 0x29, 0x14, 0xE0, 0xE1, 0xE2, 0x1E, 0x1F},  // F1 ESC Q CTR         LSHIFT GRPH 1 2
  {0x4A, 0x52, 0x4F, 0x50, 0x51, 0x2C, 0x4C, 0x49},  // CLR/HOME UP RIGHT LEFT  DOWN SPACE DEL INS
};

enum class ScanEvent : uint8_t { None, Connected, Keys, Disconnected };

// One port's keyboard. Feed it each step's D1-D4 levels (D1 in bit 0); the
// last step of a scan returns what changed.
class Keyboard {
 public:
  ScanEvent sample(uint8_t step, uint8_t lines) {
    lines &= 0x0F;
    if (step == kResetStep) {
      signature_ = true;
      return ScanEvent::None;
    }
    if (step < kKeylessStep) {
      const uint8_t index = step - kFirstColumnStep;
      uint8_t& row = raw_[index >> 1];
      row = (index & 1) == 0 ? lines : static_cast<uint8_t>(row | (lines << 4));
      return ScanEvent::None;
    }
    if (lines != (step == kDisabledStep ? 0x0F : 0x00)) signature_ = false;
    return step == kDisabledStep ? finishScan() : ScanEvent::None;
  }

  void reset() { *this = Keyboard(); }
  bool connected() const { return connected_; }
  bool lastScanValid() const { return signature_; }
  uint8_t modifiers() const { return modifiers_; }
  const uint8_t* keys() const { return keys_; }
  uint8_t rawRow(uint8_t row) const { return row < kRows ? raw_[row] : 0; }

 private:
  ScanEvent finishScan() {
    if (!signature_) {
      validScans_ = 0;
      if (!connected_ || ++badScans_ < kDisconnectScans) return ScanEvent::None;
      reset();
      return ScanEvent::Disconnected;
    }
    badScans_ = 0;
    const bool keysChanged = updateKeys();
    if (connected_) return keysChanged ? ScanEvent::Keys : ScanEvent::None;
    if (++validScans_ < kConnectScans) return ScanEvent::None;
    connected_ = true;
    return ScanEvent::Connected;
  }

  // The matrix has one diode per row and none per key, so three held keys at
  // the corners of a rectangle also read as the fourth. Every such false key
  // leaves two rows sharing two or more closed columns.
  static void ambiguousKeys(const uint8_t* closed, uint8_t* ambiguous) {
    for (uint8_t row = 0; row < kRows; ++row) ambiguous[row] = 0;
    for (uint8_t a = 0; a + 1 < kRows; ++a) {
      for (uint8_t b = a + 1; b < kRows; ++b) {
        const uint8_t shared = closed[a] & closed[b];
        if ((shared & (shared - 1)) == 0) continue;
        ambiguous[a] |= shared;
        ambiguous[b] |= shared;
      }
    }
  }

  // A key counts as pressed after two scans and as released after three. A
  // new key that could be a false one waits until the others settle which it
  // is; keys already reported stay reported.
  bool updateKeys() {
    uint8_t closed[kRows], ambiguous[kRows], pressed[kRows];
    for (uint8_t row = 0; row < kRows; ++row) {
      const uint8_t recent = raw_[row] | previous_[row] | older_[row];
      stable_[row] = (raw_[row] & previous_[row]) | (stable_[row] & recent);
      closed[row] = recent | stable_[row];
    }
    ambiguousKeys(closed, ambiguous);

    bool changed = false;
    for (uint8_t row = 0; row < kRows; ++row) {
      const uint8_t released = reported_[row] & ~stable_[row];
      pressed[row] = raw_[row] & previous_[row] & ~ambiguous[row] & ~reported_[row];
      for (uint8_t column = 0; column < 8; ++column) {
        const uint8_t bit = 1u << column;
        if (released & bit) {
          release(kUsage[row][column]);
          reported_[row] &= ~bit;
          changed = true;
        }
      }
      older_[row] = previous_[row];
      previous_[row] = raw_[row];
    }
    // After every release, so a freed report slot can take a waiting key.
    for (uint8_t row = 0; row < kRows; ++row) {
      for (uint8_t column = 0; column < 8; ++column) {
        const uint8_t bit = 1u << column;
        if ((pressed[row] & bit) && press(kUsage[row][column])) {
          reported_[row] |= bit;
          changed = true;
        }
      }
    }
    return changed;
  }

  bool press(uint8_t usage) {
    if (usage >= 0xE0) {
      modifiers_ |= 1u << (usage - 0xE0);
      return true;
    }
    for (uint8_t& key : keys_) {
      if (key == 0) {
        key = usage;
        return true;
      }
    }
    return false;
  }

  void release(uint8_t usage) {
    if (usage >= 0xE0) {
      modifiers_ &= ~(1u << (usage - 0xE0));
      return;
    }
    for (uint8_t i = 0; i < kReportKeys; ++i) {
      if (keys_[i] != usage) continue;
      for (; i + 1 < kReportKeys; ++i) keys_[i] = keys_[i + 1];
      keys_[kReportKeys - 1] = 0;
    }
  }

  uint8_t raw_[kRows] = {};
  uint8_t previous_[kRows] = {};
  uint8_t older_[kRows] = {};
  uint8_t stable_[kRows] = {};
  uint8_t reported_[kRows] = {};
  uint8_t keys_[kReportKeys] = {};
  uint8_t modifiers_ = 0;
  uint8_t validScans_ = 0;
  uint8_t badScans_ = 0;
  bool signature_ = false;
  bool connected_ = false;
};

}  // namespace famicom_keyboard
