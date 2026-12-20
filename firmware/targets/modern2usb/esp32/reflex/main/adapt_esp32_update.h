#pragma once

#include <stddef.h>
#include <stdint.h>

enum AdaptEsp32UpdateState : uint8_t {
  ADAPT_ESP_UPDATE_EMPTY = 0,
  ADAPT_ESP_UPDATE_RECEIVING,
  ADAPT_ESP_UPDATE_VERIFYING,
  ADAPT_ESP_UPDATE_STAGED,
  ADAPT_ESP_UPDATE_APPLYING,
  ADAPT_ESP_UPDATE_FAILED,
};

enum AdaptEsp32UpdateError : uint8_t {
  ADAPT_ESP_UPDATE_ERROR_NONE = 0,
  ADAPT_ESP_UPDATE_ERROR_BUSY,
  ADAPT_ESP_UPDATE_ERROR_SIZE,
  ADAPT_ESP_UPDATE_ERROR_STORAGE,
  ADAPT_ESP_UPDATE_ERROR_IMAGE,
  ADAPT_ESP_UPDATE_ERROR_PRODUCT,
  ADAPT_ESP_UPDATE_ERROR_SIGNATURE,
  ADAPT_ESP_UPDATE_ERROR_APPLY,
};

struct AdaptEsp32UpdateStatus {
  AdaptEsp32UpdateState state;
  uint32_t package_size;
  uint32_t image_size;
  uint32_t bytes_received;
  uint8_t image_sha256[32];
  uint8_t error;
  bool rollback_supported;
  bool rollback_pending;
  char running_partition[12];
  char target_partition[12];
  char running_version[32];
  char target_version[32];
  char detail[80];
  // An automatic rollback was recorded and not yet acknowledged on the
  // adapter. It survives reboots (NVS) until the OLED notice is cleared.
  bool rollback_notice;
  char rolled_back_version[32];
};

bool adaptEsp32UpdateInit();
bool adaptEsp32UpdateBeginUpload(size_t contentLength);
bool adaptEsp32UpdateWriteUpload(const uint8_t* data, size_t length);
bool adaptEsp32UpdateFinishUpload();
void adaptEsp32UpdateAbortUpload(const char* detail);
bool adaptEsp32UpdateApply();
bool adaptEsp32UpdateClear();
bool adaptEsp32UpdateMaintenanceActive();
AdaptEsp32UpdateStatus adaptEsp32UpdateStatus();
const char* adaptEsp32UpdateStateName(AdaptEsp32UpdateState state);
void adaptEsp32UpdateService(bool spiReady, bool bluetoothReady);
// Clears the durable rollback notice. Call from a task that may write NVS,
// never from the SPI slave task.
bool adaptEsp32UpdateAcknowledgeRollbackNotice();
// ESP32_SPI_WIRE_EXT_* bits for the SPI trailer. Lock-free; safe from the
// SPI tasks.
uint8_t adaptEsp32UpdateWireStatus();
