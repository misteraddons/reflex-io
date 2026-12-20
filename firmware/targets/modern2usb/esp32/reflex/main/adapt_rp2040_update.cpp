#include "adapt_rp2040_update.h"

#include <atomic>
#include <errno.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "esp_random.h"
#include "esp_rom_md5.h"
#include "esp_spiffs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "adapt_checksum.h"
#include "../../../../../core/modern2usb_update_policy.h"

namespace {

constexpr const char* kPartPath = "/fs/rp2040-update.part";
constexpr const char* kImagePath = "/fs/rp2040-update.bin";
constexpr size_t kScanChunkSize = 4096;
constexpr size_t kServeReadBufferSize = 16u * 1024u;
constexpr size_t kSpiffsReserveBytes = 16u * 1024u;
constexpr uint32_t kAckLifetimeMs = 1500;
constexpr uint32_t kTransferIdleTimeoutMs = 8000;
constexpr uint32_t kPreparationIdleTimeoutMs = 60000;
constexpr uint32_t kStagedPortalGraceMs = 15000;
constexpr uint32_t kStatusLockTimeoutMs = 50;
// With signatures off (modern2usb_update_policy.h) a staged package is the
// plain RP2040 updater BIN: no signature trailer to check or skip.
constexpr bool kRequireSignature = reflex_update_policy::kRequireSignature;
constexpr uint32_t kPackageTrailerSize =
    kRequireSignature ? REFLEX_RP2040_UPDATE_SIGNATURE_TRAILER_SIZE : 0;

SemaphoreHandle_t stateMutex = nullptr;
FILE* uploadFile = nullptr;
FILE* serveFile = nullptr;
uint8_t serveReadBuffer[kServeReadBufferSize] = {};
uint32_t serveFileOffset = 0;
AdaptRp2040UpdateStatus current{};
ReflexRp2040FirmwareManifest stagedManifest{};
Esp32SpiRpUpdateResponse cachedResponse{};
uint32_t responseExpiresAtMs = 0;
uint32_t lastRequestAtMs = 0;
uint32_t stagedAtMs = 0;
std::atomic<bool> updaterAvailable{false};
bool stagedImageVerified = false;
// The SWD recovery writer is reading the staged image; nothing may replace,
// serve or remove it until the image is returned.
bool stagedLent = false;

void lockState() {
  if (stateMutex != nullptr) {
    xSemaphoreTake(stateMutex, portMAX_DELAY);
  }
}

void unlockState() {
  if (stateMutex != nullptr) {
    xSemaphoreGive(stateMutex);
  }
}

uint32_t nowMs() {
  return xTaskGetTickCount() * portTICK_PERIOD_MS;
}

uint16_t crc16CcittFalse(const uint8_t* data, size_t length) {
  return adapt_checksum::crc16CcittFalse(data, length);
}

bool requestValid(const Esp32SpiRpUpdateRequest& request) {
  if (request.magic != ESP32_SPI_RP_UPDATE_REQUEST_MAGIC ||
      request.version != ESP32_SPI_BRIDGE_VERSION) {
    return false;
  }
  return crc16CcittFalse(
             reinterpret_cast<const uint8_t*>(&request),
             sizeof(request) - sizeof(request.crc16)) == request.crc16;
}

void closeUploadFile() {
  if (uploadFile != nullptr) {
    fclose(uploadFile);
    uploadFile = nullptr;
  }
}

void closeServeFile() {
  if (serveFile != nullptr) {
    fclose(serveFile);
    serveFile = nullptr;
  }
  serveFileOffset = 0;
}

bool removeIfPresent(const char* path) {
  if (remove(path) == 0) return true;
  return errno == ENOENT;
}

void setDetail(const char* detail) {
  current.detail[0] = '\0';
  if (detail != nullptr) {
    strncpy(current.detail, detail, sizeof(current.detail) - 1);
  }
}

const char* rp2040FailureDetail(uint8_t error) {
  switch (error) {
    case ESP32_SPI_RP_UPDATE_ERROR_BAD_REQUEST:
      return "RP2040 rejected an invalid update request";
    case ESP32_SPI_RP_UPDATE_ERROR_NO_IMAGE:
      return "RP2040 could not find the staged image";
    case ESP32_SPI_RP_UPDATE_ERROR_READ:
      return "RP2040 could not read the staged image";
    case ESP32_SPI_RP_UPDATE_ERROR_SIZE:
      return "RP2040 rejected the firmware size";
    case ESP32_SPI_RP_UPDATE_ERROR_PRODUCT:
      return "RP2040 rejected the product or flash layout";
    case ESP32_SPI_RP_UPDATE_ERROR_CHECKSUM:
      return "RP2040 rejected the transfer checksum";
    case ESP32_SPI_RP_UPDATE_ERROR_STAGE3_MISMATCH:
      return "RP2040 stage-3 updater does not match";
    case ESP32_SPI_RP_UPDATE_ERROR_STORAGE:
      return "RP2040 could not stage the update";
    case ESP32_SPI_RP_UPDATE_ERROR_TIMEOUT:
      return "RP2040 timed out waiting for SPI update data";
    case ESP32_SPI_RP_UPDATE_ERROR_SIGNATURE:
      return "RP2040 rejected the firmware signature";
    case ESP32_SPI_RP_UPDATE_ERROR_BRIDGE_DOWN:
      return "RP2040 needs a working ESP32 link to install";
    case ESP32_SPI_RP_UPDATE_ERROR_PEER_TRIAL:
      return "wait for the ESP32 health check, then retry";
    case ESP32_SPI_RP_UPDATE_ERROR_VERSION_FLOOR:
      return "RP2040 firmware is older than this unit accepts";
    case ESP32_SPI_RP_UPDATE_ERROR_NONE:
    default:
      return "RP2040 rejected the update";
  }
}

void setFailure(uint8_t error, const char* detail) {
  closeUploadFile();
  closeServeFile();
  current.state = ADAPT_RP_UPDATE_FAILED;
  current.error = error;
  setDetail(detail);
}

bool maintenanceActiveForState(AdaptRp2040UpdateState state) {
  return stagedLent || state == ADAPT_RP_UPDATE_RECEIVING ||
         state == ADAPT_RP_UPDATE_VERIFYING ||
         state == ADAPT_RP_UPDATE_ARMED ||
         state == ADAPT_RP_UPDATE_SERVING;
}

bool portalProtectedForState(
    AdaptRp2040UpdateState state, uint32_t now) {
  return maintenanceActiveForState(state) ||
         (state == ADAPT_RP_UPDATE_STAGED &&
          static_cast<uint32_t>(now - stagedAtMs) <
              kStagedPortalGraceMs);
}

void expireTransferLocked(uint32_t now) {
  const uint32_t idleTimeoutMs =
      current.state == ADAPT_RP_UPDATE_ARMED
          ? kPreparationIdleTimeoutMs
          : kTransferIdleTimeoutMs;
  if ((current.state != ADAPT_RP_UPDATE_ARMED &&
       current.state != ADAPT_RP_UPDATE_SERVING) ||
      static_cast<uint32_t>(now - lastRequestAtMs) <
          idleTimeoutMs) {
    return;
  }
  closeServeFile();
  current.state = ADAPT_RP_UPDATE_STAGED;
  current.session_id = 0;
  current.bytes_served = 0;
  current.error = ESP32_SPI_RP_UPDATE_ERROR_TIMEOUT;
  cachedResponse = {};
  responseExpiresAtMs = 0;
  stagedAtMs = now;
  setDetail("RP2040 transfer timed out; ready to retry");
}

void fillCommonResponse(Esp32SpiRpUpdateResponse& response) {
  response.magic = ESP32_SPI_RP_UPDATE_RESPONSE_MAGIC;
  response.version = ESP32_SPI_BRIDGE_VERSION;
  response.session_id = current.session_id;
  response.flags =
      ESP32_SPI_RP_UPDATE_FLAG_MANIFEST_VALID |
      ESP32_SPI_RP_UPDATE_FLAG_CHECKSUM_READY |
      ESP32_SPI_RP_UPDATE_FLAG_STAGE3_MATCH_REQUIRED |
      (kRequireSignature ? ESP32_SPI_RP_UPDATE_FLAG_SIGNATURE_PRESENT : 0);
  response.total_size = current.image_size;
  memcpy(response.md5, current.md5, sizeof(response.md5));
  response.product = stagedManifest.product;
  response.mcu = stagedManifest.mcu;
  response.boot_layout = stagedManifest.boot_layout;
  response.version_major = stagedManifest.version_major;
  response.version_minor = stagedManifest.version_minor;
  response.version_patch = stagedManifest.version_patch;
  response.error = current.error;
}

void finalizeResponse(Esp32SpiRpUpdateResponse& response) {
  response.crc16 = crc16CcittFalse(
      reinterpret_cast<const uint8_t*>(&response),
      sizeof(response) - sizeof(response.crc16));
}

void buildReadyResponse() {
  cachedResponse = {};
  fillCommonResponse(cachedResponse);
  cachedResponse.status = ESP32_SPI_RP_UPDATE_STATUS_READY;
  finalizeResponse(cachedResponse);
  responseExpiresAtMs = 0;
}

void buildFailureResponse(uint8_t sequence, uint8_t error) {
  cachedResponse = {};
  fillCommonResponse(cachedResponse);
  cachedResponse.sequence = sequence;
  cachedResponse.status = ESP32_SPI_RP_UPDATE_STATUS_FAILED;
  cachedResponse.error = error;
  finalizeResponse(cachedResponse);
  responseExpiresAtMs = nowMs() + kAckLifetimeMs;
}

bool manifestMatches(const ReflexRp2040FirmwareManifest& manifest) {
  return manifest.magic == REFLEX_RP2040_FIRMWARE_MANIFEST_MAGIC &&
         manifest.product_magic == REFLEX_RP2040_FIRMWARE_PRODUCT_MAGIC &&
         manifest.schema == REFLEX_RP2040_FIRMWARE_MANIFEST_SCHEMA &&
         manifest.product == REFLEX_RP2040_FIRMWARE_PRODUCT_MODERN2USB &&
         manifest.mcu == REFLEX_RP2040_FIRMWARE_MCU_RP2040 &&
         manifest.boot_layout ==
             REFLEX_RP2040_FIRMWARE_BOOT_LAYOUT_STAGE3_V2 &&
         manifest.filesystem_size ==
             REFLEX_RP2040_UPDATE_FILESYSTEM_SIZE &&
         manifest.maximum_image_size ==
             REFLEX_RP2040_UPDATE_MAX_IMAGE_SIZE;
}

bool verifyFile(const char* path) {
  stagedImageVerified = false;
  FILE* file = fopen(path, "rb");
  if (file == nullptr) {
    setFailure(ESP32_SPI_RP_UPDATE_ERROR_READ,
               "staged image could not be opened");
    return false;
  }

  if (fseek(file, 0, SEEK_END) != 0) {
    fclose(file);
    setFailure(ESP32_SPI_RP_UPDATE_ERROR_READ,
               "staged package size could not be read");
    return false;
  }
  const long packageSize = ftell(file);
  if (packageSize <= 0 ||
      static_cast<uint32_t>(packageSize) != current.image_size ||
      current.image_size <=
          REFLEX_RP2040_FIRMWARE_STAGE3_SIZE + kPackageTrailerSize ||
      current.image_size > REFLEX_RP2040_UPDATE_MAX_PACKAGE_SIZE) {
    fclose(file);
    setFailure(ESP32_SPI_RP_UPDATE_ERROR_SIZE,
               "package size is invalid");
    return false;
  }
  if (kRequireSignature) {
    uint32_t signatureLength = 0;
    if (fseek(file,
              packageSize -
                  static_cast<long>(
                      REFLEX_RP2040_UPDATE_SIGNATURE_LENGTH_SIZE),
              SEEK_SET) != 0 ||
        fread(&signatureLength, 1, sizeof(signatureLength), file) !=
            sizeof(signatureLength) ||
        signatureLength != REFLEX_RP2040_UPDATE_SIGNATURE_SIZE) {
      fclose(file);
      setFailure(ESP32_SPI_RP_UPDATE_ERROR_SIGNATURE,
                 "signed firmware package required");
      return false;
    }
  }
  const size_t payloadSize = current.image_size - kPackageTrailerSize;
  if (payloadSize > REFLEX_RP2040_UPDATE_MAX_IMAGE_SIZE ||
      fseek(file, 0, SEEK_SET) != 0) {
    fclose(file);
    setFailure(ESP32_SPI_RP_UPDATE_ERROR_SIZE,
               "firmware payload is invalid");
    return false;
  }

  uint8_t* buffer = static_cast<uint8_t*>(
      malloc(kScanChunkSize + sizeof(ReflexRp2040FirmwareManifest) - 1));
  if (buffer == nullptr) {
    fclose(file);
    setFailure(ESP32_SPI_RP_UPDATE_ERROR_STORAGE,
               "not enough memory to verify image");
    return false;
  }

  md5_context_t md5{};
  esp_rom_md5_init(&md5);
  size_t carry = 0;
  size_t total = 0;
  size_t payloadRead = 0;
  uint8_t manifestCount = 0;
  ReflexRp2040FirmwareManifest found{};
  while (payloadRead < payloadSize) {
    const size_t remaining = payloadSize - payloadRead;
    const size_t requested =
        remaining < kScanChunkSize ? remaining : kScanChunkSize;
    const size_t read =
        fread(buffer + carry, 1, requested, file);
    if (read != requested) break;
    esp_rom_md5_update(&md5, buffer + carry, read);
    total += read;
    payloadRead += read;
    const size_t available = carry + read;
    for (size_t offset = 0;
         offset + sizeof(ReflexRp2040FirmwareManifest) <= available;
         ++offset) {
      ReflexRp2040FirmwareManifest candidate{};
      memcpy(&candidate, buffer + offset, sizeof(candidate));
      if (manifestMatches(candidate)) {
        found = candidate;
        manifestCount++;
      }
    }
    carry = available < sizeof(ReflexRp2040FirmwareManifest) - 1
        ? available
        : sizeof(ReflexRp2040FirmwareManifest) - 1;
    memmove(buffer, buffer + available - carry, carry);
    // Production BlueRetro is unicore. Yield between bounded SPIFFS reads so
    // Wi-Fi, Bluetooth, and IDLE0 continue to run while a 500+ KiB package is
    // verified instead of tripping the task watchdog near full storage.
    vTaskDelay(1);
  }
  while (total < current.image_size) {
    const size_t remaining = current.image_size - total;
    const size_t requested =
        remaining < kScanChunkSize ? remaining : kScanChunkSize;
    const size_t read = fread(buffer, 1, requested, file);
    if (read != requested) break;
    esp_rom_md5_update(&md5, buffer, read);
    total += read;
  }
  const bool readFailed = ferror(file) != 0;
  fclose(file);
  free(buffer);

  uint8_t digest[16] = {};
  esp_rom_md5_final(digest, &md5);
  if (readFailed || total != current.image_size) {
    setFailure(ESP32_SPI_RP_UPDATE_ERROR_READ,
               "staged image readback failed");
    return false;
  }
  if (manifestCount != 1) {
    setFailure(ESP32_SPI_RP_UPDATE_ERROR_PRODUCT,
               manifestCount == 0
                   ? "MODERN2USB firmware marker not found"
                   : "multiple firmware markers found");
    return false;
  }
  if (!reflex_update_policy::atLeastFloor(
          found.version_major, found.version_minor, found.version_patch)) {
    setFailure(ESP32_SPI_RP_UPDATE_ERROR_VERSION_FLOOR,
               rp2040FailureDetail(ESP32_SPI_RP_UPDATE_ERROR_VERSION_FLOOR));
    return false;
  }
  stagedManifest = found;
  stagedImageVerified = true;
  memcpy(current.md5, digest, sizeof(current.md5));
  current.version_major = found.version_major;
  current.version_minor = found.version_minor;
  current.version_patch = found.version_patch;
  return true;
}

bool hasUploadCapacity(size_t length) {
  size_t total = 0;
  size_t used = 0;
  if (esp_spiffs_info(nullptr, &total, &used) != ESP_OK) {
    return false;
  }
  // SPIFFS_info already reports the allocatable data-page capacity after its
  // lookup pages, two spare blocks, and emergency page are excluded. Applying
  // the public 75%-of-partition rule to that value again double-reserved the
  // filesystem and rejected valid current MODERN2USB packages. Keep an explicit
  // GC/emergency reserve, and use subtraction so corrupted accounting cannot
  // wrap this check.
  if (used > total || kSpiffsReserveBytes > total - used) {
    return false;
  }
  const size_t available = total - used - kSpiffsReserveBytes;
  return length <= available;
}

bool fileSize(const char* path, uint32_t& size, bool& exists) {
  size = 0;
  exists = false;
  errno = 0;
  FILE* file = fopen(path, "rb");
  if (file == nullptr) {
    return errno == ENOENT;
  }
  exists = true;
  const bool seekOk = fseek(file, 0, SEEK_END) == 0;
  const long measured = seekOk ? ftell(file) : -1;
  const bool ok =
      measured >= 0 &&
      static_cast<unsigned long>(measured) <= UINT32_MAX;
  if (ok) {
    size = static_cast<uint32_t>(measured);
  }
  fclose(file);
  return ok;
}

void resetRecoveredState() {
  current = {};
  stagedManifest = {};
  cachedResponse = {};
  responseExpiresAtMs = 0;
  lastRequestAtMs = 0;
  stagedAtMs = 0;
  stagedImageVerified = false;
}

bool verifyRecoveredFile(
    const char* path, uint32_t size, const char* detail) {
  resetRecoveredState();
  current.image_size = size;
  current.bytes_received = size;
  current.state = ADAPT_RP_UPDATE_VERIFYING;
  if (!verifyFile(path)) {
    return false;
  }
  current.state = ADAPT_RP_UPDATE_STAGED;
  current.error = ESP32_SPI_RP_UPDATE_ERROR_NONE;
  stagedAtMs = nowMs();
  setDetail(detail);
  return true;
}

}  // namespace

bool adaptRp2040UpdateInit() {
  if (stateMutex == nullptr) {
    stateMutex = xSemaphoreCreateMutex();
  }
  lockState();
  closeUploadFile();
  closeServeFile();
  resetRecoveredState();
  size_t spiffsTotal = 0;
  size_t spiffsUsed = 0;
  updaterAvailable =
      esp_spiffs_info(nullptr, &spiffsTotal, &spiffsUsed) == ESP_OK &&
      spiffsTotal != 0;
  if (!updaterAvailable) {
    current.state = ADAPT_RP_UPDATE_FAILED;
    current.error = ESP32_SPI_RP_UPDATE_ERROR_STORAGE;
    setDetail("SPIFFS is unavailable");
    unlockState();
    return false;
  }

  uint32_t imageSize = 0;
  bool imageExists = false;
  if (!fileSize(kImagePath, imageSize, imageExists)) {
    setFailure(ESP32_SPI_RP_UPDATE_ERROR_STORAGE,
               "staged image size could not be read");
    updaterAvailable = false;
    unlockState();
    return false;
  }
  if (imageExists) {
    if (verifyRecoveredFile(
            kImagePath, imageSize, "staged image recovered")) {
      if (!removeIfPresent(kPartPath)) {
        setFailure(ESP32_SPI_RP_UPDATE_ERROR_STORAGE,
                   "obsolete partial image could not be removed");
        updaterAvailable = false;
        unlockState();
        return false;
      }
      unlockState();
      return true;
    }
    if (!removeIfPresent(kImagePath)) {
      setFailure(ESP32_SPI_RP_UPDATE_ERROR_STORAGE,
                 "invalid staged image could not be removed");
      updaterAvailable = false;
      unlockState();
      return false;
    }
    resetRecoveredState();
  }

  uint32_t partSize = 0;
  bool partExists = false;
  if (!fileSize(kPartPath, partSize, partExists)) {
    setFailure(ESP32_SPI_RP_UPDATE_ERROR_STORAGE,
               "partial image size could not be read");
    updaterAvailable = false;
    unlockState();
    return false;
  }
  if (partExists) {
    if (verifyRecoveredFile(
            kPartPath, partSize,
            "verified interrupted upload recovered")) {
      if (rename(kPartPath, kImagePath) != 0) {
        setFailure(ESP32_SPI_RP_UPDATE_ERROR_STORAGE,
                   "verified partial image commit still pending");
        updaterAvailable = false;
        unlockState();
        return false;
      }
      setDetail("verified interrupted upload recovered");
    } else if (!removeIfPresent(kPartPath)) {
      setFailure(ESP32_SPI_RP_UPDATE_ERROR_STORAGE,
                 "invalid partial image could not be removed");
      updaterAvailable = false;
      unlockState();
      return false;
    } else {
      resetRecoveredState();
    }
  }
  unlockState();
  return true;
}

bool adaptRp2040UpdateAvailable() {
  if (stateMutex == nullptr) return false;
  if (xSemaphoreTake(stateMutex, 0) != pdTRUE) {
    return updaterAvailable;
  }
  const bool available = updaterAvailable;
  xSemaphoreGive(stateMutex);
  return available;
}

bool adaptRp2040UpdateBeginUpload(size_t contentLength) {
  lockState();
  if (!updaterAvailable) {
    unlockState();
    return false;
  }
  const bool busy = stagedLent ||
                    current.state == ADAPT_RP_UPDATE_RECEIVING ||
                    current.state == ADAPT_RP_UPDATE_VERIFYING ||
                    current.state == ADAPT_RP_UPDATE_ARMED ||
                    current.state == ADAPT_RP_UPDATE_SERVING;
  // Never discard a verified staged image as a side effect of PUT. A caller
  // must explicitly DELETE it before replacing it, so a failed or interrupted
  // upload cannot silently destroy the only retryable copy.
  if (busy || stagedImageVerified ||
      contentLength <=
          REFLEX_RP2040_FIRMWARE_STAGE3_SIZE + kPackageTrailerSize ||
      contentLength > REFLEX_RP2040_UPDATE_MAX_PACKAGE_SIZE) {
    unlockState();
    return false;
  }

  closeUploadFile();
  closeServeFile();
  if (!removeIfPresent(kPartPath) ||
      !removeIfPresent(kImagePath)) {
    setFailure(ESP32_SPI_RP_UPDATE_ERROR_STORAGE,
               "old staging files could not be removed");
    unlockState();
    return false;
  }
  current = {};
  stagedManifest = {};
  cachedResponse = {};
  stagedImageVerified = false;
  stagedAtMs = 0;
  if (!hasUploadCapacity(contentLength)) {
    setFailure(ESP32_SPI_RP_UPDATE_ERROR_STORAGE,
               "not enough reliable SPIFFS space");
    unlockState();
    return false;
  }
  uploadFile = fopen(kPartPath, "wb");
  if (uploadFile == nullptr) {
    setFailure(ESP32_SPI_RP_UPDATE_ERROR_STORAGE,
               "could not create staging file");
    unlockState();
    return false;
  }
  current.state = ADAPT_RP_UPDATE_RECEIVING;
  current.image_size = static_cast<uint32_t>(contentLength);
  setDetail("receiving image");
  unlockState();
  return true;
}

bool adaptRp2040UpdateWriteUpload(
    const uint8_t* data, size_t length) {
  if (data == nullptr || length == 0) return false;
  lockState();
  const bool ok =
      current.state == ADAPT_RP_UPDATE_RECEIVING &&
      uploadFile != nullptr &&
      current.bytes_received + length <= current.image_size &&
      fwrite(data, 1, length, uploadFile) == length;
  if (ok) {
    current.bytes_received += static_cast<uint32_t>(length);
  } else {
    setFailure(ESP32_SPI_RP_UPDATE_ERROR_STORAGE,
               "staging write failed");
  }
  unlockState();
  return ok;
}

bool adaptRp2040UpdateFinishUpload() {
  lockState();
  if (current.state != ADAPT_RP_UPDATE_RECEIVING ||
      uploadFile == nullptr ||
      current.bytes_received != current.image_size) {
    setFailure(ESP32_SPI_RP_UPDATE_ERROR_SIZE,
               "uploaded image was truncated");
    if (!removeIfPresent(kPartPath)) {
      setFailure(ESP32_SPI_RP_UPDATE_ERROR_STORAGE,
                 "truncated upload could not be removed");
    }
    unlockState();
    return false;
  }
  if (fflush(uploadFile) != 0 ||
      fsync(fileno(uploadFile)) != 0) {
    setFailure(ESP32_SPI_RP_UPDATE_ERROR_STORAGE,
               "staging flush failed");
    if (!removeIfPresent(kPartPath)) {
      setDetail("failed upload could not be removed");
    }
    unlockState();
    return false;
  }
  closeUploadFile();
  current.state = ADAPT_RP_UPDATE_VERIFYING;
  setDetail("verifying image");
  if (!verifyFile(kPartPath)) {
    if (!removeIfPresent(kPartPath)) {
      setFailure(ESP32_SPI_RP_UPDATE_ERROR_STORAGE,
                 "rejected package could not be removed");
    }
    unlockState();
    return false;
  }
  if (rename(kPartPath, kImagePath) != 0) {
    setFailure(ESP32_SPI_RP_UPDATE_ERROR_STORAGE,
               "verified package commit interrupted; reboot to recover");
    unlockState();
    return false;
  }
  current.state = ADAPT_RP_UPDATE_STAGED;
  current.error = ESP32_SPI_RP_UPDATE_ERROR_NONE;
  stagedAtMs = nowMs();
  setDetail("ready to install");
  unlockState();
  return true;
}

void adaptRp2040UpdateAbortUpload(const char* detail) {
  lockState();
  closeUploadFile();
  if (!removeIfPresent(kPartPath)) {
    setFailure(ESP32_SPI_RP_UPDATE_ERROR_STORAGE,
               "aborted upload could not be removed");
  } else {
    setFailure(ESP32_SPI_RP_UPDATE_ERROR_READ,
               detail != nullptr ? detail : "upload aborted");
  }
  unlockState();
}

bool adaptRp2040UpdateArm() {
  lockState();
  if (!updaterAvailable || !stagedImageVerified || stagedLent ||
      (current.state != ADAPT_RP_UPDATE_STAGED &&
       current.state != ADAPT_RP_UPDATE_FAILED)) {
    unlockState();
    return false;
  }
  // Re-read the committed file on every arm. This prevents stale manifest/MD5
  // metadata from authorizing a missing, replaced, or partially-written BIN.
  current.state = ADAPT_RP_UPDATE_VERIFYING;
  setDetail("rechecking staged image");
  if (!verifyFile(kImagePath)) {
    unlockState();
    return false;
  }
  serveFile = fopen(kImagePath, "rb");
  if (serveFile == nullptr) {
    setFailure(ESP32_SPI_RP_UPDATE_ERROR_READ,
               "staged image is unavailable");
    unlockState();
    return false;
  }
  // RP2040 update requests are strictly sequential. Buffer the underlying
  // SPIFFS file and keep its cursor moving forward instead of seeking through
  // a 500+ KiB file for every 91-byte SPI response. Per-chunk fseek() made the
  // first few responses take longer than the RP2040's five-second watchdog.
  if (setvbuf(
          serveFile, reinterpret_cast<char*>(serveReadBuffer),
          _IOFBF, sizeof(serveReadBuffer)) != 0) {
    setFailure(ESP32_SPI_RP_UPDATE_ERROR_STORAGE,
               "staged image buffer could not be allocated");
    unlockState();
    return false;
  }
  serveFileOffset = 0;
  current.session_id = static_cast<uint16_t>(esp_random());
  if (current.session_id == 0) current.session_id = 1;
  current.bytes_served = 0;
  current.error = ESP32_SPI_RP_UPDATE_ERROR_NONE;
  current.state = ADAPT_RP_UPDATE_ARMED;
  lastRequestAtMs = nowMs();
  setDetail("waiting for RP2040");
  buildReadyResponse();
  unlockState();
  return true;
}

bool adaptRp2040UpdateClear() {
  lockState();
  if (maintenanceActiveForState(current.state)) {
    unlockState();
    return false;
  }
  closeUploadFile();
  closeServeFile();
  if (!removeIfPresent(kPartPath) ||
      !removeIfPresent(kImagePath)) {
    setFailure(ESP32_SPI_RP_UPDATE_ERROR_STORAGE,
               "staged image could not be cleared");
    unlockState();
    return false;
  }
  current = {};
  stagedManifest = {};
  cachedResponse = {};
  responseExpiresAtMs = 0;
  lastRequestAtMs = 0;
  stagedAtMs = 0;
  stagedImageVerified = false;
  unlockState();
  return true;
}

bool adaptRp2040UpdateMaintenanceActive() {
  if (stateMutex == nullptr) return false;
  if (xSemaphoreTake(
          stateMutex, pdMS_TO_TICKS(kStatusLockTimeoutMs)) != pdTRUE) {
    return true;
  }
  const bool active = maintenanceActiveForState(current.state);
  xSemaphoreGive(stateMutex);
  return active;
}

bool adaptRp2040UpdatePortalProtected() {
  if (stateMutex == nullptr) return false;
  if (xSemaphoreTake(
          stateMutex, pdMS_TO_TICKS(kStatusLockTimeoutMs)) != pdTRUE) {
    return true;
  }
  expireTransferLocked(nowMs());
  const bool active =
      portalProtectedForState(current.state, nowMs());
  xSemaphoreGive(stateMutex);
  return active;
}

AdaptRp2040UpdateStatus adaptRp2040UpdateStatus() {
  lockState();
  const AdaptRp2040UpdateStatus snapshot = current;
  unlockState();
  return snapshot;
}

bool adaptRp2040UpdateLendStaged(const char** path, uint32_t* packageSize) {
  lockState();
  if (!updaterAvailable || stagedLent || !stagedImageVerified ||
      (current.state != ADAPT_RP_UPDATE_STAGED &&
       current.state != ADAPT_RP_UPDATE_FAILED)) {
    unlockState();
    return false;
  }
  // Recheck the committed file, as arming does, before anyone reads it.
  if (!verifyFile(kImagePath)) {
    unlockState();
    return false;
  }
  stagedLent = true;
  *path = kImagePath;
  *packageSize = current.image_size;
  setDetail("staged image lent to the SWD writer");
  unlockState();
  return true;
}

void adaptRp2040UpdateReturnStaged() {
  lockState();
  stagedLent = false;
  stagedAtMs = nowMs();
  setDetail("staged image returned by the SWD writer");
  unlockState();
}

const char* adaptRp2040UpdateStateName(
    AdaptRp2040UpdateState state) {
  switch (state) {
    case ADAPT_RP_UPDATE_RECEIVING: return "receiving";
    case ADAPT_RP_UPDATE_VERIFYING: return "verifying";
    case ADAPT_RP_UPDATE_STAGED: return "staged";
    case ADAPT_RP_UPDATE_ARMED: return "armed";
    case ADAPT_RP_UPDATE_SERVING: return "serving";
    case ADAPT_RP_UPDATE_COMPLETE: return "complete";
    case ADAPT_RP_UPDATE_FAILED: return "failed";
    case ADAPT_RP_UPDATE_EMPTY:
    default: return "empty";
  }
}

void adaptRp2040UpdateHandleSpiRequest(
    const Esp32SpiRpUpdateRequest& request) {
  if (!requestValid(request)) return;
  lockState();
  expireTransferLocked(nowMs());
  if (request.session_id != current.session_id ||
      current.session_id == 0) {
    unlockState();
    return;
  }

  if (request.operation == ESP32_SPI_RP_UPDATE_OP_READ) {
    if (cachedResponse.status == ESP32_SPI_RP_UPDATE_STATUS_DATA &&
        cachedResponse.sequence == request.sequence &&
        cachedResponse.offset == request.offset &&
        cachedResponse.data_length == request.length) {
      lastRequestAtMs = nowMs();
      unlockState();
      return;
    }
    if ((current.state != ADAPT_RP_UPDATE_ARMED &&
         current.state != ADAPT_RP_UPDATE_SERVING) ||
        request.length == 0 ||
        request.length > ESP32_SPI_RP_UPDATE_DATA_SIZE ||
        request.offset > current.image_size ||
        request.length > current.image_size - request.offset ||
        request.offset != current.bytes_served ||
        serveFile == nullptr) {
      setFailure(ESP32_SPI_RP_UPDATE_ERROR_BAD_REQUEST,
                 "invalid RP2040 read request");
      buildFailureResponse(
          request.sequence, ESP32_SPI_RP_UPDATE_ERROR_BAD_REQUEST);
      unlockState();
      return;
    }

    cachedResponse = {};
    fillCommonResponse(cachedResponse);
    cachedResponse.sequence = request.sequence;
    cachedResponse.status = ESP32_SPI_RP_UPDATE_STATUS_DATA;
    cachedResponse.offset = request.offset;
    if (request.offset != serveFileOffset ||
        fread(cachedResponse.data, 1, request.length, serveFile) !=
            request.length) {
      setFailure(ESP32_SPI_RP_UPDATE_ERROR_READ,
                 "staged image read failed");
      buildFailureResponse(
          request.sequence, ESP32_SPI_RP_UPDATE_ERROR_READ);
      unlockState();
      return;
    }
    serveFileOffset += request.length;
    cachedResponse.data_length = request.length;
    current.bytes_served = request.offset + request.length;
    lastRequestAtMs = nowMs();
    current.state = ADAPT_RP_UPDATE_SERVING;
    setDetail("streaming to RP2040");
    finalizeResponse(cachedResponse);
  } else if (request.operation ==
             ESP32_SPI_RP_UPDATE_OP_COMPLETE) {
    // The RP2040 repeats its request until the COMPLETE response is visible in
    // a later bridge packet. Packet rebuilding is asynchronous, so accept an
    // identical replay without turning a successful transfer into a failure.
    if (current.state == ADAPT_RP_UPDATE_COMPLETE &&
        cachedResponse.status == ESP32_SPI_RP_UPDATE_STATUS_COMPLETE &&
        cachedResponse.sequence == request.sequence &&
        request.length == 0 &&
        request.offset == current.image_size) {
      responseExpiresAtMs = nowMs() + kAckLifetimeMs;
      lastRequestAtMs = nowMs();
      unlockState();
      return;
    }
    if (current.state != ADAPT_RP_UPDATE_SERVING ||
        request.length != 0 ||
        request.offset != current.image_size ||
        current.bytes_served != current.image_size) {
      setFailure(ESP32_SPI_RP_UPDATE_ERROR_BAD_REQUEST,
                 "incomplete RP2040 transfer");
      buildFailureResponse(
          request.sequence, ESP32_SPI_RP_UPDATE_ERROR_BAD_REQUEST);
      unlockState();
      return;
    }
    closeServeFile();
    if (!removeIfPresent(kImagePath)) {
      setFailure(ESP32_SPI_RP_UPDATE_ERROR_STORAGE,
                 "served image could not be removed");
      buildFailureResponse(
          request.sequence, ESP32_SPI_RP_UPDATE_ERROR_STORAGE);
      unlockState();
      return;
    }
    stagedImageVerified = false;
    current.state = ADAPT_RP_UPDATE_COMPLETE;
    current.completed_at_ms = nowMs();
    current.bytes_served = current.image_size;
    current.error = ESP32_SPI_RP_UPDATE_ERROR_NONE;
    setDetail("RP2040 image staged");
    cachedResponse = {};
    fillCommonResponse(cachedResponse);
    cachedResponse.sequence = request.sequence;
    cachedResponse.status = ESP32_SPI_RP_UPDATE_STATUS_COMPLETE;
    finalizeResponse(cachedResponse);
    responseExpiresAtMs = nowMs() + kAckLifetimeMs;
    lastRequestAtMs = nowMs();
  } else if (request.operation == ESP32_SPI_RP_UPDATE_OP_FAILED ||
             request.operation == ESP32_SPI_RP_UPDATE_OP_CANCEL) {
    closeServeFile();
    current.state = ADAPT_RP_UPDATE_FAILED;
    current.error = request.value;
    setDetail(
        request.operation == ESP32_SPI_RP_UPDATE_OP_CANCEL
            ? "RP2040 canceled update"
            : rp2040FailureDetail(request.value));
    buildFailureResponse(request.sequence, current.error);
  }
  unlockState();
}

bool adaptRp2040UpdateBuildSpiResponse(
    Esp32SpiRpUpdateResponse& response) {
  if (stateMutex == nullptr ||
      xSemaphoreTake(stateMutex, 0) != pdTRUE) {
    return false;
  }
  expireTransferLocked(nowMs());
  const bool active =
      current.state == ADAPT_RP_UPDATE_ARMED ||
      current.state == ADAPT_RP_UPDATE_SERVING ||
      ((current.state == ADAPT_RP_UPDATE_COMPLETE ||
        current.state == ADAPT_RP_UPDATE_FAILED) &&
       responseExpiresAtMs != 0 &&
       static_cast<int32_t>(responseExpiresAtMs - nowMs()) > 0);
  if (active) {
    response = cachedResponse;
  }
  xSemaphoreGive(stateMutex);
  return active;
}
