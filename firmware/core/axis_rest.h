#pragma once

#include <Arduino.h>

// Where a stick axis rests, so that its offset can be taken off.
//
// Pads are normally connected with their sticks at rest, so a first reading near
// the middle counts at once. What counts for good is where the axis then stands
// still near the middle. A stick that rests further off merely passes through it.
class AxisRest {
public:
  bool known() const { return state == State::Guessed || state == State::Learned; }
  bool learned() const { return state == State::Learned; }
  // Zero until known.
  int16_t center() const { return rest; }

  // Call with every reading until learned(). `other` is the stick's other axis:
  // while the stick is pushed along it, this axis is not at rest either. `reach`
  // is the largest offset, `jitter` what an axis standing still may move.
  void __attribute__((noinline)) watch(int16_t raw, int16_t other, int16_t reach,
                                       int16_t jitter, uint16_t stillMs) {
    // Milliseconds, nearly. millis() would divide 64 bits for every axis and poll.
    const uint16_t now = static_cast<uint16_t>(micros() >> 10);
    const bool near = within(raw, reach);
    const bool pushed = !within(other, 2 * reach);
    if (state == State::Unseen) {
      state = near && !pushed ? State::Guessed : State::Waiting;
      if (known()) rest = raw;
    } else if (!pushed && within(int32_t(raw) - stillAt, jitter)) {
      if (near && static_cast<uint16_t>(now - stillSinceMs) >= stillMs) {
        if (!known() || !within(int32_t(raw) - rest, jitter)) rest = raw;
        state = State::Learned;
      }
      return;
    }
    stillAt = raw;
    stillSinceMs = now;
  }

private:
  enum class State : uint8_t { Unseen, Guessed, Waiting, Learned };

  static bool within(int32_t value, int32_t limit) { return value <= limit && value >= -limit; }

  int16_t rest = 0;
  int16_t stillAt = 0;
  uint16_t stillSinceMs = 0;
  State state = State::Unseen;
};
