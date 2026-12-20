#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Narrow C-linkage bridge used by the header-only USB device callback. Keep
// this separate from Input_Esp32Spi.h so out_usb.h's C-linkage callback region
// does not pull in the C++ input-module class hierarchy.
bool esp32SpiQueueSonyAssociation(
    uint8_t console, const uint8_t host_address[6],
    const uint8_t link_key[16], bool has_link_key);
bool esp32SpiCopyLocalBdAddress(uint8_t address[6]);

#ifdef __cplusplus
}
#endif
