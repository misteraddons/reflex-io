#pragma once

#include "../../core/controller_frame_state.h"
#include "../state/input_frame_runtime_state.h"

// Input-facing accessors for the shared controller-frame pipeline. Inputs own
// frame mutation, while delivery bookkeeping stays hidden behind this boundary.
// Composite inputs redirect child drivers into private source buffers so
// asynchronous USBCTRL_IRQ WebHID reads always see published logical frames.
inline controller_state_t* active_input_frames = controller_frames;

class ScopedInputFrameBuffer {
 public:
  explicit ScopedInputFrameBuffer(controller_state_t (&frames)[MAX_USB_OUT])
      : previous_(active_input_frames) {
    active_input_frames = frames;
  }
  ~ScopedInputFrameBuffer() { active_input_frames = previous_; }
  ScopedInputFrameBuffer(const ScopedInputFrameBuffer&) = delete;
  ScopedInputFrameBuffer& operator=(const ScopedInputFrameBuffer&) = delete;

 private:
  controller_state_t* previous_;
};

inline controller_state_t& inputFrame(uint8_t index) {
  return active_input_frames[index];
}

inline const controller_state_t& inputFrameConst(uint8_t index) {
  return active_input_frames[index];
}

inline uint8_t inputPortCount() {
  return inputFramePortCount();
}

inline void setInputPortCount(uint8_t port_count) {
  setInputFramePortCount(port_count);
}

bool anyInputFrameConnected(uint8_t port_count);
uint8_t connectedInputFrameCount(uint8_t port_count);

bool inputPollUpdated();

void beginInputPollCycle();

void markInputPollUpdated();

void clearInputFrameButtons(uint8_t index);

// Clears every transient input field (buttons, sticks centered, triggers,
// analog pad/buttons, paddle centered, spinner/mouse/touch) while keeping the
// capability bits and type name.
void neutralizeInputFrameState(controller_state_t& frame);

// Setting a frame disconnected also neutralizes it so no input stays held.
void setInputFrameConnected(uint8_t index, bool connected);

void setInputFrameConnected(controller_state_t& frame, bool connected);

// Passive interfaces cannot distinguish an idle pad from an empty connector.
// Observe each port independently; retain presence after release until mode reset.
inline void latchPassiveInputFrameConnection(controller_state_t& frame) {
  if (frame.digital_buttons != 0) {
    setInputFrameConnected(frame, true);
  }
}

void clearInputFrameTypeName(uint8_t index);

void clearInputFrameTypeName(controller_state_t& frame);

void setInputFrameTypeName(controller_state_t& frame, const char* name);

void setInputFrameTypeName(uint8_t index, const char* name);

void formatInputFrameTypeName(controller_state_t& frame,
                              const char* format, ...);

void formatInputFrameTypeName(uint8_t index, const char* format, ...);

void markInputFrameUpdated(uint8_t index);
