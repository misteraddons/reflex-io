// SPDX-License-Identifier: LGPL-2.1-or-later
/*
 * MODERN2USB RP2040 stage3-v2.
 *
 * Derived from Earle F. Philhower III's Arduino-Pico PicoOTA stage3 under
 * LGPL-2.1-or-later. This modified source keeps its LittleFS command format
 * while adding the Reflex project-owned raw-flash rollback state machine.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <hardware/flash.h>
#include <hardware/irq.h>
#include <hardware/structs/scb.h>
#include <hardware/sync.h>
#include <hardware/watchdog.h>
#include <pico/runtime_init.h>
#include <pico/time.h>

#include "ota_lfs.h"
#include "rp2040_update_rollback_format.h"

#define STAGE3_FLASH_SECTOR_SIZE 4096u
#define STAGE3_FLASH_PAGE_SIZE 256u
#define STAGE3_MIN_CANDIDATE_SIZE (12u * 1024u)

uint8_t **__FS_START__ =
    (uint8_t **)(XIP_BASE + 0x3000u - 0x10u + 0x0u);
uint8_t **__FS_END__ =
    (uint8_t **)(XIP_BASE + 0x3000u - 0x10u + 0x4u);

extern OTACmdPage _ota_cmd;
extern uint8_t _flash_buff[STAGE3_FLASH_SECTOR_SIZE];
static uint32_t ota_command_block;
#define rollback_buffer _flash_buff

static uint32_t flash_crc(uint32_t offset, uint32_t length);

static uint32_t crc32_update(
    uint32_t crc, const uint8_t *data, uint32_t length) {
  for (uint32_t i = 0; i < length; ++i) {
    crc ^= data[i];
    for (uint8_t bit = 0; bit < 8; ++bit) {
      crc = (crc & 1u) ? (crc >> 1) ^ 0xEDB88320u : crc >> 1;
    }
  }
  return crc;
}

static uint32_t record_crc(const Modern2UsbRp2040RollbackRecord *record) {
  return ~crc32_update(
      0xFFFFFFFFu, (const uint8_t *)record,
      offsetof(Modern2UsbRp2040RollbackRecord, record_crc32));
}

static bool recovery_override_valid(uint8_t slot) {
  const uint32_t offset = slot == 0u
      ? MODERN2USB_RP2040_RECOVERY_META_A_OFFSET
      : MODERN2USB_RP2040_RECOVERY_META_B_OFFSET;
  const Modern2UsbRp2040RecoveryOverride *override =
      (const Modern2UsbRp2040RecoveryOverride *)(XIP_BASE + offset);
  return override->magic == MODERN2USB_RP2040_RECOVERY_OVERRIDE_MAGIC &&
      override->schema == MODERN2USB_RP2040_RECOVERY_OVERRIDE_SCHEMA &&
      override->marker == MODERN2USB_RP2040_RECOVERY_OVERRIDE_MARKER &&
      override->product == MODERN2USB_RP2040_RECOVERY_PRODUCT_MODERN2USB &&
      override->mcu == MODERN2USB_RP2040_RECOVERY_MCU_RP2040 &&
      override->boot_layout ==
          MODERN2USB_RP2040_RECOVERY_BOOT_LAYOUT_STAGE3_V2 &&
      override->reserved[0] == 0u && override->reserved[1] == 0u &&
      override->reserved[2] == 0u &&
      override->primary_size > STAGE3_MIN_CANDIDATE_SIZE &&
      override->primary_size <= MODERN2USB_RP2040_PRIMARY_SLOT_SIZE &&
      override->record_crc32 == ~crc32_update(
          0xFFFFFFFFu, (const uint8_t *)override,
          offsetof(Modern2UsbRp2040RecoveryOverride, record_crc32)) &&
      flash_crc(MODERN2USB_RP2040_PRIMARY_SLOT_OFFSET,
                override->primary_size) == override->primary_crc32;
}

static const Modern2UsbRp2040RollbackRecord *record_at(uint8_t slot) {
  const uint32_t offset = slot == 0u
      ? MODERN2USB_RP2040_ROLLBACK_META_A_OFFSET
      : MODERN2USB_RP2040_ROLLBACK_META_B_OFFSET;
  return (const Modern2UsbRp2040RollbackRecord *)(XIP_BASE + offset);
}

static bool generation_newer(uint32_t candidate, uint32_t current) {
  return (int32_t)(candidate - current) > 0;
}

static bool record_valid(const Modern2UsbRp2040RollbackRecord *record) {
  if (record->magic != MODERN2USB_RP2040_ROLLBACK_RECORD_MAGIC ||
      record->schema != MODERN2USB_RP2040_ROLLBACK_RECORD_SCHEMA ||
      record->state > MODERN2USB_RP2040_ROLLBACK_STATE_BOOTED ||
      record->record_crc32 != record_crc(record)) {
    return false;
  }
  if (record->state == MODERN2USB_RP2040_ROLLBACK_STATE_NONE) {
    return true;
  }
  return record->candidate_size > STAGE3_MIN_CANDIDATE_SIZE &&
      record->candidate_size <= MODERN2USB_RP2040_PRIMARY_SLOT_SIZE &&
      record->candidate_crc32 != 0u && record->backup_crc32 != 0u;
}

static bool read_latest_record(
    Modern2UsbRp2040RollbackRecord *record, uint8_t *active_slot) {
  const Modern2UsbRp2040RollbackRecord first = *record_at(0);
  const Modern2UsbRp2040RollbackRecord second = *record_at(1);
  const bool first_valid = record_valid(&first);
  const bool second_valid = record_valid(&second);
  if (!first_valid && !second_valid) return false;
  uint8_t selected = 0;
  if (!first_valid ||
      (second_valid && generation_newer(second.generation, first.generation))) {
    selected = 1;
  }
  *record = selected == 0 ? first : second;
  if (active_slot != NULL) *active_slot = selected;
  return true;
}

static void program_sector(
    uint32_t offset, const uint8_t *data, uint32_t length) {
  const uint32_t interrupt_state = save_and_disable_interrupts();
  flash_range_erase(offset, STAGE3_FLASH_SECTOR_SIZE);
  flash_range_program(offset, data, length);
  restore_interrupts(interrupt_state);
}

static bool erase_record_slot(uint8_t slot) {
  const uint32_t offset = slot == 0u
      ? MODERN2USB_RP2040_ROLLBACK_META_A_OFFSET
      : MODERN2USB_RP2040_ROLLBACK_META_B_OFFSET;
  const uint32_t interrupt_state = save_and_disable_interrupts();
  flash_range_erase(offset, STAGE3_FLASH_SECTOR_SIZE);
  restore_interrupts(interrupt_state);
  return !record_valid(record_at(slot));
}

static bool write_state(
    uint8_t state, const Modern2UsbRp2040RollbackRecord *values) {
  Modern2UsbRp2040RollbackRecord current;
  uint8_t current_slot = 0;
  const bool have_current = read_latest_record(&current, &current_slot);
  const uint8_t target_slot = have_current ? (current_slot ^ 1u) : 0u;
  Modern2UsbRp2040RollbackRecord next;
  memset(&next, 0, sizeof(next));
  next.magic = MODERN2USB_RP2040_ROLLBACK_RECORD_MAGIC;
  next.schema = MODERN2USB_RP2040_ROLLBACK_RECORD_SCHEMA;
  next.state = state;
  next.generation = have_current ? current.generation + 1u : 1u;
  if (state == MODERN2USB_RP2040_ROLLBACK_STATE_NONE && values != NULL) {
    next.reserved = MODERN2USB_RP2040_ROLLBACK_NOTICE_RECOVERED;
  } else if (state != MODERN2USB_RP2040_ROLLBACK_STATE_NONE && values != NULL) {
    next.candidate_size = values->candidate_size;
    next.candidate_crc32 = values->candidate_crc32;
    next.backup_crc32 = values->backup_crc32;
  }
  next.record_crc32 = record_crc(&next);

  memset(rollback_buffer, 0xFF, STAGE3_FLASH_PAGE_SIZE);
  memcpy(rollback_buffer, &next, sizeof(next));
  const uint32_t target_offset = target_slot == 0u
      ? MODERN2USB_RP2040_ROLLBACK_META_A_OFFSET
      : MODERN2USB_RP2040_ROLLBACK_META_B_OFFSET;
  program_sector(target_offset, rollback_buffer, STAGE3_FLASH_PAGE_SIZE);

  Modern2UsbRp2040RollbackRecord verify;
  uint8_t verify_slot = 0;
  if (!read_latest_record(&verify, &verify_slot) ||
      verify_slot != target_slot ||
      memcmp(&verify, &next, sizeof(next)) != 0) {
    return false;
  }

  // A durable None is the commit point. Only afterward may the older
  // Pending/Installed/Booted record be retired.
  if (state == MODERN2USB_RP2040_ROLLBACK_STATE_NONE && have_current) {
    (void)erase_record_slot(current_slot);
  }
  return true;
}

static void retire_older_record_after_none(void) {
  Modern2UsbRp2040RollbackRecord latest;
  uint8_t latest_slot = 0;
  if (!read_latest_record(&latest, &latest_slot) ||
      latest.state != MODERN2USB_RP2040_ROLLBACK_STATE_NONE) {
    return;
  }
  const uint8_t older_slot = latest_slot ^ 1u;
  if (record_valid(record_at(older_slot))) {
    (void)erase_record_slot(older_slot);
  }
}

static uint32_t flash_crc(uint32_t offset, uint32_t length) {
  const uint8_t *data = (const uint8_t *)(XIP_BASE + offset);
  uint32_t crc = 0xFFFFFFFFu;
  while (length != 0u) {
    const uint32_t chunk = length < STAGE3_FLASH_SECTOR_SIZE
        ? length : STAGE3_FLASH_SECTOR_SIZE;
    crc = crc32_update(crc, data, chunk);
    data += chunk;
    length -= chunk;
  }
  return ~crc;
}

static bool backup_valid(const Modern2UsbRp2040RollbackRecord *record) {
  return flash_crc(
      MODERN2USB_RP2040_BACKUP_SLOT_OFFSET,
      MODERN2USB_RP2040_BACKUP_SLOT_SIZE) == record->backup_crc32;
}

static bool candidate_valid(const Modern2UsbRp2040RollbackRecord *record) {
  return flash_crc(
      MODERN2USB_RP2040_PRIMARY_SLOT_OFFSET,
      record->candidate_size) == record->candidate_crc32;
}

static bool restore_backup(const Modern2UsbRp2040RollbackRecord *record) {
  if (!backup_valid(record)) return false;
  for (uint32_t offset = 0; offset < MODERN2USB_RP2040_PRIMARY_SLOT_SIZE;
       offset += STAGE3_FLASH_SECTOR_SIZE) {
    const uint8_t *source = (const uint8_t *)(
        XIP_BASE + MODERN2USB_RP2040_BACKUP_SLOT_OFFSET + offset);
    const uint8_t *destination = (const uint8_t *)(XIP_BASE + offset);
    if (memcmp(source, destination, STAGE3_FLASH_SECTOR_SIZE) == 0) continue;
    memcpy(rollback_buffer, source, STAGE3_FLASH_SECTOR_SIZE);
    program_sector(offset, rollback_buffer, STAGE3_FLASH_SECTOR_SIZE);
    if (memcmp(destination, rollback_buffer, STAGE3_FLASH_SECTOR_SIZE) != 0) {
      return false;
    }
  }
  return flash_crc(
      MODERN2USB_RP2040_PRIMARY_SLOT_OFFSET,
      MODERN2USB_RP2040_PRIMARY_SLOT_SIZE) == record->backup_crc32;
}

static void __attribute__((noreturn)) reset_now(void) {
  watchdog_reboot(0, 0, 10);
  while (true) tight_loop_contents();
}

static void __attribute__((noreturn)) fail_closed(void) {
  // Leave both metadata and any OTA command intact for physical diagnosis and
  // recovery. Never enter an unconfirmed candidate without a valid backup.
  watchdog_reboot(0, 0, 1000);
  while (true) tight_loop_contents();
}

static uint32_t ota_command_crc(void) {
  return ~crc32_update(
      0xFFFFFFFFu, (const uint8_t *)&_ota_cmd,
      offsetof(OTACmdPage, crc32));
}

static bool load_valid_ota_command(void) {
  if (*__FS_START__ == *__FS_END__ ||
      !lfsMount(*__FS_START__, STAGE3_FLASH_SECTOR_SIZE,
                *__FS_END__ - *__FS_START__) ||
      !lfsReadOTA(&_ota_cmd, &ota_command_block)) {
    return false;
  }
  return memcmp(_ota_cmd.sign, "Pico OTA", 8) == 0 &&
      _ota_cmd.count == 1u && _ota_cmd.crc32 == ota_command_crc();
}

static bool ota_matches_record(
    const Modern2UsbRp2040RollbackRecord *record) {
  const commandEntry *command = &_ota_cmd.cmd[0];
  return command->command == _OTA_WRITE &&
      memcmp(command->write.filename, "firmware.bin",
             sizeof("firmware.bin")) == 0 &&
      command->write.fileOffset == 0u &&
      command->write.fileLength == record->candidate_size &&
      command->write.flashAddress == XIP_BASE;
}

static bool install_candidate(
    const Modern2UsbRp2040RollbackRecord *record) {
  const commandEntry *command = &_ota_cmd.cmd[0];
  if (!ota_matches_record(record) ||
      !lfsOpen(command->write.filename) ||
      !lfsSeek(command->write.fileOffset)) {
    return false;
  }
  uint32_t remaining = command->write.fileLength;
  uint32_t destination = command->write.flashAddress;
  while (remaining != 0u) {
    const uint32_t length = remaining < STAGE3_FLASH_SECTOR_SIZE
        ? remaining : STAGE3_FLASH_SECTOR_SIZE;
    uint8_t *source = lfsRead(length);
    if (source == NULL) {
      lfsClose();
      return false;
    }
    if (length != STAGE3_FLASH_SECTOR_SIZE) {
      memset(source + length, 0xFF, STAGE3_FLASH_SECTOR_SIZE - length);
    }
    if (memcmp(source, (const void *)destination,
               STAGE3_FLASH_SECTOR_SIZE) != 0) {
      program_sector(destination - XIP_BASE, source,
                     STAGE3_FLASH_SECTOR_SIZE);
    }
    remaining -= length;
    destination += STAGE3_FLASH_SECTOR_SIZE;
  }
  lfsClose();
  return candidate_valid(record);
}

static void __attribute__((noreturn)) restore_and_cancel(
    const Modern2UsbRp2040RollbackRecord *record, bool erase_command) {
  if (!restore_backup(record) ||
      !write_state(MODERN2USB_RP2040_ROLLBACK_STATE_NONE, record)) {
    fail_closed();
  }
  if (erase_command) lfsEraseBlock(ota_command_block);
  reset_now();
}

static void __attribute__((noreturn)) process_ota_command(
    const Modern2UsbRp2040RollbackRecord *record) {
  if (record->state == MODERN2USB_RP2040_ROLLBACK_STATE_NONE) {
    lfsEraseBlock(ota_command_block);
    reset_now();
  }
  if ((record->state != MODERN2USB_RP2040_ROLLBACK_STATE_PENDING &&
       record->state != MODERN2USB_RP2040_ROLLBACK_STATE_INSTALLED) ||
      !backup_valid(record)) {
    fail_closed();
  }
  if (!install_candidate(record)) {
    restore_and_cancel(record, true);
  }
  // Installed must be durable before the command is erased. A power loss at
  // any earlier point leaves a valid command, which is always retried first.
  if (!write_state(MODERN2USB_RP2040_ROLLBACK_STATE_INSTALLED, record)) {
    fail_closed();
  }
  lfsEraseBlock(ota_command_block);
  reset_now();
}

#pragma GCC push_options
#pragma GCC optimize("O0")
__attribute__((noreturn)) void boot_normal(void) {
  scb_hw->vtor = (uint32_t)0x10003000;
  register uint32_t *sp asm("sp");
  register uint32_t new_sp = *(uint32_t *)0x10003000;
  register void (*entry)(void) =
      (void (*)(void))*(uint32_t *)0x10003004;
  sp = (uint32_t *)new_sp;
  entry();
  (void)sp;
  __builtin_unreachable();
}

void check_ota(void) {
  // A direct BOOTSEL UF2 writes this dual-copy marker only after all primary
  // image blocks. It is an explicit physical recovery request, so it must
  // override both stale Booted metadata and a stale LittleFS OTA command.
  // The recovered application removes those files before retiring the marker.
  if (recovery_override_valid(0u) || recovery_override_valid(1u)) {
    boot_normal();
  }
  const bool command_valid = load_valid_ota_command();
  Modern2UsbRp2040RollbackRecord record;
  const bool have_record = read_latest_record(&record, NULL);

  // A still-valid command wins over all transition work. This makes every
  // reset during installation repeat the same idempotent copy.
  if (command_valid) {
    if (!have_record) fail_closed();
    process_ota_command(&record);
  }

  if (!have_record ||
      record.state == MODERN2USB_RP2040_ROLLBACK_STATE_NONE) {
    if (have_record) retire_older_record_after_none();
    boot_normal();
  }
  if (record.state == MODERN2USB_RP2040_ROLLBACK_STATE_PENDING) {
    restore_and_cancel(&record, false);
  }
  if (record.state == MODERN2USB_RP2040_ROLLBACK_STATE_INSTALLED) {
    if (!backup_valid(&record)) fail_closed();
    if (!candidate_valid(&record)) {
      restore_and_cancel(&record, false);
    }
    if (!write_state(MODERN2USB_RP2040_ROLLBACK_STATE_BOOTED, &record) ||
        !write_state(MODERN2USB_RP2040_ROLLBACK_STATE_BOOTED, &record)) {
      fail_closed();
    }
    // Booted is now durable in both sectors. One corrupt metadata sector can
    // never expose the older Installed state and grant a second attempt.
    // The candidate gets exactly this one attempt; every subsequent reset
    // before a healthy None tombstone restores.
    // Arm here, before the application reset handler or C++ runtime can hang.
    watchdog_enable(12000u, true);
    watchdog_update();
    boot_normal();
  }
  if (record.state == MODERN2USB_RP2040_ROLLBACK_STATE_BOOTED) {
    restore_and_cancel(&record, false);
  }
  fail_closed();
}
PICO_RUNTIME_INIT_FUNC_RUNTIME(check_ota, "00099");

int main(int argc, char **argv) {
  (void)argc;
  (void)argv;
  boot_normal();
}
#pragma GCC pop_options

int __wrap_atexit(void (*function)(void)) {
  (void)function;
  return 0;
}
void __wrap_exit(int status) {
  (void)status;
  while (true) tight_loop_contents();
}
void __wrap_panic(const char *message) {
  (void)message;
  while (true) tight_loop_contents();
}
void __wrap_panic_unsupported(void) {
  while (true) tight_loop_contents();
}
void __wrap_hard_assertion_failure(void) {
  while (true) tight_loop_contents();
}
