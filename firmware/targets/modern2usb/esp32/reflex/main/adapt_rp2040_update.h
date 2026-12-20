#pragma once

#include <stddef.h>
#include <stdint.h>

#include "../../../../../input/esp32_spi/esp32_spi_protocol.h"

enum AdaptRp2040UpdateState : uint8_t {
  ADAPT_RP_UPDATE_EMPTY = 0,
  ADAPT_RP_UPDATE_RECEIVING,
  ADAPT_RP_UPDATE_VERIFYING,
  ADAPT_RP_UPDATE_STAGED,
  ADAPT_RP_UPDATE_ARMED,
  ADAPT_RP_UPDATE_SERVING,
  ADAPT_RP_UPDATE_COMPLETE,
  ADAPT_RP_UPDATE_FAILED,
};

struct AdaptRp2040UpdateStatus {
  AdaptRp2040UpdateState state;
  uint16_t session_id;
  uint32_t image_size;
  uint32_t bytes_received;
  uint32_t bytes_served;
  uint8_t version_major;
  uint8_t version_minor;
  uint8_t version_patch;
  uint8_t md5[16];
  uint8_t error;
  char detail[64];
  // Tick time of the COMPLETE handshake; the RP2040 then reboots, copies and
  // trials the image while this state stays COMPLETE.
  uint32_t completed_at_ms;
};

bool adaptRp2040UpdateInit();
bool adaptRp2040UpdateAvailable();
bool adaptRp2040UpdateBeginUpload(size_t contentLength);
bool adaptRp2040UpdateWriteUpload(const uint8_t* data, size_t length);
bool adaptRp2040UpdateFinishUpload();
void adaptRp2040UpdateAbortUpload(const char* detail);
bool adaptRp2040UpdateArm();
bool adaptRp2040UpdateClear();
bool adaptRp2040UpdateMaintenanceActive();
bool adaptRp2040UpdatePortalProtected();
// Lend the verified staged signed package (STAGED or FAILED) to the SWD
// recovery writer. Until it is returned, uploads, arming, serving and
// clearing are refused.
bool adaptRp2040UpdateLendStaged(const char** path, uint32_t* packageSize);
void adaptRp2040UpdateReturnStaged();
AdaptRp2040UpdateStatus adaptRp2040UpdateStatus();
const char* adaptRp2040UpdateStateName(AdaptRp2040UpdateState state);
void adaptRp2040UpdateHandleSpiRequest(
    const Esp32SpiRpUpdateRequest& request);
bool adaptRp2040UpdateBuildSpiResponse(
    Esp32SpiRpUpdateResponse& response);
