#include "../product_config.h"

#include "rp2040_update_rollback.h"

#if defined(ENABLE_ESP32_RP2040_UPDATE)

#include <Arduino.h>

#include <hardware/flash.h>
#include <hardware/watchdog.h>

#include <stddef.h>
#include <string.h>

#include "firmware_support.h"
#include "rp2040_update_rollback_format.h"
#include "rp2040_update_rollback_layout.h"
#include "../input/esp32_spi/Input_Esp32Spi.h"
#include "../input/esp32_spi/esp32_spi_update_gate.h"
#include "../input/usb_host/input_usb_host_service.h"

namespace {

constexpr uint32_t kFlashQuiesceTimeoutMs = 250;
// watchdog_enable() clamps its load to 0xFFFFFF ticks at two ticks per
// microsecond (RP2040-E1), 8,388 ms. Earlier "30 s" requests were 8.4 s in
// effect. The trial deadline below is separate: the health task keeps
// feeding the watchdog until it passes.
constexpr uint32_t kRp2040WatchdogMaxMs = 0xFFFFFFu / 2000u;
constexpr uint32_t kTrialWatchdogTimeoutMs = 8000;
static_assert(kTrialWatchdogTimeoutMs <= kRp2040WatchdogMaxMs,
              "RP2040 watchdog loads above 8,388 ms are silently clamped");
constexpr uint32_t kTrialHealthDeadlineMs = 30000;
constexpr uint32_t kTrialHealthyWindowMs = 5000;
// Shared with the pre-install gate in esp32_rp2040_update.cpp.
constexpr uint32_t kTrialFreshPacketMaxAgeMs =
    kEsp32SpiRp2040TrialFreshPacketMaxAgeMs;
constexpr uint32_t kTrialHealthyPacketMinimum = 1000;
constexpr uint32_t kAcceptedResetSettleMs = 500;

alignas(4) uint8_t ioBuffer[FLASH_SECTOR_SIZE];
bool earlyWatchdogArmed = false;
bool trialActive = false;
bool settingsReady = false;
bool trialStorageError = false;
uint32_t trialStartedAtMs = 0;
bool healthWindowActive = false;
uint32_t healthWindowStartedAtMs = 0;
uint32_t healthWindowStartPackets = 0;
bool directRecoveryOverrideActive = false;
bool trialIntentionalResetPending = false;
bool acceptedResetPending = false;
uint32_t acceptedResetRequestedAtMs = 0;

uint32_t flashCrc(uint32_t offset, uint32_t length);

bool recoveryOverrideValid(uint8_t slot) {
  const uint32_t offset = slot == 0
      ? MODERN2USB_RP2040_RECOVERY_META_A_OFFSET
      : MODERN2USB_RP2040_RECOVERY_META_B_OFFSET;
  const Modern2UsbRp2040RecoveryOverride& override =
      *reinterpret_cast<const Modern2UsbRp2040RecoveryOverride*>(
          XIP_BASE + offset);
  return override.magic == MODERN2USB_RP2040_RECOVERY_OVERRIDE_MAGIC &&
      override.schema == MODERN2USB_RP2040_RECOVERY_OVERRIDE_SCHEMA &&
      override.marker == MODERN2USB_RP2040_RECOVERY_OVERRIDE_MARKER &&
      override.product == MODERN2USB_RP2040_RECOVERY_PRODUCT_MODERN2USB &&
      override.mcu == MODERN2USB_RP2040_RECOVERY_MCU_RP2040 &&
      override.boot_layout ==
          MODERN2USB_RP2040_RECOVERY_BOOT_LAYOUT_STAGE3_V2 &&
      override.reserved[0] == 0 && override.reserved[1] == 0 &&
      override.reserved[2] == 0 &&
      override.primary_size > 12u * 1024u &&
      override.primary_size <= MODERN2USB_RP2040_PRIMARY_SLOT_SIZE &&
      override.record_crc32 == ~rp2040UpdateRollbackCrc32Update(
          0xFFFFFFFFu, reinterpret_cast<const uint8_t*>(&override),
          offsetof(Modern2UsbRp2040RecoveryOverride, record_crc32)) &&
      flashCrc(MODERN2USB_RP2040_PRIMARY_SLOT_OFFSET,
               override.primary_size) == override.primary_crc32;
}

bool recoveryOverridePresent() {
  return recoveryOverrideValid(0) || recoveryOverrideValid(1);
}

const Modern2UsbRp2040RollbackRecord* recordAt(uint8_t slot) {
  const uint32_t offset = slot == 0
      ? MODERN2USB_RP2040_ROLLBACK_META_A_OFFSET
      : MODERN2USB_RP2040_ROLLBACK_META_B_OFFSET;
  return reinterpret_cast<const Modern2UsbRp2040RollbackRecord*>(
      XIP_BASE + offset);
}

bool generationNewer(uint32_t candidate, uint32_t current) {
  return static_cast<int32_t>(candidate - current) > 0;
}

uint32_t recordCrc(const Modern2UsbRp2040RollbackRecord& record) {
  return ~rp2040UpdateRollbackCrc32Update(
      0xFFFFFFFFu, reinterpret_cast<const uint8_t*>(&record),
      offsetof(Modern2UsbRp2040RollbackRecord, record_crc32));
}

bool recordValid(const Modern2UsbRp2040RollbackRecord& record) {
  if (record.magic != MODERN2USB_RP2040_ROLLBACK_RECORD_MAGIC ||
      record.schema != MODERN2USB_RP2040_ROLLBACK_RECORD_SCHEMA ||
      record.state > MODERN2USB_RP2040_ROLLBACK_STATE_BOOTED ||
      record.record_crc32 != recordCrc(record)) {
    return false;
  }
  if (record.state == MODERN2USB_RP2040_ROLLBACK_STATE_NONE) {
    return record.reserved == 0 ||
        record.reserved == MODERN2USB_RP2040_ROLLBACK_NOTICE_RECOVERED;
  }
  if (record.reserved != 0) return false;
  return record.candidate_size > 12u * 1024u &&
      record.candidate_size <= MODERN2USB_RP2040_PRIMARY_SLOT_SIZE &&
      record.candidate_crc32 != 0 && record.backup_crc32 != 0;
}

bool readLatestRecord(
    Modern2UsbRp2040RollbackRecord& record,
    uint8_t* activeSlot = nullptr) {
  const Modern2UsbRp2040RollbackRecord first = *recordAt(0);
  const Modern2UsbRp2040RollbackRecord second = *recordAt(1);
  const bool firstValid = recordValid(first);
  const bool secondValid = recordValid(second);
  if (!firstValid && !secondValid) return false;
  uint8_t selected = 0;
  if (!firstValid ||
      (secondValid && generationNewer(second.generation, first.generation))) {
    selected = 1;
  }
  record = selected == 0 ? first : second;
  if (activeSlot) *activeSlot = selected;
  return true;
}

void programRecordSector(
    uint32_t offset, const uint8_t* data, uint32_t length) {
  noInterrupts();
  rp2040.idleOtherCore();
  flash_range_erase(offset, FLASH_SECTOR_SIZE);
  if (length != 0) flash_range_program(offset, data, length);
  rp2040.resumeOtherCore();
  interrupts();
}

bool eraseRecordSlot(uint8_t slot) {
  const uint32_t offset = slot == 0
      ? MODERN2USB_RP2040_ROLLBACK_META_A_OFFSET
      : MODERN2USB_RP2040_ROLLBACK_META_B_OFFSET;
  programRecordSector(offset, nullptr, 0);
  return !recordValid(*recordAt(slot));
}

bool eraseRecoveryOverrideSlot(uint8_t slot) {
  const uint32_t offset = slot == 0
      ? MODERN2USB_RP2040_RECOVERY_META_A_OFFSET
      : MODERN2USB_RP2040_RECOVERY_META_B_OFFSET;
  programRecordSector(offset, nullptr, 0);
  return !recoveryOverrideValid(slot);
}

bool writeRecord(
    uint8_t state, uint32_t candidateSize = 0,
    uint32_t candidateCrc = 0, uint32_t backupCrc = 0) {
  Modern2UsbRp2040RollbackRecord current{};
  uint8_t currentSlot = 0;
  const bool haveCurrent = readLatestRecord(current, &currentSlot);
  const uint8_t targetSlot = haveCurrent ? (currentSlot ^ 1u) : 0;
  Modern2UsbRp2040RollbackRecord next{};
  next.magic = MODERN2USB_RP2040_ROLLBACK_RECORD_MAGIC;
  next.schema = MODERN2USB_RP2040_ROLLBACK_RECORD_SCHEMA;
  next.state = state;
  next.generation = haveCurrent ? current.generation + 1u : 1u;
  if (state != MODERN2USB_RP2040_ROLLBACK_STATE_NONE ||
      (candidateSize != 0 && candidateCrc != 0)) {
    next.candidate_size = candidateSize;
    next.candidate_crc32 = candidateCrc;
    if (state != MODERN2USB_RP2040_ROLLBACK_STATE_NONE) {
      next.backup_crc32 = backupCrc;
    }
  }
  next.record_crc32 = recordCrc(next);

  memset(ioBuffer, 0xFF, FLASH_PAGE_SIZE);
  memcpy(ioBuffer, &next, sizeof(next));
  const uint32_t offset = targetSlot == 0
      ? MODERN2USB_RP2040_ROLLBACK_META_A_OFFSET
      : MODERN2USB_RP2040_ROLLBACK_META_B_OFFSET;
  programRecordSector(offset, ioBuffer, FLASH_PAGE_SIZE);

  Modern2UsbRp2040RollbackRecord verify{};
  uint8_t verifySlot = 0;
  if (!readLatestRecord(verify, &verifySlot) ||
      verifySlot != targetSlot ||
      memcmp(&verify, &next, sizeof(next)) != 0) {
    return false;
  }
  // The None tombstone is already durable. Retiring the older active state
  // afterward cannot turn a power loss into an unconfirmed candidate boot.
  if (state == MODERN2USB_RP2040_ROLLBACK_STATE_NONE && haveCurrent) {
    return eraseRecordSlot(currentSlot);
  }
  return true;
}

uint32_t flashCrc(uint32_t offset, uint32_t length) {
  uint32_t crc = 0xFFFFFFFFu;
  const uint8_t* source = reinterpret_cast<const uint8_t*>(XIP_BASE + offset);
  while (length != 0) {
    const uint32_t chunk = length < FLASH_SECTOR_SIZE
        ? length : FLASH_SECTOR_SIZE;
    crc = rp2040UpdateRollbackCrc32Update(crc, source, chunk);
    source += chunk;
    length -= chunk;
    if (earlyWatchdogArmed) watchdog_update();
  }
  return ~crc;
}

void clearTrialRuntimeState() {
  trialActive = false;
  settingsReady = false;
  trialStorageError = false;
  healthWindowActive = false;
  healthWindowStartedAtMs = 0;
  healthWindowStartPackets = 0;
  trialIntentionalResetPending = false;
}

void disableTrialWatchdog() {
  if (earlyWatchdogArmed) watchdog_disable();
  earlyWatchdogArmed = false;
}

// Past the health deadline nothing may feed the trial watchdog, so its reset
// hands the failed candidate to stage 3.
bool trialMayFeedWatchdog() {
  return static_cast<uint32_t>(millis() - trialStartedAtMs) <
      kTrialHealthDeadlineMs;
}

}  // namespace

uint32_t rp2040UpdateRollbackCrc32Update(
    uint32_t crc, const uint8_t* data, uint32_t length) {
  for (uint32_t i = 0; i < length; ++i) {
    crc ^= data[i];
    for (uint8_t bit = 0; bit < 8; ++bit) {
      crc = (crc & 1u) ? (crc >> 1) ^ 0xEDB88320u : crc >> 1;
    }
  }
  return crc;
}

void rp2040UpdateRollbackEarlyBoot() {
  Modern2UsbRp2040RollbackRecord record{};
  if (!readLatestRecord(record) ||
      record.state != MODERN2USB_RP2040_ROLLBACK_STATE_BOOTED) {
    return;
  }
  watchdog_enable(kTrialWatchdogTimeoutMs, true);
  watchdog_update();
  earlyWatchdogArmed = true;
}

bool rp2040UpdateRollbackPrepareBackup(uint32_t* backupCrc) {
  uint32_t crc = 0xFFFFFFFFu;
  for (uint32_t offset = 0;
       offset < MODERN2USB_RP2040_PRIMARY_SLOT_SIZE;
       offset += FLASH_SECTOR_SIZE) {
    const uint8_t* source = reinterpret_cast<const uint8_t*>(
        XIP_BASE + MODERN2USB_RP2040_PRIMARY_SLOT_OFFSET + offset);
    memcpy(ioBuffer, source, sizeof(ioBuffer));
    crc = rp2040UpdateRollbackCrc32Update(
        crc, ioBuffer, sizeof(ioBuffer));
    programRecordSector(
        MODERN2USB_RP2040_BACKUP_SLOT_OFFSET + offset,
        ioBuffer, sizeof(ioBuffer));
    if (memcmp(
            reinterpret_cast<const uint8_t*>(
                XIP_BASE + MODERN2USB_RP2040_BACKUP_SLOT_OFFSET + offset),
            ioBuffer, sizeof(ioBuffer)) != 0) {
      return false;
    }
    // A normal update arrives while the four-second runtime watchdog is
    // active but before earlyWatchdogArmed denotes a rollback trial. Copying
    // the complete 640 KiB slot takes much longer than that on real flash, so
    // feed the currently active watchdog after every verified sector. The old
    // trial-only condition reset the RP2040 before it could issue its first
    // SPI read request to the ESP32.
    watchdog_update();
    yield();
  }
  const uint32_t finalCrc = ~crc;
  if (finalCrc == 0 ||
      flashCrc(MODERN2USB_RP2040_BACKUP_SLOT_OFFSET,
               MODERN2USB_RP2040_BACKUP_SLOT_SIZE) != finalCrc) {
    return false;
  }
  if (backupCrc) *backupCrc = finalCrc;
  return true;
}

bool rp2040UpdateRollbackArmTrial(
    uint32_t candidateSize, uint32_t candidateCrc,
    uint32_t backupCrc) {
  if (candidateSize <= 12u * 1024u ||
      candidateSize > MODERN2USB_RP2040_PRIMARY_SLOT_SIZE ||
      candidateCrc == 0 || backupCrc == 0) {
    return false;
  }
  return writeRecord(
      MODERN2USB_RP2040_ROLLBACK_STATE_PENDING,
      candidateSize, candidateCrc, backupCrc);
}

void rp2040UpdateRollbackAbortTrial() {
  Modern2UsbRp2040RollbackRecord record{};
  if (readLatestRecord(record) &&
      record.state == MODERN2USB_RP2040_ROLLBACK_STATE_PENDING) {
    (void)writeRecord(MODERN2USB_RP2040_ROLLBACK_STATE_NONE);
  }
  clearTrialRuntimeState();
  disableTrialWatchdog();
}

bool rp2040UpdateRollbackPrepareBootStorage() {
  if (recoveryOverridePresent()) {
    clearTrialRuntimeState();
    disableTrialWatchdog();
    directRecoveryOverrideActive = true;
    return true;
  }
  directRecoveryOverrideActive = false;
  Modern2UsbRp2040RollbackRecord record{};
  if (!readLatestRecord(record) ||
      record.state == MODERN2USB_RP2040_ROLLBACK_STATE_NONE) {
    clearTrialRuntimeState();
    disableTrialWatchdog();
    return true;
  }

  // stage3-v2 is the only code allowed to advance Pending/Installed or restore
  // Booted. Reaching the app in either earlier state is never healthy.
  trialActive = true;
  settingsReady = false;
  healthWindowActive = false;
  healthWindowStartedAtMs = 0;
  healthWindowStartPackets = 0;
  trialStorageError =
      record.state != MODERN2USB_RP2040_ROLLBACK_STATE_BOOTED ||
      flashCrc(MODERN2USB_RP2040_PRIMARY_SLOT_OFFSET,
               record.candidate_size) != record.candidate_crc32 ||
      flashCrc(MODERN2USB_RP2040_BACKUP_SLOT_OFFSET,
               MODERN2USB_RP2040_BACKUP_SLOT_SIZE) != record.backup_crc32;
  if (!earlyWatchdogArmed) {
    watchdog_enable(kTrialWatchdogTimeoutMs, true);
    earlyWatchdogArmed = true;
  }
  watchdog_update();
  trialStartedAtMs = trialStorageError
      ? millis() - kTrialHealthDeadlineMs : millis();
  return !trialStorageError;
}

bool rp2040UpdateRollbackFinalizeDirectRecovery() {
  if (!directRecoveryOverrideActive) return true;
  // OTA files have already been removed by the caller. Erasing either marker
  // first is safe: a reset before both sectors retire leaves the other copy to
  // force the recovered application again, never the stale rollback record.
  // Retire stale rollback state first while both recovery markers still force
  // the validated direct image. Only then may the marker copies be erased.
  const bool rollbackAErased = eraseRecordSlot(0);
  const bool rollbackBErased = eraseRecordSlot(1);
  if (!rollbackAErased || !rollbackBErased) return false;
  const bool markerAErased = eraseRecoveryOverrideSlot(0);
  const bool markerBErased = eraseRecoveryOverrideSlot(1);
  const bool retired = markerAErased && markerBErased &&
      !recoveryOverridePresent();
  if (retired) directRecoveryOverrideActive = false;
  return retired;
}

bool rp2040UpdateRollbackTrialActive() { return trialActive; }

bool rp2040UpdateRollbackDeferIntentionalReset() {
  if (!trialActive) return false;
  // Output AUTO and other normal boot paths may request a reboot before the
  // five-second candidate health window closes. Preserve that intent without
  // letting stage3 mistake the deliberate reset for a failed candidate.
  trialIntentionalResetPending = true;
  if (trialMayFeedWatchdog()) watchdog_update();
  return true;
}

bool rp2040UpdateRollbackTrialOwnsWatchdog() {
  return trialActive || earlyWatchdogArmed;
}

namespace {

bool rp2040RecordNoticePending() {
  Modern2UsbRp2040RollbackRecord record{};
  return readLatestRecord(record) &&
      record.state == MODERN2USB_RP2040_ROLLBACK_STATE_NONE &&
      record.reserved == MODERN2USB_RP2040_ROLLBACK_NOTICE_RECOVERED;
}

}  // namespace

// Either processor's automatic rollback raises the same OLED notice. The
// ESP32 keeps its own record durable until this acknowledgement reaches it.
bool rp2040UpdateRollbackNoticePending() {
  return rp2040RecordNoticePending() || esp32SpiEsp32RollbackNoticePending();
}

bool rp2040UpdateRollbackAcknowledgeNotice() {
  esp32SpiAcknowledgeEsp32RollbackNotice();
  if (!rp2040RecordNoticePending()) return true;
  if (!usb_host_service_quiesce_for_flash(kFlashQuiesceTimeoutMs)) {
    return false;
  }
  const bool acknowledged = writeRecord(MODERN2USB_RP2040_ROLLBACK_STATE_NONE);
  usb_host_service_release_flash_quiesce();
  return acknowledged && !rp2040RecordNoticePending();
}

void rp2040UpdateRollbackMarkSettingsReady() {
  if (trialActive) settingsReady = true;
}

void rp2040UpdateRollbackHealthTask() {
  if (!trialActive) return;
  const uint32_t elapsed = millis() - trialStartedAtMs;
  if (elapsed < kTrialHealthDeadlineMs) {
#if defined(MODERN2USB_ROLLBACK_TEST_FORCE_UNHEALTHY)
  // Destructive-test candidate: stage3 must restore the known-good backup.
  return;
#endif
    watchdog_update();
  } else {
    // Booted remains durable; this reset is restored by stage3 before the
    // candidate can execute a second time.
    return;
  }
  const Esp32SpiRuntimeStatus spiStatus = esp32SpiRuntimeStatus();
  // READY is the ESP32 slave-DMA handshake and legitimately deasserts
  // between transactions. Fresh CRC-valid packet progress proves sustained
  // link health without sampling that momentary GPIO at a lucky instant.
  const bool healthySample =
      settingsReady && !trialStorageError &&
      spiStatus.seen &&
      spiStatus.packet_age_ms <= kTrialFreshPacketMaxAgeMs;
  if (!healthySample) {
    healthWindowActive = false;
    return;
  }
  if (!healthWindowActive) {
    healthWindowActive = true;
    healthWindowStartedAtMs = millis();
    healthWindowStartPackets = spiStatus.valid_packets;
    return;
  }
  if (static_cast<uint32_t>(millis() - healthWindowStartedAtMs) <
          kTrialHealthyWindowMs ||
      static_cast<uint32_t>(
          spiStatus.valid_packets - healthWindowStartPackets) <
          kTrialHealthyPacketMinimum) {
    return;
  }

  if (!usb_host_service_quiesce_for_flash(kFlashQuiesceTimeoutMs)) return;
  Modern2UsbRp2040RollbackRecord accepted{};
  const bool haveAccepted = readLatestRecord(accepted) &&
      accepted.state == MODERN2USB_RP2040_ROLLBACK_STATE_BOOTED;
  const bool tombstoned = haveAccepted && writeRecord(
      MODERN2USB_RP2040_ROLLBACK_STATE_NONE,
      accepted.candidate_size,
      accepted.candidate_crc32);
  usb_host_service_release_flash_quiesce();
  if (!tombstoned) return;

  const bool rebootAfterAcceptance = trialIntentionalResetPending;
  clearTrialRuntimeState();
  disableTrialWatchdog();
  if (rebootAfterAcceptance) {
    // Do not reset directly from the flash-commit call stack. Give core1,
    // TinyUSB, and both management serial paths a bounded interval to resume
    // after the durable tombstone before replaying the normal boot request.
    acceptedResetPending = true;
    acceptedResetRequestedAtMs = millis();
    return;
  }
#if defined(ENABLE_INPUT_USB) && defined(DEFER_USB_INPUT_HOST_START)
  usb_host_service_request_start();
#endif
}

void rp2040UpdateRollbackDeferredResetTask() {
  if (!acceptedResetPending ||
      static_cast<uint32_t>(millis() - acceptedResetRequestedAtMs) <
          kAcceptedResetSettleMs) {
    return;
  }
  // If configuration persistence temporarily blocks reboot(), retain the
  // request and retry only after another full settle interval.
  acceptedResetRequestedAtMs = millis();
  reboot();
}

Rp2040UpdateRollbackSnapshot rp2040UpdateRollbackSnapshot() {
  Modern2UsbRp2040RollbackRecord record{};
  const bool haveRecord = readLatestRecord(record);
  Rp2040UpdateRollbackSnapshot snapshot{};
  if (directRecoveryOverrideActive) {
    snapshot.state = RP2040_ROLLBACK_DIAG_DIRECT_RECOVERY;
  } else if (trialActive) {
    snapshot.state = RP2040_ROLLBACK_DIAG_TRIAL;
  } else if (haveRecord &&
             record.state == MODERN2USB_RP2040_ROLLBACK_STATE_NONE &&
             record.reserved == MODERN2USB_RP2040_ROLLBACK_NOTICE_RECOVERED) {
    snapshot.state = RP2040_ROLLBACK_DIAG_RECOVERED;
  } else if (!haveRecord ||
             record.state == MODERN2USB_RP2040_ROLLBACK_STATE_NONE) {
    snapshot.state = RP2040_ROLLBACK_DIAG_IDLE;
  } else {
    snapshot.state = RP2040_ROLLBACK_DIAG_IN_PROGRESS;
  }
  snapshot.notice_pending = rp2040UpdateRollbackNoticePending();
  snapshot.storage_error = trialStorageError;
  snapshot.accept_gen = haveRecord ? record.generation : 0;
  if (haveRecord && record.state == MODERN2USB_RP2040_ROLLBACK_STATE_NONE) {
    snapshot.accept_size = record.candidate_size;
    snapshot.accept_crc = record.candidate_crc32;
  }
  return snapshot;
}

void rp2040UpdateRollbackWriteStatus(Print& out) {
  Modern2UsbRp2040RollbackRecord record{};
  const bool haveRecord = readLatestRecord(record);
  const Esp32SpiRuntimeStatus spiStatus = esp32SpiRuntimeStatus();
  const uint32_t trialElapsedMs =
      trialActive ? millis() - trialStartedAtMs : 0;
  const uint32_t healthWindowElapsedMs = healthWindowActive
      ? millis() - healthWindowStartedAtMs : 0;
  const uint32_t healthWindowPackets = healthWindowActive
      ? spiStatus.valid_packets - healthWindowStartPackets : 0;
  out.print(F(" ROLLBACK="));
  if (directRecoveryOverrideActive) {
    out.print(F("DIRECT_RECOVERY"));
  } else if (trialActive) {
    out.print(F("TRIAL"));
  } else if (haveRecord &&
             record.state == MODERN2USB_RP2040_ROLLBACK_STATE_NONE &&
             record.reserved == MODERN2USB_RP2040_ROLLBACK_NOTICE_RECOVERED) {
    out.print(F("RECOVERED"));
  } else if (!haveRecord ||
             record.state == MODERN2USB_RP2040_ROLLBACK_STATE_NONE) {
    out.print(F("IDLE"));
  } else if (record.state == MODERN2USB_RP2040_ROLLBACK_STATE_PENDING) {
    out.print(F("PENDING"));
  } else if (record.state == MODERN2USB_RP2040_ROLLBACK_STATE_INSTALLED) {
    out.print(F("INSTALLED"));
  } else {
    out.print(F("BOOTED"));
  }
  out.print(F(" SETTINGS="));
  out.print(settingsReady ? 1 : 0);
  out.print(F(" STORAGE_ERROR="));
  out.print(trialStorageError ? 1 : 0);
  out.print(F(" WATCHDOG="));
  out.print(earlyWatchdogArmed ? 1 : 0);
  out.print(F(" HEALTH_WINDOW="));
  out.print(healthWindowActive ? 1 : 0);
  out.print(F(" TRIAL_MS="));
  out.print(trialElapsedMs);
  out.print(F(" WINDOW_MS="));
  out.print(healthWindowElapsedMs);
  out.print(F(" PACKETS="));
  out.print(spiStatus.valid_packets);
  out.print(F(" PACKET_DELTA="));
  out.print(healthWindowPackets);
  out.print(F(" PACKET_AGE="));
  out.print(spiStatus.packet_age_ms);
  out.print(F(" SPI_READY="));
  out.print(spiStatus.ready ? 1 : 0);
  out.print(F(" SPI_SEEN="));
  out.print(spiStatus.seen ? 1 : 0);
  out.print(F(" RESET_DEFERRED="));
  out.print((trialIntentionalResetPending || acceptedResetPending) ? 1 : 0);
  out.print(F(" RESET_ACCEPT_PENDING="));
  out.print(acceptedResetPending ? 1 : 0);
  out.print(F(" RESET_WAIT_MS="));
  out.print(acceptedResetPending ? millis() - acceptedResetRequestedAtMs : 0);
  out.print(F(" NOTICE="));
  out.print(rp2040UpdateRollbackNoticePending() ? 1 : 0);
  out.print(F(" ESP_NOTICE="));
  out.print(spiStatus.esp32_rollback_notice ? 1 : 0);
  out.print(F(" ACCEPT_GEN="));
  out.print(haveRecord ? record.generation : 0);
  out.print(F(" ACCEPT_SIZE="));
  out.print(haveRecord &&
                record.state == MODERN2USB_RP2040_ROLLBACK_STATE_NONE
            ? record.candidate_size : 0);
  out.print(F(" ACCEPT_CRC="));
  out.print(haveRecord &&
                record.state == MODERN2USB_RP2040_ROLLBACK_STATE_NONE
            ? record.candidate_crc32 : 0,
            HEX);
}

#else

uint32_t rp2040UpdateRollbackCrc32Update(
    uint32_t crc, const uint8_t* data, uint32_t length) {
  (void)data;
  (void)length;
  return crc;
}
void rp2040UpdateRollbackEarlyBoot() {}
bool rp2040UpdateRollbackPrepareBackup(uint32_t*) { return false; }
bool rp2040UpdateRollbackArmTrial(uint32_t, uint32_t, uint32_t) {
  return false;
}
void rp2040UpdateRollbackAbortTrial() {}
bool rp2040UpdateRollbackPrepareBootStorage() { return true; }
bool rp2040UpdateRollbackFinalizeDirectRecovery() { return true; }
bool rp2040UpdateRollbackNoticePending() { return false; }
bool rp2040UpdateRollbackAcknowledgeNotice() { return true; }
Rp2040UpdateRollbackSnapshot rp2040UpdateRollbackSnapshot() { return {}; }
bool rp2040UpdateRollbackTrialActive() { return false; }
bool rp2040UpdateRollbackDeferIntentionalReset() { return false; }
bool rp2040UpdateRollbackTrialOwnsWatchdog() { return false; }
void rp2040UpdateRollbackMarkSettingsReady() {}
void rp2040UpdateRollbackHealthTask() {}
void rp2040UpdateRollbackDeferredResetTask() {}
void rp2040UpdateRollbackWriteStatus(Print&) {}

#endif
