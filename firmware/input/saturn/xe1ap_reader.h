#pragma once

#include <stdint.h>

// Dempa XE-1AP, Mega Drive plug, "MD" and "Analog" switch positions.
//
// Pulling TH low asks for one report. The pad then sends twelve nibbles on
// D0-D3 at its own pace, about 370 us in all. TR is low while a nibble is
// valid; TL is low for the first of each pair and high for the second.
namespace xe1ap {

constexpr uint8_t kNibbles = 12;
constexpr uint8_t kSampleBits = 5;
constexpr uint8_t kSamplesPerWord = 4;
constexpr uint8_t kWords = kNibbles / kSamplesPerWord;

// Longest wait for a complete report, and the time between two requests.
constexpr uint32_t kReportUs = 1000;
constexpr uint32_t kRequestIntervalUs = 8000;
constexpr uint32_t kProbeIntervalUs = 250000;
constexpr uint8_t kConfirmReports = 2;
constexpr uint8_t kLeaveMisses = 8;
// Its resting lines can pass for a Genesis pad, so those are searched too.
constexpr uint8_t kPadProbes = 8;

struct Pins {
  uint8_t d0, d1, d2, d3, tl;
};

// Neighbouring GPIOs are captured together. Each sample is the runs in
// ascending pin order, the lowest run in the top bits.
struct Run {
  uint8_t first, length;
};

struct Capture {
  Run runs[kSampleBits];
  uint8_t runCount;
  uint8_t bit[kSampleBits];  // Sample bit of d0, d1, d2, d3, tl.
};

inline Capture captureFor(const Pins& pins) {
  const uint8_t gpio[kSampleBits] = {pins.d0, pins.d1, pins.d2, pins.d3, pins.tl};
  uint32_t mask = 0;
  for (const uint8_t pin : gpio) mask |= 1u << pin;

  Capture capture = {};
  uint8_t remaining = kSampleBits;
  for (uint8_t pin = 0; pin < 32; ++pin) {
    if (!((mask >> pin) & 1u)) continue;
    Run run = {pin, 0};
    while (pin < 32 && ((mask >> pin) & 1u)) {
      ++run.length;
      ++pin;
    }
    remaining -= run.length;
    for (uint8_t i = 0; i < kSampleBits; ++i) {
      if (gpio[i] >= run.first && gpio[i] < run.first + run.length) {
        capture.bit[i] = remaining + (gpio[i] - run.first);
      }
    }
    capture.runs[capture.runCount++] = run;
  }
  return capture;
}

struct Report {
  uint8_t x, y, throttle;  // 0 is left, up and throttle down.
  bool a, b, c, d;         // Shoulders: A/B on the right, C/D on the left.
  bool a2, b2;             // The small A' and B'.
  bool e1, e2, start, select;
};

inline bool operator==(const Report& l, const Report& r) {
  return l.x == r.x && l.y == r.y && l.throttle == r.throttle && l.a == r.a &&
         l.b == r.b && l.c == r.c && l.d == r.d && l.a2 == r.a2 &&
         l.b2 == r.b2 && l.e1 == r.e1 && l.e2 == r.e2 &&
         l.start == r.start && l.select == r.select;
}

inline bool decode(const uint32_t (&words)[kWords], const Capture& capture,
                   Report& report) {
  uint8_t nibble[kNibbles];
  for (uint8_t i = 0; i < kNibbles; ++i) {
    const uint8_t shift =
        (kSamplesPerWord - 1 - i % kSamplesPerWord) * kSampleBits;
    const uint8_t sample = (words[i / kSamplesPerWord] >> shift) & 0x1F;
    if (((sample >> capture.bit[4]) & 1u) != (i & 1u)) return false;
    nibble[i] = 0;
    for (uint8_t line = 0; line < 4; ++line) {
      nibble[i] |= ((sample >> capture.bit[line]) & 1u) << line;
    }
  }

  const auto pressed = [&](uint8_t index, uint8_t line) {
    return ((nibble[index] >> line) & 1u) == 0;
  };
  report.e1 = pressed(0, 3);
  report.e2 = pressed(0, 2);
  report.start = pressed(0, 1);
  report.select = pressed(0, 0);
  // Nibble 1 repeats A and B with A' and B' mixed in; the last one has all four.
  report.c = pressed(1, 1);
  report.d = pressed(1, 0);
  report.x = (nibble[2] << 4) | nibble[6];
  report.y = (nibble[3] << 4) | nibble[7];
  report.throttle = (nibble[5] << 4) | nibble[9];
  report.a = pressed(11, 3);
  report.b = pressed(11, 2);
  report.a2 = pressed(11, 1);
  report.b2 = pressed(11, 0);
  return true;
}

// One port's conversation with the pad.
struct PortState {
  bool active;   // An XE-1AP owns this port.
  bool waiting;  // A report was requested.
  bool fresh;    // `report` is new since the last publication.
  uint8_t good, misses, padProbes;
  uint32_t requestedUs;
  Report report;
};

}  // namespace xe1ap
