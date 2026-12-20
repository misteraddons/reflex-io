#pragma once

#include <stdint.h>

// Common management-report boundary. Products without USB-device output
// reject these requests instead of linking the WebHID implementation.
bool adaptManagementSetReport(uint8_t reportId, const uint8_t* data,
                              uint16_t length);
bool adaptManagementGetReport(uint8_t reportId, uint8_t* data,
                              uint16_t requestedLength,
                              uint16_t* responseLength);
