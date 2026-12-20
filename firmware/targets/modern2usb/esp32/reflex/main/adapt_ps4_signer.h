#pragma once

#include "../../../../../input/esp32_spi/esp32_spi_protocol.h"

void adaptPs4SignerInit();
bool adaptPs4SignerHandleRequest(const Esp32SpiPs4SignRequest& request);
bool adaptPs4SignerResponseActive();
void adaptPs4SignerCopyResponse(Esp32SpiPs4SignResponse& response);
void adaptPs4SignerHandleNonSignerPacket();
// A heartbeat flagged SIGNER_HOLD: the RP2040 interleaves a bridge
// transaction and keeps the session (bounded to a few seconds).
void adaptPs4SignerHandleHeldPacket();
