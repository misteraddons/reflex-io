#include "adapt_esp32_update.h"

#include <algorithm>
#include <atomic>
#include <limits.h>
#include <string.h>

#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mbedtls/md.h"
#include "mbedtls/pk.h"
#include "mbedtls/sha256.h"
#include "nvs.h"

#include "../../../../../core/modern2usb_update_trust.h"
#include "../../../../../core/modern2usb_update_policy.h"
#include "../../../../../input/esp32_spi/esp32_spi_protocol.h"
#include "adapt_ota_rollback_policy.h"

namespace {

constexpr size_t kSignatureSize = 256;
constexpr size_t kSignatureLengthSize = 4;
constexpr size_t kSignatureTrailerSize =
    kSignatureSize + kSignatureLengthSize;
// With signatures off (modern2usb_update_policy.h) a package is the plain app
// BIN: no trailer and no key check; the header, project, version floor and
// ESP-IDF's own image check still apply.
constexpr bool kRequireSignature = reflex_update_policy::kRequireSignature;
constexpr size_t kPackageTrailerSize =
    kRequireSignature ? kSignatureTrailerSize : 0;
constexpr size_t kHeaderCaptureSize =
    0x20 + sizeof(esp_app_desc_t);
constexpr uint8_t kEspImageMagic = 0xE9;
constexpr const char* kExpectedProject = "ReflexMODERN2USB";
constexpr size_t kExpectedOtaPartitionSize = 0x180000;
constexpr uint32_t kRestartDelayMs = 750;
constexpr uint32_t kHealthStableMs = 5000;
constexpr uint32_t kHealthTimeoutMs = 30000;
constexpr uint32_t kHealthRetryMs = 1000;
constexpr uint32_t kStatusLockTimeoutMs = 50;
constexpr const char* kTag = "adapt_esp_update";
constexpr const char* kRollbackBootstrapDetail =
    "rollback bootloader mismatch; install USB bootstrap";
constexpr const char* kRollbackDisabledDetail =
    "ESP32 rollback support is disabled";

#if defined(CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE) && \
    CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE
constexpr bool kRollbackSupported = true;
#else
constexpr bool kRollbackSupported = false;
#endif

std::atomic<SemaphoreHandle_t> stateMutex{nullptr};
std::atomic<bool> initialized{false};
AdaptEsp32UpdateStatus current{};
const esp_partition_t* targetPartition = nullptr;
esp_ota_handle_t otaHandle = 0;
mbedtls_sha256_context shaContext{};
bool shaActive = false;
uint8_t signatureTrailer[kSignatureTrailerSize] = {};
size_t signatureTrailerReceived = 0;
uint8_t headerCapture[kHeaderCaptureSize] = {};
size_t headerCaptureReceived = 0;
uint32_t applyRequestedAtMs = 0;
bool rollbackPending = false;
uint32_t healthStartedAtMs = 0;
uint32_t healthStableAtMs = 0;
uint32_t healthLastAttemptAtMs = 0;
bool healthStableTracking = false;
bool healthActionInProgress = false;
bool healthTerminalFailure = false;
bool restartInProgress = false;
bool rollbackAvailable = kRollbackSupported;
bool rollbackBootloaderMismatch = false;

// Durable rollback record (D2-06). Apply stores the slot and version it hands
// to the bootloader and the applying image's hash; the next boot decides with
// adapt_ota::reconcileTarget. A rollback becomes a notice that stays until it
// is acknowledged (adapter OK or the portal), a new apply supersedes it, or
// the restored image no longer runs.
constexpr const char* kNvsNamespace = "adapt_ota";
constexpr const char* kNvsTargetKey = "target";
constexpr const char* kNvsNoticeKey = "notice";
constexpr uint32_t kTargetRecordMagic = 0x32474F52u;  // "ROG2"
constexpr uint32_t kNoticeRecordMagic = 0x32424F52u;  // "ROB2"

struct __attribute__((packed)) OtaTargetRecord {
  uint32_t magic;
  char partition[16];
  char version[32];
  uint8_t applier_sha256[adapt_ota::kImageHashSize];
};

struct __attribute__((packed)) RollbackNoticeRecord {
  uint32_t magic;
  char failed_version[32];
  char restored_version[32];
  uint8_t restored_sha256[adapt_ota::kImageHashSize];
};

bool noticePending = false;
char noticeVersion[32] = {};
std::atomic<bool> noticePendingWire{false};
std::atomic<bool> trialPendingWire{false};

bool nvsRead(const char* key, void* value, size_t size) {
  nvs_handle_t handle = 0;
  if (nvs_open(kNvsNamespace, NVS_READONLY, &handle) != ESP_OK) return false;
  size_t length = size;
  const bool ok = nvs_get_blob(handle, key, value, &length) == ESP_OK &&
                  length == size;
  nvs_close(handle);
  return ok;
}

bool nvsWrite(const char* key, const void* value, size_t size) {
  nvs_handle_t handle = 0;
  if (nvs_open(kNvsNamespace, NVS_READWRITE, &handle) != ESP_OK) return false;
  esp_err_t result = nvs_set_blob(handle, key, value, size);
  if (result == ESP_OK) result = nvs_commit(handle);
  nvs_close(handle);
  return result == ESP_OK;
}

bool nvsErase(const char* key) {
  nvs_handle_t handle = 0;
  if (nvs_open(kNvsNamespace, NVS_READWRITE, &handle) != ESP_OK) return false;
  esp_err_t result = nvs_erase_key(handle, key);
  if (result == ESP_ERR_NVS_NOT_FOUND) result = ESP_OK;
  if (result == ESP_OK) result = nvs_commit(handle);
  nvs_close(handle);
  return result == ESP_OK;
}

void publishWireStatus() {
  noticePendingWire.store(noticePending, std::memory_order_release);
  trialPendingWire.store(rollbackPending, std::memory_order_release);
}

uint32_t nowMs() {
  return xTaskGetTickCount() * portTICK_PERIOD_MS;
}

void lockState() {
  const SemaphoreHandle_t mutex =
      stateMutex.load(std::memory_order_acquire);
  if (mutex != nullptr) {
    xSemaphoreTake(mutex, portMAX_DELAY);
  }
}

void unlockState() {
  const SemaphoreHandle_t mutex =
      stateMutex.load(std::memory_order_relaxed);
  if (mutex != nullptr) {
    xSemaphoreGive(mutex);
  }
}

void copyText(char* destination, size_t capacity, const char* source) {
  if (destination == nullptr || capacity == 0) return;
  destination[0] = '\0';
  if (source != nullptr) {
    strncpy(destination, source, capacity - 1);
  }
  destination[capacity - 1] = '\0';
}

void setDetail(const char* detail) {
  copyText(current.detail, sizeof(current.detail), detail);
}

void updateRunningIdentity() {
  const esp_partition_t* running = esp_ota_get_running_partition();
  const esp_app_desc_t* description = esp_app_get_description();
  copyText(
      current.running_partition, sizeof(current.running_partition),
      running != nullptr ? running->label : "");
  copyText(
      current.running_version, sizeof(current.running_version),
      description != nullptr ? description->version : "");
  current.rollback_supported = rollbackAvailable;
  current.rollback_pending = rollbackPending;
  current.rollback_notice = noticePending;
  copyText(current.rolled_back_version,
           sizeof(current.rolled_back_version),
           noticePending ? noticeVersion : "");
}

bool clearNoticeLocked() {
  if (!nvsErase(kNvsNoticeKey)) return false;
  noticePending = false;
  noticeVersion[0] = '\0';
  publishWireStatus();
  return true;
}

// The candidate slot was marked failed by the bootloader or a health check.
bool candidateFailed(const char* label) {
  const esp_partition_t* candidate = esp_partition_find_first(
      ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_ANY, label);
  esp_ota_img_states_t state = ESP_OTA_IMG_UNDEFINED;
  return candidate != nullptr &&
      esp_ota_get_state_partition(candidate, &state) == ESP_OK &&
      (state == ESP_OTA_IMG_INVALID || state == ESP_OTA_IMG_ABORTED);
}

// Runs once at boot, before anything can start a new update.
void reconcileRollbackRecord(const esp_partition_t* running) {
  const esp_app_desc_t* description = esp_app_get_description();
  const uint8_t* runningSha =
      description != nullptr ? description->app_elf_sha256 : nullptr;
  OtaTargetRecord target = {};
  if (nvsRead(kNvsTargetKey, &target, sizeof(target)) &&
      target.magic == kTargetRecordMagic) {
    target.partition[sizeof(target.partition) - 1] = '\0';
    target.version[sizeof(target.version) - 1] = '\0';
    const bool candidateRunning =
        running != nullptr &&
        strncmp(running->label, target.partition,
                sizeof(target.partition)) == 0;
    const adapt_ota::TargetVerdict verdict = adapt_ota::reconcileTarget(
        candidateRunning, rollbackPending,
        adapt_ota::sameImage(target.applier_sha256, runningSha),
        candidateFailed(target.partition));
    if (verdict == adapt_ota::TargetVerdict::Notice) {
      RollbackNoticeRecord notice = {};
      notice.magic = kNoticeRecordMagic;
      copyText(notice.failed_version, sizeof(notice.failed_version),
               target.version);
      copyText(notice.restored_version, sizeof(notice.restored_version),
               description != nullptr ? description->version : "");
      memcpy(notice.restored_sha256, runningSha,
             sizeof(notice.restored_sha256));
      const bool saved = nvsWrite(kNvsNoticeKey, &notice, sizeof(notice));
      ESP_LOGW(kTag, "candidate %s on %s was rolled back; notice saved=%d",
               target.version, target.partition, saved ? 1 : 0);
    }
    if (verdict != adapt_ota::TargetVerdict::Keep) {
      (void)nvsErase(kNvsTargetKey);
    }
  } else {
    // None, or an older record layout.
    (void)nvsErase(kNvsTargetKey);
  }

  RollbackNoticeRecord notice = {};
  noticePending = nvsRead(kNvsNoticeKey, &notice, sizeof(notice)) &&
                  notice.magic == kNoticeRecordMagic &&
                  adapt_ota::noticeCurrent(notice.restored_sha256,
                                           runningSha);
  if (!noticePending) (void)nvsErase(kNvsNoticeKey);
  notice.failed_version[sizeof(notice.failed_version) - 1] = '\0';
  copyText(noticeVersion, sizeof(noticeVersion),
           noticePending ? notice.failed_version : "");
}

const char* idleDetail() {
  if (rollbackBootloaderMismatch) return kRollbackBootstrapDetail;
  return rollbackAvailable ? "ready" : kRollbackDisabledDetail;
}

void clearTransferState() {
  if (otaHandle != 0) {
    esp_ota_abort(otaHandle);
    otaHandle = 0;
  }
  if (shaActive) {
    mbedtls_sha256_free(&shaContext);
    shaActive = false;
  }
  targetPartition = nullptr;
  memset(signatureTrailer, 0, sizeof(signatureTrailer));
  signatureTrailerReceived = 0;
  memset(headerCapture, 0, sizeof(headerCapture));
  headerCaptureReceived = 0;
  applyRequestedAtMs = 0;
  restartInProgress = false;
}

void setFailure(uint8_t error, const char* detail) {
  current.state = ADAPT_ESP_UPDATE_FAILED;
  current.error = error;
  setDetail(detail);
}

bool readLittleEndianSignatureLength(uint32_t& length) {
  if (signatureTrailerReceived != sizeof(signatureTrailer)) return false;
  const uint8_t* trailer =
      signatureTrailer + kSignatureSize;
  length = static_cast<uint32_t>(trailer[0]) |
           (static_cast<uint32_t>(trailer[1]) << 8) |
           (static_cast<uint32_t>(trailer[2]) << 16) |
           (static_cast<uint32_t>(trailer[3]) << 24);
  return true;
}

bool verifyWithKey(const char* pem, const uint8_t digest[32]) {
  if (pem == nullptr || pem[0] == '\0') return false;
  mbedtls_pk_context key;
  mbedtls_pk_init(&key);
  const int parsed = mbedtls_pk_parse_public_key(
      &key, reinterpret_cast<const unsigned char*>(pem),
      strlen(pem) + 1);
  const int verified =
      parsed == 0 &&
              mbedtls_pk_get_type(&key) == MBEDTLS_PK_RSA &&
              mbedtls_pk_get_bitlen(&key) ==
                  kSignatureSize * CHAR_BIT
          ? mbedtls_pk_verify(
                &key, MBEDTLS_MD_SHA256, digest, 32,
                signatureTrailer, kSignatureSize)
          : -1;
  mbedtls_pk_free(&key);
  return verified == 0;
}

bool boundedTextEquals(
    const char* value, size_t capacity, const char* expected) {
  if (value == nullptr || expected == nullptr) return false;
  const size_t expectedLength = strlen(expected);
  if (expectedLength >= capacity) return false;
  return memcmp(value, expected, expectedLength) == 0 &&
         value[expectedLength] == '\0';
}

bool safeVersionText(const char* value, size_t capacity) {
  if (value == nullptr || capacity == 0 || value[0] == '\0') {
    return false;
  }
  for (size_t index = 0; index < capacity; ++index) {
    const char character = value[index];
    if (character == '\0') return true;
    const bool safe =
        (character >= '0' && character <= '9') ||
        (character >= 'A' && character <= 'Z') ||
        (character >= 'a' && character <= 'z') ||
        character == '.' || character == '_' ||
        character == '+' || character == '-';
    if (!safe) return false;
  }
  return false;
}

bool validateHeader() {
  if (headerCaptureReceived != sizeof(headerCapture) ||
      headerCapture[0] != kEspImageMagic) {
    setFailure(
        ADAPT_ESP_UPDATE_ERROR_IMAGE,
        "ESP32 image header is invalid");
    return false;
  }
  esp_app_desc_t description{};
  memcpy(
      &description, headerCapture + 0x20,
      sizeof(description));
  if (description.magic_word != ESP_APP_DESC_MAGIC_WORD) {
    setFailure(
        ADAPT_ESP_UPDATE_ERROR_IMAGE,
        "ESP32 app descriptor is invalid");
    return false;
  }
  if (!boundedTextEquals(
          description.project_name,
          sizeof(description.project_name),
          kExpectedProject)) {
    setFailure(
        ADAPT_ESP_UPDATE_ERROR_PRODUCT,
        "package is not Reflex Modern2USB ESP32");
    return false;
  }
  if (!safeVersionText(
          description.version, sizeof(description.version))) {
    setFailure(
        ADAPT_ESP_UPDATE_ERROR_IMAGE,
        "ESP32 application version is invalid");
    return false;
  }
  uint8_t major = 0;
  uint8_t minor = 0;
  uint8_t patch = 0;
  if (!reflex_update_policy::parseVersion(
          description.version, sizeof(description.version),
          &major, &minor, &patch) ||
      !reflex_update_policy::atLeastFloor(major, minor, patch)) {
    setFailure(
        ADAPT_ESP_UPDATE_ERROR_IMAGE,
        "ESP32 firmware is older than this unit accepts");
    return false;
  }
  copyText(
      current.target_version, sizeof(current.target_version),
      description.version);
  return true;
}

bool maintenanceState(AdaptEsp32UpdateState state) {
  return state == ADAPT_ESP_UPDATE_RECEIVING ||
         state == ADAPT_ESP_UPDATE_VERIFYING ||
         state == ADAPT_ESP_UPDATE_APPLYING;
}

bool activeUploadState(AdaptEsp32UpdateState state) {
  return state == ADAPT_ESP_UPDATE_RECEIVING ||
         state == ADAPT_ESP_UPDATE_VERIFYING;
}

bool validOtaPartition(const esp_partition_t* partition) {
  if (partition == nullptr ||
      partition == esp_ota_get_running_partition() ||
      partition->type != ESP_PARTITION_TYPE_APP ||
      partition->subtype < ESP_PARTITION_SUBTYPE_APP_OTA_MIN ||
      partition->subtype >= ESP_PARTITION_SUBTYPE_APP_OTA_MAX ||
      partition->size != kExpectedOtaPartitionSize) {
    return false;
  }
  return true;
}

bool readyForRequest() {
  return stateMutex.load(std::memory_order_acquire) != nullptr &&
         initialized.load(std::memory_order_acquire);
}

}  // namespace

bool adaptEsp32UpdateInit() {
  if (stateMutex.load(std::memory_order_acquire) == nullptr) {
    SemaphoreHandle_t candidateMutex = xSemaphoreCreateMutex();
    if (candidateMutex == nullptr) return false;
    SemaphoreHandle_t expected = nullptr;
    if (!stateMutex.compare_exchange_strong(
            expected, candidateMutex,
            std::memory_order_release,
            std::memory_order_acquire)) {
      vSemaphoreDelete(candidateMutex);
    }
  }
  if (stateMutex.load(std::memory_order_acquire) == nullptr) return false;

  lockState();
  if (initialized.load(std::memory_order_relaxed)) {
    unlockState();
    return true;
  }
  clearTransferState();
  current = {};
  const esp_partition_t* running = esp_ota_get_running_partition();
  esp_ota_img_states_t state = ESP_OTA_IMG_UNDEFINED;
  const esp_err_t stateResult =
      running != nullptr
          ? esp_ota_get_state_partition(running, &state)
          : ESP_ERR_INVALID_ARG;
  // A rollback-enabled bootloader always changes NEW to PENDING_VERIFY before
  // launching the selected image. Seeing NEW in the application proves that
  // only the application was updated and the installed bootloader cannot
  // provide the promised automatic rollback.
  rollbackBootloaderMismatch =
      kRollbackSupported && stateResult == ESP_OK &&
      state == ESP_OTA_IMG_NEW;
  rollbackAvailable =
      kRollbackSupported && !rollbackBootloaderMismatch;
  rollbackPending =
      stateResult == ESP_OK &&
      state == ESP_OTA_IMG_PENDING_VERIFY;
  healthStartedAtMs = rollbackPending ? nowMs() : 0;
  healthStableAtMs = 0;
  healthLastAttemptAtMs = 0;
  healthStableTracking = false;
  healthActionInProgress = false;
  healthTerminalFailure = false;
  reconcileRollbackRecord(running);
  publishWireStatus();
  initialized.store(true, std::memory_order_release);
  updateRunningIdentity();
  if (rollbackBootloaderMismatch) {
    current.error = ADAPT_ESP_UPDATE_ERROR_APPLY;
  }
  setDetail(
      rollbackPending
          ? "new ESP32 image awaiting health confirmation"
          : idleDetail());
  ESP_LOGI(
      kTag,
      "init partition=%s version=%s ota_state=%d state_result=%d "
      "rollback_supported=%d pending=%d bootloader_mismatch=%d",
      current.running_partition, current.running_version,
      static_cast<int>(state), static_cast<int>(stateResult),
      rollbackAvailable ? 1 : 0, rollbackPending ? 1 : 0,
      rollbackBootloaderMismatch ? 1 : 0);
  unlockState();
  return true;
}

bool adaptEsp32UpdateBeginUpload(size_t contentLength) {
  if (!readyForRequest()) return false;
  lockState();
  if (!rollbackAvailable) {
    current.error = ADAPT_ESP_UPDATE_ERROR_APPLY;
    setDetail(idleDetail());
    unlockState();
    return false;
  }
  const bool busy = maintenanceState(current.state) ||
                    current.state == ADAPT_ESP_UPDATE_STAGED ||
                    rollbackPending;
  if (busy) {
    unlockState();
    return false;
  }

  const esp_partition_t* candidatePartition =
      esp_ota_get_next_update_partition(nullptr);
  const bool validLength =
      contentLength <= UINT32_MAX &&
      contentLength >
          kPackageTrailerSize + kHeaderCaptureSize + 32;
  const size_t imageSize =
      validLength ? contentLength - kPackageTrailerSize : 0;
  if (!validLength ||
      !validOtaPartition(candidatePartition) ||
      imageSize > kExpectedOtaPartitionSize) {
    clearTransferState();
    current = {};
    updateRunningIdentity();
    setFailure(
        ADAPT_ESP_UPDATE_ERROR_SIZE,
        "ESP32 package or OTA layout is invalid");
    unlockState();
    return false;
  }

  clearTransferState();
  targetPartition = candidatePartition;
  current = {};
  updateRunningIdentity();
  current.state = ADAPT_ESP_UPDATE_RECEIVING;
  current.package_size = static_cast<uint32_t>(contentLength);
  current.image_size = static_cast<uint32_t>(imageSize);
  copyText(
      current.target_partition, sizeof(current.target_partition),
      targetPartition->label);
  if (esp_ota_begin(
          targetPartition, OTA_WITH_SEQUENTIAL_WRITES,
          &otaHandle) != ESP_OK) {
    clearTransferState();
    setFailure(
        ADAPT_ESP_UPDATE_ERROR_STORAGE,
        "ESP32 inactive OTA slot could not be prepared");
    unlockState();
    return false;
  }
  mbedtls_sha256_init(&shaContext);
  shaActive = true;
  if (mbedtls_sha256_starts(&shaContext, 0) != 0) {
    clearTransferState();
    setFailure(
        ADAPT_ESP_UPDATE_ERROR_STORAGE,
        "ESP32 SHA-256 verifier could not start");
    unlockState();
    return false;
  }
  setDetail(kRequireSignature ? "receiving signed ESP32 image"
                              : "receiving ESP32 image");
  unlockState();
  return true;
}

bool adaptEsp32UpdateWriteUpload(
    const uint8_t* data, size_t length) {
  if (!readyForRequest() || data == nullptr || length == 0) {
    return false;
  }
  lockState();
  if (current.state != ADAPT_ESP_UPDATE_RECEIVING ||
      otaHandle == 0) {
    unlockState();
    return false;
  }
  const uint32_t remaining =
      current.package_size - current.bytes_received;
  if (length > remaining) {
    clearTransferState();
    setFailure(
        ADAPT_ESP_UPDATE_ERROR_SIZE,
        "ESP32 upload exceeded its declared size");
    unlockState();
    return false;
  }

  const uint32_t payloadOffset =
      std::min(current.bytes_received, current.image_size);
  const size_t payloadLength =
      payloadOffset < current.image_size
          ? std::min(
                length,
                static_cast<size_t>(
                    current.image_size - payloadOffset))
          : 0;
  if (payloadLength != 0) {
    const size_t captureLength =
        headerCaptureReceived < sizeof(headerCapture)
            ? std::min(
                  payloadLength,
                  sizeof(headerCapture) - headerCaptureReceived)
            : 0;
    if (captureLength != 0) {
      memcpy(
          headerCapture + headerCaptureReceived,
          data, captureLength);
      headerCaptureReceived += captureLength;
    }
    if (esp_ota_write(otaHandle, data, payloadLength) != ESP_OK ||
        mbedtls_sha256_update(
            &shaContext, data, payloadLength) != 0) {
      clearTransferState();
      setFailure(
          ADAPT_ESP_UPDATE_ERROR_STORAGE,
          "ESP32 inactive OTA slot write failed");
      unlockState();
      return false;
    }
  }

  const size_t trailerLength = length - payloadLength;
  if (trailerLength != 0) {
    if (signatureTrailerReceived > sizeof(signatureTrailer) ||
        trailerLength >
            sizeof(signatureTrailer) - signatureTrailerReceived) {
      clearTransferState();
      setFailure(
          ADAPT_ESP_UPDATE_ERROR_SIZE,
          "ESP32 signature trailer is too large");
      unlockState();
      return false;
    }
    memcpy(
        signatureTrailer + signatureTrailerReceived,
        data + payloadLength, trailerLength);
    signatureTrailerReceived += trailerLength;
  }
  current.bytes_received += static_cast<uint32_t>(length);
  unlockState();
  return true;
}

bool adaptEsp32UpdateFinishUpload() {
  if (!readyForRequest()) return false;
  lockState();
  if (current.state != ADAPT_ESP_UPDATE_RECEIVING ||
      otaHandle == 0) {
    unlockState();
    return false;
  }
  if (
      current.bytes_received != current.package_size ||
      signatureTrailerReceived != kPackageTrailerSize) {
    clearTransferState();
    setFailure(
        ADAPT_ESP_UPDATE_ERROR_SIZE,
        "ESP32 package was truncated");
    unlockState();
    return false;
  }
  current.state = ADAPT_ESP_UPDATE_VERIFYING;
  setDetail(kRequireSignature
                ? "verifying ESP32 image and release signature"
                : "verifying ESP32 image");

  uint32_t signatureLength = 0;
  uint8_t digest[32] = {};
  const bool hashFinished =
      shaActive &&
      mbedtls_sha256_finish(&shaContext, digest) == 0;
  mbedtls_sha256_free(&shaContext);
  shaActive = false;
  if (!hashFinished ||
      (kRequireSignature &&
       (!readLittleEndianSignatureLength(signatureLength) ||
        signatureLength != kSignatureSize))) {
    clearTransferState();
    setFailure(
        ADAPT_ESP_UPDATE_ERROR_SIGNATURE,
        hashFinished ? "signed ESP32 package trailer is invalid"
                     : "ESP32 image hash could not be finished");
    unlockState();
    return false;
  }
  memcpy(current.image_sha256, digest, sizeof(digest));
  if (kRequireSignature &&
      !verifyWithKey(
          reflex_update_trust::kCurrentPublicKeyPem, digest) &&
      !verifyWithKey(
          reflex_update_trust::kNextPublicKeyPem, digest)) {
    clearTransferState();
    setFailure(
        ADAPT_ESP_UPDATE_ERROR_SIGNATURE,
        "ESP32 release signature is invalid");
    unlockState();
    return false;
  }
  if (!validateHeader()) {
    clearTransferState();
    unlockState();
    return false;
  }
  if (esp_ota_end(otaHandle) != ESP_OK) {
    otaHandle = 0;
    targetPartition = nullptr;
    setFailure(
        ADAPT_ESP_UPDATE_ERROR_IMAGE,
        "ESP-IDF rejected the ESP32 application image");
    unlockState();
    return false;
  }
  otaHandle = 0;
  current.state = ADAPT_ESP_UPDATE_STAGED;
  current.error = ADAPT_ESP_UPDATE_ERROR_NONE;
  setDetail(kRequireSignature ? "signed ESP32 image ready to install"
                              : "ESP32 image ready to install");
  unlockState();
  return true;
}

void adaptEsp32UpdateAbortUpload(const char* detail) {
  if (!readyForRequest()) return;
  lockState();
  if (!activeUploadState(current.state)) {
    unlockState();
    return;
  }
  clearTransferState();
  setFailure(
      ADAPT_ESP_UPDATE_ERROR_STORAGE,
      detail != nullptr ? detail : "ESP32 upload aborted");
  unlockState();
}

bool adaptEsp32UpdateApply() {
  if (!readyForRequest()) return false;
  lockState();
  if (current.state != ADAPT_ESP_UPDATE_STAGED ||
      rollbackPending) {
    unlockState();
    return false;
  }
  if (!rollbackAvailable) {
    current.error = ADAPT_ESP_UPDATE_ERROR_APPLY;
    setDetail(idleDetail());
    unlockState();
    return false;
  }
  if (!validOtaPartition(targetPartition)) {
    setFailure(
        ADAPT_ESP_UPDATE_ERROR_APPLY,
        "ESP32 staged OTA slot is no longer valid");
    unlockState();
    return false;
  }
  // Record the candidate before the boot slot changes, so a rollback after
  // the restart is visible on the restored image (D2-06). A new attempt
  // supersedes an earlier rollback notice.
  if (noticePending) (void)clearNoticeLocked();
  OtaTargetRecord target = {};
  target.magic = kTargetRecordMagic;
  copyText(target.partition, sizeof(target.partition), targetPartition->label);
  copyText(target.version, sizeof(target.version), current.target_version);
  const esp_app_desc_t* applier = esp_app_get_description();
  if (applier != nullptr) {
    memcpy(target.applier_sha256, applier->app_elf_sha256,
           sizeof(target.applier_sha256));
  }
  if (!nvsWrite(kNvsTargetKey, &target, sizeof(target))) {
    ESP_LOGW(kTag, "rollback record could not be saved");
  }
  if (esp_ota_set_boot_partition(targetPartition) != ESP_OK) {
    (void)nvsErase(kNvsTargetKey);
    current.error = ADAPT_ESP_UPDATE_ERROR_APPLY;
    setDetail("ESP32 OTA boot slot could not be selected");
    unlockState();
    return false;
  }
  current.state = ADAPT_ESP_UPDATE_APPLYING;
  current.error = ADAPT_ESP_UPDATE_ERROR_NONE;
  applyRequestedAtMs = nowMs();
  setDetail("ESP32 is rebooting into the new image");
  ESP_LOGI(
      kTag, "apply target_partition=%s target_version=%s",
      current.target_partition, current.target_version);
  unlockState();
  return true;
}

bool adaptEsp32UpdateClear() {
  if (!readyForRequest()) return false;
  lockState();
  if (maintenanceState(current.state) || rollbackPending) {
    unlockState();
    return false;
  }
  clearTransferState();
  current = {};
  updateRunningIdentity();
  if (rollbackBootloaderMismatch) {
    current.error = ADAPT_ESP_UPDATE_ERROR_APPLY;
  }
  setDetail(idleDetail());
  unlockState();
  return true;
}

bool adaptEsp32UpdateMaintenanceActive() {
  if (!readyForRequest()) return false;
  const SemaphoreHandle_t mutex =
      stateMutex.load(std::memory_order_acquire);
  if (xSemaphoreTake(
          mutex, pdMS_TO_TICKS(kStatusLockTimeoutMs)) != pdTRUE) {
    return true;
  }
  const bool active = maintenanceState(current.state);
  xSemaphoreGive(mutex);
  return active;
}

AdaptEsp32UpdateStatus adaptEsp32UpdateStatus() {
  if (!readyForRequest()) {
    AdaptEsp32UpdateStatus snapshot{};
    snapshot.rollback_supported = kRollbackSupported;
    copyText(
        snapshot.detail, sizeof(snapshot.detail),
        "ESP32 updater is not initialized");
    return snapshot;
  }
  lockState();
  updateRunningIdentity();
  const AdaptEsp32UpdateStatus snapshot = current;
  unlockState();
  return snapshot;
}

const char* adaptEsp32UpdateStateName(
    AdaptEsp32UpdateState state) {
  switch (state) {
    case ADAPT_ESP_UPDATE_RECEIVING: return "receiving";
    case ADAPT_ESP_UPDATE_VERIFYING: return "verifying";
    case ADAPT_ESP_UPDATE_STAGED: return "staged";
    case ADAPT_ESP_UPDATE_APPLYING: return "applying";
    case ADAPT_ESP_UPDATE_FAILED: return "failed";
    case ADAPT_ESP_UPDATE_EMPTY:
    default: return "empty";
  }
}

void adaptEsp32UpdateService(
    bool spiReady, bool bluetoothReady) {
  if (!readyForRequest()) return;
  bool restart = false;
  bool confirm = false;
  bool rollback = false;
  const uint32_t now = nowMs();

  lockState();
  if (current.state == ADAPT_ESP_UPDATE_APPLYING &&
      static_cast<uint32_t>(now - applyRequestedAtMs) >=
          kRestartDelayMs &&
      !restartInProgress) {
    restartInProgress = true;
    restart = true;
  }
  if (rollbackPending && !healthActionInProgress &&
      !healthTerminalFailure) {
    if (spiReady && bluetoothReady) {
      if (!healthStableTracking) {
        healthStableAtMs = now;
        healthStableTracking = true;
        ESP_LOGI(
            kTag, "health stable window started spi=1 bluetooth=1");
      }
    } else {
      if (healthStableTracking) {
        ESP_LOGW(
            kTag,
            "health stable window reset spi=%d bluetooth=%d",
            spiReady ? 1 : 0, bluetoothReady ? 1 : 0);
      }
      healthStableAtMs = 0;
      healthStableTracking = false;
    }
    const bool retryReady =
        healthLastAttemptAtMs == 0 ||
        static_cast<uint32_t>(now - healthLastAttemptAtMs) >=
            kHealthRetryMs;
    rollback = retryReady &&
        static_cast<uint32_t>(now - healthStartedAtMs) >=
            kHealthTimeoutMs;
    confirm = !rollback && retryReady &&
        healthStableTracking &&
        static_cast<uint32_t>(now - healthStableAtMs) >=
            kHealthStableMs;
    if (confirm || rollback) {
      healthActionInProgress = true;
      healthLastAttemptAtMs = now;
      if (rollback) {
        ESP_LOGE(
            kTag,
            "health timeout after %lu ms spi=%d bluetooth=%d",
            static_cast<unsigned long>(now - healthStartedAtMs),
            spiReady ? 1 : 0, bluetoothReady ? 1 : 0);
      }
    }
  }
  unlockState();

  if (confirm) {
    const esp_err_t result =
        esp_ota_mark_app_valid_cancel_rollback();
    ESP_LOGI(
        kTag, "health confirmation result=%d (%s)",
        static_cast<int>(result), esp_err_to_name(result));
    lockState();
    healthActionInProgress = false;
    if (result == ESP_OK) {
      rollbackPending = false;
      healthStartedAtMs = 0;
      healthStableAtMs = 0;
      healthLastAttemptAtMs = 0;
      healthStableTracking = false;
      current.error = ADAPT_ESP_UPDATE_ERROR_NONE;
      current.rollback_pending = false;
      setDetail("ESP32 image health confirmed");
      (void)nvsErase(kNvsTargetKey);
      publishWireStatus();
    } else {
      current.error = ADAPT_ESP_UPDATE_ERROR_APPLY;
      setDetail("ESP32 image health confirmation failed; retrying");
    }
    unlockState();
  } else if (rollback) {
    ESP_LOGE(kTag, "marking image invalid and requesting rollback");
    const esp_err_t result =
        esp_ota_mark_app_invalid_rollback_and_reboot();
    ESP_LOGE(
        kTag, "rollback request returned result=%d (%s)",
        static_cast<int>(result), esp_err_to_name(result));
    lockState();
    healthActionInProgress = false;
    current.error = ADAPT_ESP_UPDATE_ERROR_APPLY;
    if (result == ESP_ERR_OTA_ROLLBACK_FAILED) {
      healthTerminalFailure = true;
      setDetail("ESP32 rollback has no valid previous image");
    } else {
      setDetail("ESP32 automatic rollback failed; retrying");
    }
    unlockState();
  } else if (restart) {
    ESP_LOGI(kTag, "restarting into staged image");
    esp_restart();
  }
}

bool adaptEsp32UpdateAcknowledgeRollbackNotice() {
  if (!readyForRequest()) return false;
  lockState();
  bool cleared = true;
  if (noticePending) {
    cleared = clearNoticeLocked();
    if (cleared) {
      updateRunningIdentity();
      ESP_LOGI(kTag, "rollback notice acknowledged");
    }
  }
  unlockState();
  return cleared;
}

uint8_t adaptEsp32UpdateWireStatus() {
  uint8_t status = 0;
  if (noticePendingWire.load(std::memory_order_acquire)) {
    status |= ESP32_SPI_WIRE_EXT_ROLLBACK_NOTICE;
  }
  if (trialPendingWire.load(std::memory_order_acquire)) {
    status |= ESP32_SPI_WIRE_EXT_UPDATE_TRIAL;
  }
  return status;
}
