#pragma once

#include <stddef.h>
#include <stdint.h>

#include "../input/esp32_spi/esp32_spi_protocol.h"

#if defined(ARDUINO)
#include <Print.h>
#else
class Print;
#endif

constexpr size_t RP2040_CDC_UPDATE_MAX_CHUNK = 448;

bool esp32Rp2040UpdatePrepareStorage();
bool esp32Rp2040UpdateHandleResponse(
    const Esp32SpiRpUpdateResponse& response);
bool esp32Rp2040UpdateBuildRequest(
    Esp32SpiRpUpdateRequest& request);
bool esp32Rp2040UpdateBeginDirect(
    uint32_t packageSize, const uint8_t md5[16]);
bool esp32Rp2040UpdateWriteDirect(
    uint32_t offset, const uint8_t* data, size_t length);
bool esp32Rp2040UpdateFinishDirect();
bool esp32Rp2040UpdateAbortDirect();
bool esp32Rp2040UpdateDirectActive();
uint32_t esp32Rp2040UpdateDirectOffset();
uint32_t esp32Rp2040UpdateDirectTotal();
uint8_t esp32Rp2040UpdateLastError();
bool esp32Rp2040UpdateActive();
void esp32Rp2040UpdateTask();
void esp32Rp2040UpdateWriteStatus(Print& out);
