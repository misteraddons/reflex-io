#include "../product_config.h"

#include "esp32_rp2040_update.h"

#if defined(ENABLE_ESP32_RP2040_UPDATE)

#include <Arduino.h>
#include <BearSSLHelpers.h>
#include <LittleFS.h>
#include <Updater.h>

#include <hardware/flash.h>
#include <pico/ota_command.h>

#include "bluetooth_bond_storage.h"
#include "firmware_image_manifest.h"
#include "firmware_support.h"
#include "hid_mapping_profiles.h"
#include "rp2040_update_rollback.h"
#include "modern2usb_update_trust.h"
#include "modern2usb_update_policy.h"
#include "modern2usb_analog_profiles.h"
#include "../input/esp32_spi/Input_Esp32Spi.h"
#include "../input/esp32_spi/esp32_spi_update_gate.h"
#include "../input/usb_host/input_usb_host_service.h"
#include "../menu/menu_system_screens.h"
#include "../platform/buzzer.h"

namespace {

constexpr uint32_t kResponseTimeoutMs = 5000;
// The host may spend three bounded retries recovering a lost serial ACK.
// Keep the device-side idle window longer than that complete recovery budget.
constexpr uint32_t kDirectResponseTimeoutMs = 30000;
constexpr uint32_t kNotifyTimeoutMs = 750;
constexpr uint32_t kUsbHostFlashQuiesceTimeoutMs = 250;
constexpr const char* kLocalFirmwarePath = "firmware.bin";
constexpr const char* kLocalCommandPath = _OTA_COMMAND_FILE;

enum class UpdateState : uint8_t {
  Idle = 0,
  WaitingData,
  WaitingComplete,
  ReportingFailure,
};

UpdateState state = UpdateState::Idle;
Esp32SpiRpUpdateRequest pendingRequest{};
uint16_t activeSession = 0;
uint16_t lastFailedSession = 0;
uint32_t expectedOffset = 0;
uint32_t totalSize = 0;
uint32_t payloadSize = 0;
uint32_t lastResponseAtMs = 0;
uint32_t notifyStartedAtMs = 0;
uint8_t lastProgressPercent = 0xFF;
uint8_t lastError = ESP32_SPI_RP_UPDATE_ERROR_NONE;
bool completeAcknowledged = false;
bool directTransfer = false;
bool storageMigrationReady = false;
uint16_t directSessionCounter = 0;
MD5Builder transferMd5;
uint8_t expectedTransferMd5[16] = {};
uint32_t candidatePayloadCrc32 = 0xFFFFFFFFu;
uint32_t backupImageCrc32 = 0;
bool rollbackTrialArmedByTransfer = false;
uint32_t lastDirectChunkOffset = 0;
uint32_t lastDirectChunkCrc32 = 0;
uint16_t lastDirectChunkLength = 0;
bool lastDirectChunkValid = false;
constexpr size_t kManifestTailSize =
    sizeof(ReflexRp2040FirmwareManifest) - 1;
uint8_t candidateManifestCarry[kManifestTailSize] = {};
size_t candidateManifestCarryLength = 0;
uint8_t candidateManifestMatches = 0;
ReflexRp2040FirmwareManifest candidateManifest{};

class RotatingUpdateSignatureVerifier : public UpdaterVerifyClass {
 public:
  RotatingUpdateSignatureVerifier()
      : currentKey_(reflex_update_trust::kCurrentPublicKeyPem),
        currentVerifier_(&currentKey_),
        nextVerifier_(&nextKey_) {
    if (reflex_update_trust::kNextPublicKeyPem[0] != '\0') {
      nextKey_.parse(reflex_update_trust::kNextPublicKeyPem);
    }
  }

  uint32_t length() override {
    const uint32_t currentLength = currentVerifier_.length();
    const uint32_t nextLength = nextVerifier_.length();
    if (currentLength != REFLEX_RP2040_UPDATE_SIGNATURE_SIZE ||
        (nextLength != 0 &&
         nextLength != REFLEX_RP2040_UPDATE_SIGNATURE_SIZE)) {
      return 0;
    }
    return currentLength;
  }

  bool verify(UpdaterHashClass* hash, const void* signature,
              uint32_t signatureLength) override {
    if (currentVerifier_.verify(hash, signature, signatureLength)) {
      return true;
    }
    return nextVerifier_.length() == signatureLength &&
           nextVerifier_.verify(hash, signature, signatureLength);
  }

 private:
  BearSSL::PublicKey currentKey_;
  BearSSL::PublicKey nextKey_;
  BearSSL::SigningVerifier currentVerifier_;
  BearSSL::SigningVerifier nextVerifier_;
};

// Built on first use, so an image with signatures off (kRequireSignature) does
// not link BearSSL's key parser, RSA verifier and elliptic curves (27 KB).
BearSSL::HashSHA256& updateSignatureHash() {
  static BearSSL::HashSHA256 hash;
  return hash;
}
RotatingUpdateSignatureVerifier& updateSignatureVerifier() {
  static RotatingUpdateSignatureVerifier verifier;
  return verifier;
}

uint16_t crc16CcittFalse(const uint8_t* data, size_t length) {
  uint16_t crc = 0xFFFFu;
  for (size_t i = 0; i < length; ++i) {
    crc ^= static_cast<uint16_t>(data[i]) << 8;
    for (uint8_t bit = 0; bit < 8; ++bit) {
      crc = (crc & 0x8000u) ? static_cast<uint16_t>((crc << 1) ^ 0x1021u)
                            : static_cast<uint16_t>(crc << 1);
    }
  }
  return crc;
}

bool validateResponse(const Esp32SpiRpUpdateResponse& response) {
  if (response.magic != ESP32_SPI_RP_UPDATE_RESPONSE_MAGIC ||
      response.version != ESP32_SPI_BRIDGE_VERSION ||
      response.data_length > ESP32_SPI_RP_UPDATE_DATA_SIZE) {
    return false;
  }
  return crc16CcittFalse(
             reinterpret_cast<const uint8_t*>(&response),
             sizeof(response) - sizeof(response.crc16)) == response.crc16;
}

void queueRequest(uint8_t operation, uint32_t offset, uint16_t length,
                  uint8_t value = 0) {
  Esp32SpiRpUpdateRequest next{};
  next.magic = ESP32_SPI_RP_UPDATE_REQUEST_MAGIC;
  next.version = ESP32_SPI_BRIDGE_VERSION;
  next.sequence = static_cast<uint8_t>(pendingRequest.sequence + 1u);
  if (next.sequence == 0) next.sequence = 1;
  next.operation = operation;
  next.value = value;
  next.session_id = activeSession;
  next.offset = offset;
  next.length = length;
  next.crc16 = crc16CcittFalse(
      reinterpret_cast<const uint8_t*>(&next),
      sizeof(next) - sizeof(next.crc16));
  pendingRequest = next;
}

void queueNextRead() {
  const uint32_t remaining = totalSize - expectedOffset;
  const uint16_t length = static_cast<uint16_t>(
      remaining < ESP32_SPI_RP_UPDATE_DATA_SIZE
          ? remaining
          : ESP32_SPI_RP_UPDATE_DATA_SIZE);
  queueRequest(
      ESP32_SPI_RP_UPDATE_OP_READ, expectedOffset, length);
}

void clearRequest() {
  pendingRequest = {};
}

bool removeLocalUpdaterFile(const char* path) {
  return !LittleFS.exists(path) || LittleFS.remove(path);
}

bool cleanupLocalUpdaterArtifacts() {
  const bool commandRemoved = removeLocalUpdaterFile(kLocalCommandPath);
  const bool firmwareRemoved = removeLocalUpdaterFile(kLocalFirmwarePath);
  return commandRemoved && firmwareRemoved;
}

void resetTransferState() {
  usb_host_service_release_flash_quiesce();
  clearRequest();
  activeSession = 0;
  expectedOffset = 0;
  totalSize = 0;
  payloadSize = 0;
  lastResponseAtMs = 0;
  notifyStartedAtMs = 0;
  lastProgressPercent = 0xFF;
  completeAcknowledged = false;
  directTransfer = false;
  memset(expectedTransferMd5, 0, sizeof(expectedTransferMd5));
  candidatePayloadCrc32 = 0xFFFFFFFFu;
  backupImageCrc32 = 0;
  rollbackTrialArmedByTransfer = false;
  lastDirectChunkOffset = 0;
  lastDirectChunkCrc32 = 0;
  lastDirectChunkLength = 0;
  lastDirectChunkValid = false;
  memset(candidateManifestCarry, 0, sizeof(candidateManifestCarry));
  candidateManifestCarryLength = 0;
  candidateManifestMatches = 0;
  candidateManifest = {};
}

void failUpdate(uint8_t error) {
  if (Update.isRunning()) {
    (void)Update.end(false);
  }
  if (!cleanupLocalUpdaterArtifacts()) {
    error = ESP32_SPI_RP_UPDATE_ERROR_STORAGE;
  }
  if (rollbackTrialArmedByTransfer) {
    rp2040UpdateRollbackAbortTrial();
    rollbackTrialArmedByTransfer = false;
  }
  usb_host_service_release_flash_quiesce();
  lastError = error;
  lastFailedSession = activeSession;
  showFirmwareUpdateScreen(
      FirmwareUpdateTarget::Rp2040, FirmwareUpdatePhase::Failed);
  if (directTransfer) {
    clearRequest();
  } else {
    queueRequest(ESP32_SPI_RP_UPDATE_OP_FAILED, expectedOffset, 0, error);
  }
  state = UpdateState::ReportingFailure;
  notifyStartedAtMs = millis();
}

void rejectUpdateDuringRollbackTrial(uint16_t session) {
  // The candidate is still proving its boot health. Do not let a second
  // update request delete its already-armed restore command or pending record.
  activeSession = session;
  lastError = ESP32_SPI_RP_UPDATE_ERROR_STORAGE;
  lastFailedSession = session;
  showFirmwareUpdateScreen(
      FirmwareUpdateTarget::Rp2040, FirmwareUpdatePhase::Failed);
  if (directTransfer) {
    clearRequest();
  } else {
    queueRequest(
        ESP32_SPI_RP_UPDATE_OP_FAILED, 0, 0,
        ESP32_SPI_RP_UPDATE_ERROR_STORAGE);
  }
  state = UpdateState::ReportingFailure;
  notifyStartedAtMs = millis();
}

bool stage3MatchesBytes(
    uint32_t offset, const uint8_t* data, size_t length) {
  if (offset >= REFLEX_RP2040_FIRMWARE_STAGE3_SIZE) {
    return true;
  }
  const uint32_t end = offset + static_cast<uint32_t>(length);
  const uint32_t compareEnd =
      end < REFLEX_RP2040_FIRMWARE_STAGE3_SIZE
          ? end
          : REFLEX_RP2040_FIRMWARE_STAGE3_SIZE;
  const size_t compareLength =
      static_cast<size_t>(compareEnd - offset);
  const uint8_t* installed =
      reinterpret_cast<const uint8_t*>(XIP_BASE + offset);
  return memcmp(installed, data, compareLength) == 0;
}
void showTransferProgress() {
  const uint8_t percent = totalSize == 0
      ? 0
      : static_cast<uint8_t>(
            (static_cast<uint64_t>(expectedOffset) * 100u) / totalSize);
  if (percent == lastProgressPercent) return;
  lastProgressPercent = percent;
  showFirmwareUpdateProgress(
      FirmwareUpdateTarget::Rp2040,
      FirmwareUpdatePhase::Programming,
      percent);
}

bool beginUpdate(const Esp32SpiRpUpdateResponse& response, bool direct) {
  directTransfer = direct;
  if (rp2040UpdateRollbackTrialActive()) {
    rejectUpdateDuringRollbackTrial(response.session_id);
    return false;
  }
  // D2-03: the candidate's health trial needs a working ESP32 bridge. Refuse
  // before anything is staged rather than install an image that must roll
  // back; the CDC reply tells the user to repair the ESP32 first.
  const Esp32SpiRuntimeStatus spiStatus = esp32SpiRuntimeStatus();
  const uint8_t peerBlocker = esp32SpiRp2040UpdateBlocker(
      spiStatus.seen, spiStatus.packet_age_ms,
      kEsp32SpiRp2040TrialFreshPacketMaxAgeMs, spiStatus.esp32_update_trial);
  if (peerBlocker != ESP32_SPI_RP_UPDATE_ERROR_NONE) {
    activeSession = response.session_id;
    failUpdate(peerBlocker);
    return false;
  }
  const ReflexRp2040FirmwareManifest& installed =
      reflexRp2040FirmwareManifest();
  // With signatures off (modern2usb_update_policy.h) the package is the plain
  // updater BIN: no trailer, no verifier, and a package the ESP32 flags as
  // signed is refused rather than installed with its trailer as image bytes.
  constexpr bool kRequireSignature = reflex_update_policy::kRequireSignature;
  const uint32_t signedTrailerSize =
      kRequireSignature ? REFLEX_RP2040_UPDATE_SIGNATURE_TRAILER_SIZE : 0;
  const uint32_t candidatePayloadSize =
      response.total_size > signedTrailerSize
          ? response.total_size - signedTrailerSize
          : 0;
  const uint8_t requiredFlags =
      ESP32_SPI_RP_UPDATE_FLAG_MANIFEST_VALID |
      ESP32_SPI_RP_UPDATE_FLAG_CHECKSUM_READY |
      ESP32_SPI_RP_UPDATE_FLAG_STAGE3_MATCH_REQUIRED |
      (kRequireSignature ? ESP32_SPI_RP_UPDATE_FLAG_SIGNATURE_PRESENT : 0);
  const bool signatureFormatMatches =
      kRequireSignature
          ? updateSignatureVerifier().length() ==
                REFLEX_RP2040_UPDATE_SIGNATURE_SIZE
          : (response.flags & ESP32_SPI_RP_UPDATE_FLAG_SIGNATURE_PRESENT) == 0;
  if ((response.flags & requiredFlags) != requiredFlags ||
      response.session_id == 0 ||
      candidatePayloadSize <= REFLEX_RP2040_FIRMWARE_STAGE3_SIZE ||
      candidatePayloadSize > installed.maximum_image_size ||
      response.total_size > REFLEX_RP2040_UPDATE_MAX_PACKAGE_SIZE ||
      response.product != installed.product ||
      response.mcu != installed.mcu ||
      response.boot_layout != installed.boot_layout ||
      !signatureFormatMatches) {
    activeSession = response.session_id;
    failUpdate(
        candidatePayloadSize > installed.maximum_image_size ||
                response.total_size > REFLEX_RP2040_UPDATE_MAX_PACKAGE_SIZE
            ? ESP32_SPI_RP_UPDATE_ERROR_SIZE
            : !signatureFormatMatches
                ? ESP32_SPI_RP_UPDATE_ERROR_SIGNATURE
                : ESP32_SPI_RP_UPDATE_ERROR_PRODUCT);
    return false;
  }
  // The ESP32 reports the staged manifest's version; the staged bytes are
  // checked again before the install is committed. A management-serial
  // transfer (esp32Rp2040UpdateBeginDirect) carries no version, so it read as
  // 0.0.0 here and every serial update was refused with error 13 (bench,
  // 2026-11-12). Its floor is enforced on the staged manifest alone.
  if (!direct &&
      !reflex_update_policy::atLeastFloor(
          response.version_major, response.version_minor,
          response.version_patch)) {
    activeSession = response.session_id;
    failUpdate(ESP32_SPI_RP_UPDATE_ERROR_VERSION_FLOOR);
    return false;
  }

  bool anyDigestByte = false;
  for (uint8_t i = 0; i < sizeof(response.md5); ++i) {
    anyDigestByte |= response.md5[i] != 0;
  }
  if (!anyDigestByte) {
    activeSession = response.session_id;
    failUpdate(ESP32_SPI_RP_UPDATE_ERROR_CHECKSUM);
    return false;
  }
  if (!storageMigrationReady) {
    activeSession = response.session_id;
    failUpdate(ESP32_SPI_RP_UPDATE_ERROR_STORAGE);
    return false;
  }

  buzzer.stop();
  showFirmwareUpdateScreen(
      FirmwareUpdateTarget::Rp2040, FirmwareUpdatePhase::Preparing);
  if (!cleanupLocalUpdaterArtifacts()) {
    activeSession = response.session_id;
    failUpdate(ESP32_SPI_RP_UPDATE_ERROR_STORAGE);
    return false;
  }
  if (!usb_host_service_quiesce_for_flash(
          kUsbHostFlashQuiesceTimeoutMs)) {
    activeSession = response.session_id;
    failUpdate(ESP32_SPI_RP_UPDATE_ERROR_STORAGE);
    return false;
  }
  if (!rp2040UpdateRollbackPrepareBackup(&backupImageCrc32)) {
    activeSession = response.session_id;
    failUpdate(ESP32_SPI_RP_UPDATE_ERROR_STORAGE);
    return false;
  }
  // The update loop already services TinyUSB device transport before every
  // SPI chunk. Avoid Updater's extra yield after each 4096-byte filesystem
  // flush while core1 is deliberately parked for flash safety.
  Update.runAsync(true);
  if (kRequireSignature) {
    Update.installSignature(&updateSignatureHash(), &updateSignatureVerifier());
  }
  if (!Update.begin(response.total_size, U_FLASH)) {
    activeSession = response.session_id;
    failUpdate(ESP32_SPI_RP_UPDATE_ERROR_STORAGE);
    return false;
  }

  activeSession = response.session_id;
  totalSize = response.total_size;
  payloadSize = candidatePayloadSize;
  expectedOffset = 0;
  memcpy(expectedTransferMd5, response.md5, sizeof(expectedTransferMd5));
  // Arduino-Pico's signed Updater path does not evaluate setMD5(), so retain
  // a separate whole-package digest for the ESP32-to-RP2040 transfer.
  transferMd5.begin();
  candidatePayloadCrc32 = 0xFFFFFFFFu;
  memset(candidateManifestCarry, 0, sizeof(candidateManifestCarry));
  candidateManifestCarryLength = 0;
  candidateManifestMatches = 0;
  candidateManifest = {};
  lastError = ESP32_SPI_RP_UPDATE_ERROR_NONE;
  lastResponseAtMs = millis();
  lastProgressPercent = 0xFF;
  showTransferProgress();
  if (directTransfer) {
    clearRequest();
  } else {
    queueNextRead();
  }
  state = UpdateState::WaitingData;
  return true;
}

uint32_t otaCommandCrc(const OTACmdPage& page) {
  uint32_t crc = 0xFFFFFFFFu;
  const uint8_t* bytes =
      reinterpret_cast<const uint8_t*>(&page);
  for (size_t i = 0; i < offsetof(OTACmdPage, crc32); ++i) {
    crc ^= bytes[i];
    for (uint8_t bit = 0; bit < 8; ++bit) {
      crc = (crc & 1u) ? (crc >> 1) ^ 0xEDB88320u
                       : crc >> 1;
    }
  }
  return ~crc;
}

bool stagedOtaCommandValid() {
  File firmware = LittleFS.open(kLocalFirmwarePath, "r");
  const bool firmwareValid =
      firmware && firmware.size() == payloadSize;
  firmware.close();
  if (!firmwareValid) return false;

  File commandFile = LittleFS.open(_OTA_COMMAND_FILE, "r");
  OTACmdPage page{};
  const bool commandRead =
      commandFile &&
      commandFile.size() == sizeof(page) &&
      commandFile.read(
          reinterpret_cast<uint8_t*>(&page), sizeof(page)) ==
          sizeof(page);
  commandFile.close();
  if (!commandRead ||
      memcmp(page.sign, "Pico OTA", sizeof(page.sign)) != 0 ||
      page.count != 1 ||
      page.cmd[0].command != _OTA_WRITE ||
      memcmp(page.cmd[0].write.filename,
             "firmware.bin", sizeof("firmware.bin")) != 0 ||
      page.cmd[0].write.fileOffset != 0 ||
      page.cmd[0].write.fileLength != payloadSize ||
      page.cmd[0].write.flashAddress != XIP_BASE) {
    return false;
  }
  return otaCommandCrc(page) == page.crc32;
}

bool candidateManifestLooksSane(
    const ReflexRp2040FirmwareManifest& candidate) {
  return candidate.product_magic ==
             REFLEX_RP2040_FIRMWARE_PRODUCT_MAGIC &&
      candidate.schema == REFLEX_RP2040_FIRMWARE_MANIFEST_SCHEMA &&
      candidate.reserved == 0 && candidate.product != 0 &&
      candidate.mcu != 0 && candidate.boot_layout != 0 &&
      candidate.filesystem_size != 0 &&
      candidate.filesystem_size % FLASH_SECTOR_SIZE == 0 &&
      candidate.maximum_image_size > REFLEX_RP2040_FIRMWARE_STAGE3_SIZE &&
      candidate.maximum_image_size <= 2u * 1024u * 1024u;
}

void scanCandidateManifestBytes(const uint8_t* data, size_t length) {
  if (data == nullptr || length == 0 || candidateManifestMatches > 1) {
    return;
  }
  uint8_t scan[RP2040_CDC_UPDATE_MAX_CHUNK + kManifestTailSize] = {};
  memcpy(scan, candidateManifestCarry, candidateManifestCarryLength);
  memcpy(scan + candidateManifestCarryLength, data, length);
  const size_t available = candidateManifestCarryLength + length;
  if (available >= sizeof(ReflexRp2040FirmwareManifest)) {
    const size_t last =
        available - sizeof(ReflexRp2040FirmwareManifest);
    for (size_t offset = 0; offset <= last; ++offset) {
      uint32_t magic = 0;
      memcpy(&magic, scan + offset, sizeof(magic));
      if (magic != REFLEX_RP2040_FIRMWARE_MANIFEST_MAGIC) continue;
      ReflexRp2040FirmwareManifest candidate{};
      memcpy(&candidate, scan + offset, sizeof(candidate));
      if (!candidateManifestLooksSane(candidate)) continue;
      ++candidateManifestMatches;
      candidateManifest = candidate;
      if (candidateManifestMatches > 1) break;
    }
  }
  candidateManifestCarryLength = available < kManifestTailSize
      ? available : kManifestTailSize;
  memcpy(candidateManifestCarry,
         scan + available - candidateManifestCarryLength,
         candidateManifestCarryLength);
}

bool stagedPayloadManifestValid() {
  const ReflexRp2040FirmwareManifest& installed =
      reflexRp2040FirmwareManifest();
  return candidateManifestMatches == 1 &&
      candidateManifest.magic == REFLEX_RP2040_FIRMWARE_MANIFEST_MAGIC &&
      candidateManifest.product_magic ==
          REFLEX_RP2040_FIRMWARE_PRODUCT_MAGIC &&
      candidateManifest.schema == REFLEX_RP2040_FIRMWARE_MANIFEST_SCHEMA &&
      candidateManifest.product == installed.product &&
      candidateManifest.mcu == installed.mcu &&
      candidateManifest.boot_layout == installed.boot_layout &&
      candidateManifest.reserved == 0 &&
      candidateManifest.filesystem_size == installed.filesystem_size &&
      candidateManifest.maximum_image_size == installed.maximum_image_size;
}

void finishUpdate() {
  showFirmwareUpdateProgress(
      FirmwareUpdateTarget::Rp2040,
      FirmwareUpdatePhase::Verifying, 100);
  transferMd5.calculate();
  uint8_t actualTransferMd5[16] = {};
  transferMd5.getBytes(actualTransferMd5);
  uint8_t digestDifference = 0;
  for (size_t i = 0; i < sizeof(actualTransferMd5); ++i) {
    digestDifference |=
        actualTransferMd5[i] ^ expectedTransferMd5[i];
  }
  if (digestDifference != 0) {
    failUpdate(ESP32_SPI_RP_UPDATE_ERROR_CHECKSUM);
    return;
  }
  if (stagedPayloadManifestValid() &&
      !reflex_update_policy::atLeastFloor(
          candidateManifest.version_major, candidateManifest.version_minor,
          candidateManifest.version_patch)) {
    failUpdate(ESP32_SPI_RP_UPDATE_ERROR_VERSION_FLOOR);
    return;
  }
  if (!stagedPayloadManifestValid()) {
    failUpdate(ESP32_SPI_RP_UPDATE_ERROR_PRODUCT);
    return;
  }
  const uint32_t finalCandidateCrc32 = ~candidatePayloadCrc32;
  if (!rp2040UpdateRollbackArmTrial(
          payloadSize, finalCandidateCrc32, backupImageCrc32)) {
    failUpdate(ESP32_SPI_RP_UPDATE_ERROR_STORAGE);
    return;
  }
  rollbackTrialArmedByTransfer = true;
  if (!Update.end(false)) {
    failUpdate(
        Update.getError() == UPDATE_ERROR_SIGN
            ? ESP32_SPI_RP_UPDATE_ERROR_SIGNATURE
            : Update.getError() == UPDATE_ERROR_MD5
            ? ESP32_SPI_RP_UPDATE_ERROR_CHECKSUM
            : ESP32_SPI_RP_UPDATE_ERROR_STORAGE);
    return;
  }
  if (!stagedOtaCommandValid()) {
    failUpdate(ESP32_SPI_RP_UPDATE_ERROR_STORAGE);
    return;
  }
  if (directTransfer) {
    clearRequest();
  } else {
    queueRequest(ESP32_SPI_RP_UPDATE_OP_COMPLETE, totalSize, 0);
  }
  state = UpdateState::WaitingComplete;
  notifyStartedAtMs = millis();
}

bool applyUpdateBytes(
    uint32_t offset, const uint8_t* data, size_t length,
    bool finishAutomatically) {
  if (data == nullptr || length == 0 ||
      offset != expectedOffset ||
      offset + length > totalSize) {
    return false;
  }
  if (!stage3MatchesBytes(offset, data, length)) {
    failUpdate(ESP32_SPI_RP_UPDATE_ERROR_STAGE3_MISMATCH);
    return false;
  }
  if (Update.write(const_cast<uint8_t*>(data), length) != length) {
    failUpdate(ESP32_SPI_RP_UPDATE_ERROR_STORAGE);
    return false;
  }
  transferMd5.add(data, length);
  if (offset < payloadSize) {
    const uint32_t remainingPayload = payloadSize - offset;
    const uint32_t crcLength = length < remainingPayload
        ? static_cast<uint32_t>(length) : remainingPayload;
    candidatePayloadCrc32 = rp2040UpdateRollbackCrc32Update(
        candidatePayloadCrc32, data, crcLength);
    scanCandidateManifestBytes(data, crcLength);
  }
  expectedOffset += static_cast<uint32_t>(length);
  lastResponseAtMs = millis();
  showTransferProgress();
  if (expectedOffset == totalSize) {
    if (finishAutomatically) {
      finishUpdate();
    }
  } else if (!directTransfer) {
    queueNextRead();
  }
  return state != UpdateState::ReportingFailure;
}

void applyData(const Esp32SpiRpUpdateResponse& response) {
  if (response.session_id != activeSession ||
      response.sequence != pendingRequest.sequence ||
      response.offset != expectedOffset ||
      response.data_length != pendingRequest.length) {
    return;
  }
  (void)applyUpdateBytes(
      response.offset, response.data, response.data_length, true);
}
}  // namespace

bool esp32Rp2040UpdatePrepareStorage() {
  // These reads perform the one-time CRC-validated migration from the old raw
  // sectors before Updater mounts/formats the newly enlarged LittleFS range.
  storageMigrationReady =
      hidMappingProfileUpdaterStorageReady() &&
      bluetoothBondUpdaterStorageReady() &&
      modern2usbAnalogProfilesUpdaterStorageReady();
  if (storageMigrationReady) {
    // PicoOTA erases its command record at boot but intentionally leaves the
    // staged firmware file behind. Also remove partial local staging left by a
    // reset before the RP2040 accepted a complete signed package.
    storageMigrationReady = LittleFS.begin();
    if (storageMigrationReady) {
      storageMigrationReady = rp2040UpdateRollbackPrepareBootStorage();
      if (!rp2040UpdateRollbackTrialActive()) {
        storageMigrationReady =
            cleanupLocalUpdaterArtifacts() && storageMigrationReady;
        if (storageMigrationReady) {
          storageMigrationReady =
              rp2040UpdateRollbackFinalizeDirectRecovery();
        }
      }
    }
  }
  (void)reflexRp2040FirmwareManifest();
  return storageMigrationReady;
}

bool esp32Rp2040UpdateHandleResponse(
    const Esp32SpiRpUpdateResponse& response) {
  if (!validateResponse(response)) {
    return false;
  }

  if (response.status == ESP32_SPI_RP_UPDATE_STATUS_READY &&
      response.session_id != 0 &&
      response.session_id != activeSession &&
      response.session_id != lastFailedSession &&
      state == UpdateState::Idle) {
    (void)beginUpdate(response, false);
    return true;
  }

  if (response.session_id != activeSession || activeSession == 0) {
    return true;
  }

  if (state == UpdateState::WaitingData &&
      response.status == ESP32_SPI_RP_UPDATE_STATUS_DATA) {
    applyData(response);
  } else if (state == UpdateState::WaitingComplete &&
             response.status == ESP32_SPI_RP_UPDATE_STATUS_COMPLETE &&
             response.sequence == pendingRequest.sequence) {
    lastResponseAtMs = millis();
    completeAcknowledged = true;
  } else if (response.status == ESP32_SPI_RP_UPDATE_STATUS_FAILED &&
             state != UpdateState::ReportingFailure) {
    failUpdate(
        response.error != ESP32_SPI_RP_UPDATE_ERROR_NONE
            ? response.error
            : ESP32_SPI_RP_UPDATE_ERROR_READ);
  }
  return true;
}

bool esp32Rp2040UpdateBuildRequest(
    Esp32SpiRpUpdateRequest& request) {
  if (pendingRequest.magic != ESP32_SPI_RP_UPDATE_REQUEST_MAGIC) {
    return false;
  }
  request = pendingRequest;
  return true;
}

bool esp32Rp2040UpdateBeginDirect(
    uint32_t packageSize, const uint8_t md5[16]) {
  if (state != UpdateState::Idle || md5 == nullptr) {
    return false;
  }
  Esp32SpiRpUpdateResponse response{};
  const ReflexRp2040FirmwareManifest& installed =
      reflexRp2040FirmwareManifest();
  ++directSessionCounter;
  if (directSessionCounter == 0) ++directSessionCounter;
  response.session_id = directSessionCounter;
  response.total_size = packageSize;
  response.product = installed.product;
  response.mcu = installed.mcu;
  response.boot_layout = installed.boot_layout;
  response.flags =
      ESP32_SPI_RP_UPDATE_FLAG_MANIFEST_VALID |
      ESP32_SPI_RP_UPDATE_FLAG_CHECKSUM_READY |
      ESP32_SPI_RP_UPDATE_FLAG_STAGE3_MATCH_REQUIRED |
      (reflex_update_policy::kRequireSignature
           ? ESP32_SPI_RP_UPDATE_FLAG_SIGNATURE_PRESENT
           : 0);
  memcpy(response.md5, md5, sizeof(response.md5));
  return beginUpdate(response, true);
}

bool esp32Rp2040UpdateWriteDirect(
    uint32_t offset, const uint8_t* data, size_t length) {
  if (!directTransfer || state != UpdateState::WaitingData ||
      data == nullptr || length == 0 ||
      length > RP2040_CDC_UPDATE_MAX_CHUNK) {
    return false;
  }
  const uint32_t chunkCrc32 = ~rp2040UpdateRollbackCrc32Update(
      0xFFFFFFFFu, data, static_cast<uint32_t>(length));
  if (offset != expectedOffset) {
    // A serial ACK can be lost after the bytes were committed. Accept only an
    // exact replay of the immediately preceding chunk so the deployer can
    // retry without corrupting the stream or advancing the offset twice.
    const bool exactReplay = lastDirectChunkValid &&
        offset == lastDirectChunkOffset &&
        length == lastDirectChunkLength &&
        chunkCrc32 == lastDirectChunkCrc32 &&
        expectedOffset == offset + length;
    if (exactReplay) lastResponseAtMs = millis();
    return exactReplay;
  }
  if (expectedOffset == totalSize ||
      !applyUpdateBytes(offset, data, length, false)) {
    return false;
  }
  lastDirectChunkOffset = offset;
  lastDirectChunkLength = static_cast<uint16_t>(length);
  lastDirectChunkCrc32 = chunkCrc32;
  lastDirectChunkValid = true;
  return true;
}

bool esp32Rp2040UpdateFinishDirect() {
  if (!directTransfer || expectedOffset != totalSize) {
    return false;
  }
  // Make END idempotent during the bounded completion/reboot window. This
  // recovers cleanly when the first COMPLETE response was lost on serial.
  if (state == UpdateState::WaitingComplete) return true;
  if (state != UpdateState::WaitingData) return false;
  finishUpdate();
  return state == UpdateState::WaitingComplete;
}

bool esp32Rp2040UpdateAbortDirect() {
  if (!directTransfer || state == UpdateState::Idle) {
    return false;
  }
  if (Update.isRunning()) {
    (void)Update.end(false);
  }
  const bool cleaned = cleanupLocalUpdaterArtifacts();
  if (rollbackTrialArmedByTransfer) {
    rp2040UpdateRollbackAbortTrial();
    rollbackTrialArmedByTransfer = false;
  }
  resetTransferState();
  state = UpdateState::Idle;
  lastError = cleaned
      ? ESP32_SPI_RP_UPDATE_ERROR_NONE
      : ESP32_SPI_RP_UPDATE_ERROR_STORAGE;
  return cleaned;
}

bool esp32Rp2040UpdateDirectActive() {
  return directTransfer && state != UpdateState::Idle;
}

uint32_t esp32Rp2040UpdateDirectOffset() {
  return expectedOffset;
}

uint32_t esp32Rp2040UpdateDirectTotal() {
  return totalSize;
}

uint8_t esp32Rp2040UpdateLastError() {
  return lastError;
}
bool esp32Rp2040UpdateActive() {
  return state != UpdateState::Idle;
}

void esp32Rp2040UpdateTask() {
  const uint32_t now = millis();
  if (state == UpdateState::WaitingData &&
      lastResponseAtMs != 0 &&
      now - lastResponseAtMs >=
          (directTransfer ? kDirectResponseTimeoutMs
                          : kResponseTimeoutMs)) {
    failUpdate(ESP32_SPI_RP_UPDATE_ERROR_TIMEOUT);
    return;
  }
  if (state == UpdateState::WaitingComplete &&
      ((directTransfer &&
        now - notifyStartedAtMs >= kNotifyTimeoutMs) ||
       (!directTransfer &&
        (completeAcknowledged ||
         now - notifyStartedAtMs >= kNotifyTimeoutMs)))) {
    showFirmwareUpdateProgress(
        FirmwareUpdateTarget::Rp2040,
        FirmwareUpdatePhase::Complete, 100);
    delay(80);
    reboot();
  }
  if (state == UpdateState::ReportingFailure &&
      now - notifyStartedAtMs >= kNotifyTimeoutMs) {
    resetTransferState();
    state = UpdateState::Idle;
  }
}

void esp32Rp2040UpdateWriteStatus(Print& out) {
  out.print(F("RPUPDATE STATE="));
  out.print(static_cast<uint8_t>(state));
  out.print(F(" DIRECT="));
  out.print(directTransfer ? 1 : 0);
  out.print(F(" SESSION="));
  out.print(activeSession);
  out.print(F(" BYTES="));
  out.print(expectedOffset);
  out.print('/');
  out.print(totalSize);
  out.print(F(" ERROR="));
  out.print(lastError);
  rp2040UpdateRollbackWriteStatus(out);
  out.println();
}

#else

bool esp32Rp2040UpdatePrepareStorage() { return true; }
bool esp32Rp2040UpdateHandleResponse(
    const Esp32SpiRpUpdateResponse&) {
  return false;
}
bool esp32Rp2040UpdateBuildRequest(Esp32SpiRpUpdateRequest&) {
  return false;
}
bool esp32Rp2040UpdateBeginDirect(uint32_t, const uint8_t[16]) {
  return false;
}
bool esp32Rp2040UpdateWriteDirect(
    uint32_t, const uint8_t*, size_t) {
  return false;
}
bool esp32Rp2040UpdateFinishDirect() { return false; }
bool esp32Rp2040UpdateAbortDirect() { return false; }
bool esp32Rp2040UpdateDirectActive() { return false; }
uint32_t esp32Rp2040UpdateDirectOffset() { return 0; }
uint32_t esp32Rp2040UpdateDirectTotal() { return 0; }
uint8_t esp32Rp2040UpdateLastError() {
  return ESP32_SPI_RP_UPDATE_ERROR_BAD_REQUEST;
}bool esp32Rp2040UpdateActive() { return false; }
void esp32Rp2040UpdateTask() {}
void esp32Rp2040UpdateWriteStatus(Print&) {}

#endif
