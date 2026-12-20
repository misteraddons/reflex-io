#pragma once

#include <stddef.h>
#include <stdint.h>

// A controller report written on the USB-host core and read by the input
// poll on the other core. Decoders clear and refill a report in place, so a
// reader copying it without help can see a half-written report: a held button
// released or a deflected stick centred for one frame.
//
// A sequence count makes each copy all-or-nothing. The writer makes the count
// odd before it touches the report and even after; a copy counts only if the
// count was even and unchanged across it. The reader waits for a writer only
// a bounded few microseconds, then gives up and the caller keeps its previous
// state until its next pass. A report therefore becomes visible the moment
// its writer finishes, as before; only a copy that overlapped a write is
// redone.
//
// One writer core per count. A scope opened inside another for the same count
// leaves the count to the outer one.
namespace usb_report_snapshot {

// The scope is opened at many write sites; keeping its two halves out of line
// keeps one copy in flash at the cost of a call.
class WriteScope {
 public:
  __attribute__((noinline)) explicit WriteScope(uint32_t* sequence)
      : sequence_(sequence), owner_(false) {
    if (sequence_ == nullptr) return;
    const uint32_t current = __atomic_load_n(sequence_, __ATOMIC_RELAXED);
    if ((current & 1u) != 0) return;
    __atomic_store_n(sequence_, current + 1u, __ATOMIC_RELAXED);
    // The odd count must be visible before any report byte changes.
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    owner_ = true;
  }

  __attribute__((noinline)) ~WriteScope() {
    if (!owner_) return;
    const uint32_t current = __atomic_load_n(sequence_, __ATOMIC_RELAXED);
    // Release: every report byte is visible before the even count.
    __atomic_store_n(sequence_, current + 1u, __ATOMIC_RELEASE);
  }

  WriteScope(const WriteScope&) = delete;
  WriteScope& operator=(const WriteScope&) = delete;

 private:
  uint32_t* sequence_;
  bool owner_;
};

constexpr uint8_t kReadAttempts = 4;
// A publish is one report copy (well under a microsecond at 240 MHz), so a
// reader that finds a write in progress polls the count a little before it
// counts the attempt as lost. Each poll is a few cycles; the bound keeps the
// reader from waiting on a long write such as a map re-apply.
constexpr uint16_t kWriteWaitPolls = 256;

// Run `copy` (which reads the shared state) until no write overlapped it.
// Returns false when every attempt overlapped a write.
template <typename CopyFn>
inline bool read(const uint32_t* sequence, CopyFn&& copy,
                 uint8_t attempts = kReadAttempts) {
  for (uint8_t attempt = 0; attempt < attempts; ++attempt) {
    uint32_t before = __atomic_load_n(sequence, __ATOMIC_ACQUIRE);
    for (uint16_t poll = 0; (before & 1u) != 0 && poll < kWriteWaitPolls;
         ++poll) {
      before = __atomic_load_n(sequence, __ATOMIC_ACQUIRE);
    }
    if ((before & 1u) != 0) continue;
    copy();
    // The copy's loads complete before the count is read again.
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (__atomic_load_n(sequence, __ATOMIC_RELAXED) == before) return true;
  }
  return false;
}

}  // namespace usb_report_snapshot
