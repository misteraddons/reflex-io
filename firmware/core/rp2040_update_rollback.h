#pragma once

#include <stdint.h>

#if defined(ARDUINO)
#include <Print.h>
#else
namespace arduino {
class Print;
}
using arduino::Print;
#endif

// MODERN2USB RP2040 updates keep the current primary image in a raw backup slot.
// The candidate arms a PicoOTA restore command before ordinary startup is
// considered healthy, so a watchdog reset restores through the immutable
// Arduino-Pico stage3 rather than rewriting the executing image in-place.
void rp2040UpdateRollbackEarlyBoot();
bool rp2040UpdateRollbackPrepareBackup(uint32_t* backup_crc32);
uint32_t rp2040UpdateRollbackCrc32Update(
    uint32_t crc, const uint8_t* data, uint32_t length);
bool rp2040UpdateRollbackArmTrial(
    uint32_t candidate_size, uint32_t candidate_crc32,
    uint32_t backup_crc32);
void rp2040UpdateRollbackAbortTrial();
bool rp2040UpdateRollbackPrepareBootStorage();
bool rp2040UpdateRollbackFinalizeDirectRecovery();
bool rp2040UpdateRollbackTrialActive();
// Keeps a reset request for after acceptance. It feeds the trial watchdog only
// before the health deadline, so repeated requests cannot keep a failed
// candidate alive.
bool rp2040UpdateRollbackDeferIntentionalReset();
// True from the early-boot watchdog arm until the trial ends. Code that feeds
// the watchdog on its own schedule must stop then, so only the trial decides
// whether it fires; a wait with a fixed bound may still feed it.
bool rp2040UpdateRollbackTrialOwnsWatchdog();
bool rp2040UpdateRollbackNoticePending();
bool rp2040UpdateRollbackAcknowledgeNotice();
void rp2040UpdateRollbackMarkSettingsReady();
void rp2040UpdateRollbackHealthTask();
void rp2040UpdateRollbackDeferredResetTask();
enum Rp2040UpdateRollbackDiagState : uint8_t {
  RP2040_ROLLBACK_DIAG_IDLE = 0,
  RP2040_ROLLBACK_DIAG_TRIAL = 1,
  RP2040_ROLLBACK_DIAG_RECOVERED = 2,
  RP2040_ROLLBACK_DIAG_IN_PROGRESS = 3,
  RP2040_ROLLBACK_DIAG_DIRECT_RECOVERY = 4,
};

struct Rp2040UpdateRollbackSnapshot {
  uint8_t state;
  bool notice_pending;
  bool storage_error;
  uint32_t accept_gen;
  uint32_t accept_size;
  uint32_t accept_crc;
};

Rp2040UpdateRollbackSnapshot rp2040UpdateRollbackSnapshot();
void rp2040UpdateRollbackWriteStatus(Print& out);
