#pragma once

#include <stdint.h>

#include "xe1ap_reader.h"

// Captures one XE-1AP report per request without holding up the main loop.
namespace xe1ap_receiver {

// Arms the capture. Takes a free PIO state machine on first use; false when
// there is none.
bool start(uint8_t port, const xe1ap::Capture& capture, uint8_t trPin);

// Ends the capture. True when it holds exactly one report.
bool take(uint8_t port, uint32_t (&words)[xe1ap::kWords]);

// Gives the state machine back.
void stop(uint8_t port);

}  // namespace xe1ap_receiver
