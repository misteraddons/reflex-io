#pragma once

#include <stdint.h>
#include <string.h>

// D2-06 rollback record, decided once at boot. Apply stores the candidate's
// slot and the ELF SHA-256 of the image that applied it. Only a rollback runs
// that applier again with the candidate slot marked failed (INVALID after a
// failed health check, ABORTED after a reset before confirmation). Any other
// image just retires the record: a later update made by a downgraded image,
// or a reflash over the flash bridge.
namespace adapt_ota {

constexpr size_t kImageHashSize = 32;

enum class TargetVerdict : uint8_t { Keep, Retire, Notice };

inline bool sameImage(const uint8_t* a, const uint8_t* b) {
  return a != nullptr && b != nullptr && memcmp(a, b, kImageHashSize) == 0;
}

inline TargetVerdict reconcileTarget(bool candidate_running,
                                     bool trial_pending,
                                     bool applier_running,
                                     bool candidate_failed) {
  if (candidate_running) {
    return trial_pending ? TargetVerdict::Keep : TargetVerdict::Retire;
  }
  return applier_running && candidate_failed ? TargetVerdict::Notice
                                             : TargetVerdict::Retire;
}

// A rollback notice holds only while the image it says was restored runs;
// any later image, however it was installed, supersedes it.
inline bool noticeCurrent(const uint8_t* restored, const uint8_t* running) {
  return sameImage(restored, running);
}

}  // namespace adapt_ota
