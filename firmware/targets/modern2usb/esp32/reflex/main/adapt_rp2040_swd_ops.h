#pragma once

// RP2040 operations over SWD: identify, reset, BOOTSEL and primary-slot
// recovery writes. Header-only and templated on the debug port and an
// environment so host tests can run it against a model RP2040.
//
// Env contract: uint32_t nowMs(); void sleepMs(uint32_t); void yield().
//
// A recovery write reproduces what the BOOTSEL recovery UF2 writes
// (tools/modern2usb_recovery_uf2.py): the primary slot from offset 0, then the
// stage3 recovery override page into both recovery-meta sectors. Nothing else
// is erased, so settings, Bluetooth bonds and keys stay untouched.

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "adapt_swd.h"

namespace adapt_rp2040_swd {

using adapt_swd::Status;

constexpr uint32_t kTargetCore0 = 0x01002927u;
constexpr uint32_t kTargetRescue = 0xF1002927u;
constexpr uint32_t kExpectedDpidr = 0x0BC12477u;

// Cortex-M0+ debug registers.
constexpr uint32_t kCpuid = 0xE000ED00u;
constexpr uint32_t kDhcsr = 0xE000EDF0u;
constexpr uint32_t kDcrsr = 0xE000EDF4u;
constexpr uint32_t kDcrdr = 0xE000EDF8u;
constexpr uint32_t kDbgKey = 0xA05F0000u;
constexpr uint32_t kDebugEn = 1u << 0;
constexpr uint32_t kHalt = 1u << 1;
constexpr uint32_t kMaskInts = 1u << 3;
constexpr uint32_t kRegReady = 1u << 16;
constexpr uint32_t kHalted = 1u << 17;
constexpr uint32_t kLockup = 1u << 19;
constexpr uint32_t kRegWrite = 1u << 16;
constexpr uint8_t kRegSp = 13;
constexpr uint8_t kRegLr = 14;
constexpr uint8_t kRegPc = 15;
constexpr uint8_t kRegXpsr = 16;
constexpr uint32_t kThumbXpsr = 0x01000000u;

// RP2040 registers and memory.
constexpr uint32_t kChipId = 0x40000000u;
constexpr uint32_t kPsmWdsel = 0x40010008u;
// Everything except ROSC and XOSC, as pico-sdk's watchdog_reboot() selects.
constexpr uint32_t kPsmWdselReboot = 0x0001FFFCu;
constexpr uint32_t kWatchdogCtrl = 0x40058000u;
constexpr uint32_t kWatchdogTrigger = 1u << 31;
constexpr uint32_t kWatchdogScratch4 = 0x4005801Cu;
constexpr uint32_t kSramBuffer = 0x20000000u;
constexpr uint32_t kStackTop = 0x20041F00u;
constexpr uint32_t kXipBase = 0x10000000u;

// Flash layout (firmware/core/rp2040_update_rollback_format.h).
constexpr uint32_t kSectorBytes = 4096u;
constexpr uint32_t kPageBytes = 256u;
constexpr uint32_t kPrimarySlotBytes = 640u * 1024u;
constexpr uint32_t kMinimumPrimaryBytes = 12u * 1024u;
constexpr uint32_t kRecoveryMetaA = 0x142000u;
constexpr uint32_t kRecoveryMetaB = 0x143000u;

// Stage3 recovery override record (Modern2UsbRp2040RecoveryOverride).
constexpr uint32_t kOverrideMagic = 0x56524352u;
constexpr uint8_t kOverrideSchema = 1;
constexpr uint8_t kOverrideMarker = 0xA5;
constexpr uint8_t kOverrideProduct = 1;
constexpr uint8_t kOverrideMcu = 1;
constexpr uint8_t kOverrideBootLayout = 2;

constexpr uint32_t kFlashCallTimeoutMs = 5000;
constexpr uint32_t kShortCallTimeoutMs = 1000;
constexpr uint32_t kRescueSettleMs = 50;

constexpr uint16_t romCode(char first, char second) {
  return static_cast<uint16_t>(static_cast<uint8_t>(first) |
                               (static_cast<uint8_t>(second) << 8));
}

struct RomFunctions {
  uint32_t connectFlash = 0;   // 'IF' connect_internal_flash()
  uint32_t exitXip = 0;        // 'EX' flash_exit_xip()
  uint32_t rangeErase = 0;     // 'RE' flash_range_erase(off, len, blk, cmd)
  uint32_t rangeProgram = 0;   // 'RP' flash_range_program(off, data, len)
  uint32_t flushCache = 0;     // 'FC' flash_flush_cache()
  uint32_t enterCmdXip = 0;    // 'CX' flash_enter_cmd_xip()
  uint32_t usbBoot = 0;        // 'UB' reset_to_usb_boot(pins, disable)
  uint32_t trampoline = 0;     // 'DT' debug_trampoline: calls r7, then BKPT

  bool complete() const {
    return connectFlash && exitXip && rangeErase && rangeProgram &&
           flushCache && enterCmdXip && usbBoot && trampoline;
  }
};

struct Info {
  uint32_t dpidr = 0;
  uint32_t targetId = 0;
  uint32_t cpuid = 0;
  uint32_t chipId = 0;
  uint32_t dhcsr = 0;
};

inline uint32_t crc32Update(uint32_t state, const uint8_t* data,
                            size_t length) {
  for (size_t i = 0; i < length; ++i) {
    state ^= data[i];
    for (uint8_t bit = 0; bit < 8; ++bit) {
      state = (state & 1u) ? (state >> 1) ^ 0xEDB88320u : state >> 1;
    }
  }
  return state;
}

// zlib-compatible CRC-32 (the one stage3 and the UF2 tool compute).
inline uint32_t crc32(const uint8_t* data, size_t length) {
  return ~crc32Update(0xFFFFFFFFu, data, length);
}

// A payload that ends mid-page is padded to the page with the byte the UF2
// converter fills its last block with, so a recovery write leaves flash and
// the recovery record identical to a BOOTSEL recovery UF2 of the same image.
constexpr uint8_t kPadByte = 0x00;

inline uint32_t crc32Pad(uint32_t state, uint32_t count) {
  for (uint32_t i = 0; i < count; ++i) state = crc32Update(state, &kPadByte, 1);
  return state;
}

inline void put32(uint8_t* out, uint32_t value) {
  out[0] = static_cast<uint8_t>(value);
  out[1] = static_cast<uint8_t>(value >> 8);
  out[2] = static_cast<uint8_t>(value >> 16);
  out[3] = static_cast<uint8_t>(value >> 24);
}

// The 256-byte page tools/modern2usb_recovery_uf2.py appends.
inline void buildRecoveryOverridePage(uint32_t primarySize,
                                      uint32_t primaryCrc,
                                      uint8_t page[kPageBytes]) {
  memset(page, 0xFF, kPageBytes);
  uint8_t record[20] = {};
  put32(record, kOverrideMagic);
  record[4] = kOverrideSchema;
  record[5] = kOverrideMarker;
  record[6] = kOverrideProduct;
  record[7] = kOverrideMcu;
  record[8] = kOverrideBootLayout;
  put32(record + 12, primarySize);
  put32(record + 16, primaryCrc);
  memcpy(page, record, sizeof(record));
  put32(page + sizeof(record), crc32(record, sizeof(record)));
}

constexpr bool primarySizeValid(uint32_t size) {
  return size > kMinimumPrimaryBytes && size <= kPrimarySlotBytes &&
         size % kPageBytes == 0;
}

constexpr uint32_t roundUp(uint32_t value, uint32_t unit) {
  return (value + unit - 1) / unit * unit;
}

template <typename DapT, typename Env>
class Target {
 public:
  Target(DapT& dap, Env& env) : dap_(dap), env_(env) {}

  // Where the last failure happened, for status reports.
  const char* stage() const { return stage_; }

  Status connectCore0(Info* info) {
    stage_ = "connect";
    uint32_t dpidr = 0;
    Status status = dap_.connect(kTargetCore0, &dpidr);
    if (status != Status::Ok) return status;
    if (dpidr != kExpectedDpidr) return Status::BadId;
    uint32_t targetId = 0;
    status = dap_.readTargetId(&targetId);
    if (status != Status::Ok) return status;
    if (targetId != kTargetCore0) return Status::BadId;
    if (info != nullptr) {
      info->dpidr = dpidr;
      info->targetId = targetId;
    }
    stage_ = "power-up";
    return dap_.powerUp();
  }

  // Identify the RP2040 without disturbing it.
  Status readInfo(Info* info) {
    Status status = connectCore0(info);
    if (status == Status::Ok) stage_ = "read";
    if (status == Status::Ok) status = dap_.read32(kCpuid, &info->cpuid);
    if (status == Status::Ok) status = dap_.read32(kChipId, &info->chipId);
    if (status == Status::Ok) status = dap_.read32(kDhcsr, &info->dhcsr);
    dap_.disconnect();
    return status;
  }

  // Full chip reset through the Rescue DP; the bootrom then waits for the
  // debugger instead of booting flash, whatever the firmware was doing.
  Status rescueReset() {
    stage_ = "rescue";
    uint32_t ignored = 0;
    Status status = dap_.connect(kTargetRescue, &ignored);
    if (status == Status::Ok) status = dap_.select(0x0);
    if (status == Status::Ok) {
      status = dap_.dpWrite(adapt_swd::kDpCtrlStat, adapt_swd::kCdbgPwrUpReq);
    }
    if (status == Status::Ok) status = dap_.dpWrite(adapt_swd::kDpCtrlStat, 0);
    env_.sleepMs(kRescueSettleMs);
    return status;
  }

  // Halt, then mask interrupts for the bootrom calls: C_MASKINTS may only
  // change while the core is already halted.
  Status halt() {
    stage_ = "halt";
    Status status = dap_.write32(kDhcsr, kDbgKey | kDebugEn | kHalt);
    bool halted = false;
    for (uint16_t attempt = 0; status == Status::Ok && attempt < 200 && !halted;
         ++attempt) {
      uint32_t dhcsr = 0;
      status = dap_.read32(kDhcsr, &dhcsr);
      halted = status == Status::Ok && (dhcsr & kHalted);
    }
    if (status != Status::Ok) return status;
    if (!halted) return Status::Timeout;
    return dap_.write32(kDhcsr, kDbgKey | kDebugEn | kHalt | kMaskInts);
  }

  Status writeReg(uint8_t reg, uint32_t value) {
    Status status = dap_.write32(kDcrdr, value);
    if (status == Status::Ok) status = dap_.write32(kDcrsr, kRegWrite | reg);
    return status == Status::Ok ? waitRegReady() : status;
  }

  Status readReg(uint8_t reg, uint32_t* value) {
    Status status = dap_.write32(kDcrsr, reg);
    if (status == Status::Ok) status = waitRegReady();
    if (status == Status::Ok) status = dap_.read32(kDcrdr, value);
    return status;
  }

  Status lookupRom(RomFunctions* rom) {
    stage_ = "rom-table";
    uint16_t table = 0;
    Status status = read16(0x14, &table);
    const uint32_t tableEnd = static_cast<uint32_t>(table) + 512u;
    for (uint32_t entry = table; status == Status::Ok && entry < tableEnd;
         entry += 4) {
      uint16_t code = 0;
      uint16_t address = 0;
      status = read16(entry, &code);
      if (status == Status::Ok) status = read16(entry + 2, &address);
      if (status != Status::Ok || code == 0) break;
      if (code == romCode('I', 'F')) rom->connectFlash = address;
      if (code == romCode('E', 'X')) rom->exitXip = address;
      if (code == romCode('R', 'E')) rom->rangeErase = address;
      if (code == romCode('R', 'P')) rom->rangeProgram = address;
      if (code == romCode('F', 'C')) rom->flushCache = address;
      if (code == romCode('C', 'X')) rom->enterCmdXip = address;
      if (code == romCode('U', 'B')) rom->usbBoot = address;
      if (code == romCode('D', 'T')) rom->trampoline = address;
    }
    if (status == Status::Ok && !rom->complete()) return Status::BadId;
    return status;
  }

  // Run a bootrom function on the halted core through the debug trampoline.
  Status call(const RomFunctions& rom, uint32_t function, uint32_t a0,
              uint32_t a1, uint32_t a2, uint32_t a3, uint32_t timeoutMs) {
    Status status = prepareCall(rom, function, a0, a1, a2, a3);
    if (status == Status::Ok) {
      status = dap_.write32(kDhcsr, kDbgKey | kDebugEn | kMaskInts);
    }
    const uint32_t started = env_.nowMs();
    while (status == Status::Ok) {
      uint32_t dhcsr = 0;
      status = dap_.read32(kDhcsr, &dhcsr);
      if (status != Status::Ok) break;
      if (dhcsr & kHalted) return Status::Ok;
      if (env_.nowMs() - started > timeoutMs) {
        (void)halt();
        return Status::Timeout;
      }
      env_.yield();
    }
    return status;
  }

  // Rescue-reset, halt in the bootrom and find the flash functions.
  Status haltInBootrom(RomFunctions* rom) {
    Status status = rescueReset();
    if (status == Status::Ok) status = connectCore0(nullptr);
    if (status == Status::Ok) status = halt();
    if (status == Status::Ok) status = lookupRom(rom);
    return status;
  }

  // Give the core back without the debugger's interrupt mask. C_MASKINTS
  // may only change while the core is halted, and it outlives a watchdog
  // reboot: left set, the next boot runs with every interrupt masked, which
  // kills the bootrom's USB bootloader (seen on the bench, 2026-11-10). So
  // halt with the mask cleared, then turn debug off, which lets the core run.
  Status releaseCore() {
    Status status = dap_.write32(kDhcsr, kDbgKey | kDebugEn | kHalt);
    if (status == Status::Ok) status = dap_.write32(kDhcsr, kDbgKey);
    return status;
  }

  // Watchdog reboot into the firmware in flash, as watchdog_reboot() does.
  Status rebootNormally() {
    stage_ = "reboot";
    Status status = dap_.write32(kWatchdogScratch4, 0);
    if (status == Status::Ok) status = dap_.write32(kPsmWdsel, kPsmWdselReboot);
    if (status == Status::Ok) status = releaseCore();
    if (status == Status::Ok) {
      status = dap_.write32(kWatchdogCtrl, kWatchdogTrigger);
    }
    env_.sleepMs(20);
    dap_.disconnect();
    return status;
  }

  // Reset a running (or hung) RP2040 back into its firmware.
  Status reset() {
    Status status = connectCore0(nullptr);
    if (status != Status::Ok) {
      status = rescueReset();
      if (status == Status::Ok) status = connectCore0(nullptr);
    }
    if (status != Status::Ok) {
      dap_.disconnect();
      return status;
    }
    return rebootNormally();
  }

  // Reboot into the USB bootloader (the RPI-RP2 drive) by calling
  // reset_to_usb_boot on core 0 as it is, as the firmware's own BOOTLOADER
  // command does. There is deliberately no Rescue-DP fallback: on the bench
  // (2026-11-10), reset_to_usb_boot called after a rescue reset left the
  // RP2040 off USB with the debug power-up never acknowledged, until another
  // rescue. A core that cannot be halted needs `reset` or `flash` instead.
  Status enterBootsel() {
    RomFunctions rom;
    Status status = connectCore0(nullptr);
    if (status == Status::Ok) status = halt();
    if (status == Status::Ok) status = lookupRom(&rom);
    if (status == Status::Ok) {
      stage_ = "usb-boot";
      status = prepareCall(rom, rom.usbBoot, 0, 0, 0, 0);
    }
    // reset_to_usb_boot never returns: it reboots through the watchdog, and
    // the USB bootloader it starts needs interrupts.
    if (status == Status::Ok) status = releaseCore();
    env_.sleepMs(20);
    dap_.disconnect();
    return status;
  }

  // Write the primary slot from `source` and the recovery override, verify
  // both by reading flash back, then reboot. `buffer` holds one chunk.
  // Source contract: bool read(uint32_t offset, uint8_t* out, size_t length).
  // Progress contract: void progress(uint32_t done, uint32_t total).
  template <typename Source, typename Progress>
  Status writePrimary(Source& source, uint32_t size, uint32_t crc,
                      uint32_t* buffer, uint32_t bufferBytes,
                      Progress& progress) {
    if (!primarySizeValid(size) || bufferBytes < kSectorBytes ||
        bufferBytes % kSectorBytes != 0) {
      stage_ = "arguments";
      return Status::BadId;
    }
    RomFunctions rom;
    Status status = haltInBootrom(&rom);
    if (status == Status::Ok) {
      stage_ = "flash-connect";
      status = call(rom, rom.connectFlash, 0, 0, 0, 0, kShortCallTimeoutMs);
    }
    if (status == Status::Ok) {
      status = call(rom, rom.exitXip, 0, 0, 0, 0, kShortCallTimeoutMs);
    }
    // Two passes over flash: writing, then reading back.
    const uint32_t total = size * 2;
    uint8_t* bytes = reinterpret_cast<uint8_t*>(buffer);
    for (uint32_t offset = 0; status == Status::Ok && offset < size;
         offset += bufferBytes) {
      const uint32_t length =
          size - offset < bufferBytes ? size - offset : bufferBytes;
      stage_ = "source";
      if (!source.read(offset, bytes, length)) return fail(Status::Timeout);
      stage_ = "upload";
      status = dap_.writeBlock(kSramBuffer, buffer, length / 4);
      if (status == Status::Ok) {
        stage_ = "erase";
        status = call(rom, rom.rangeErase, offset,
                      roundUp(length, kSectorBytes), 1u << 16, 0xD8,
                      kFlashCallTimeoutMs);
      }
      if (status == Status::Ok) {
        stage_ = "program";
        status = call(rom, rom.rangeProgram, offset, kSramBuffer, length, 0,
                      kFlashCallTimeoutMs);
      }
      if (status == Status::Ok) progress.progress(offset + length, total);
      env_.yield();
    }
    uint8_t page[kPageBytes];
    buildRecoveryOverridePage(size, crc, page);
    if (status == Status::Ok) {
      stage_ = "override";
      memcpy(bytes, page, sizeof(page));
      status = dap_.writeBlock(kSramBuffer, buffer, kPageBytes / 4);
    }
    const uint32_t metas[] = {kRecoveryMetaA, kRecoveryMetaB};
    for (uint32_t meta : metas) {
      if (status == Status::Ok) {
        status = call(rom, rom.rangeErase, meta, kSectorBytes, 1u << 16, 0xD8,
                      kFlashCallTimeoutMs);
      }
      if (status == Status::Ok) {
        status = call(rom, rom.rangeProgram, meta, kSramBuffer, kPageBytes, 0,
                      kFlashCallTimeoutMs);
      }
    }
    if (status == Status::Ok) {
      stage_ = "xip";
      status = call(rom, rom.flushCache, 0, 0, 0, 0, kShortCallTimeoutMs);
    }
    if (status == Status::Ok) {
      status = call(rom, rom.enterCmdXip, 0, 0, 0, 0, kShortCallTimeoutMs);
    }
    if (status == Status::Ok) status = verify(size, crc, page, buffer,
                                              bufferBytes, progress, total);
    if (status != Status::Ok) {
      dap_.disconnect();
      return status;
    }
    return rebootNormally();
  }

 private:
  Status fail(Status status) {
    dap_.disconnect();
    return status;
  }

  template <typename Progress>
  Status verify(uint32_t size, uint32_t crc, const uint8_t* page,
                uint32_t* buffer, uint32_t bufferBytes, Progress& progress,
                uint32_t total) {
    stage_ = "verify";
    uint32_t state = 0xFFFFFFFFu;
    Status status = Status::Ok;
    for (uint32_t offset = 0; status == Status::Ok && offset < size;
         offset += bufferBytes) {
      const uint32_t length =
          size - offset < bufferBytes ? size - offset : bufferBytes;
      status = dap_.readBlock(kXipBase + offset, buffer, length / 4);
      if (status == Status::Ok) {
        state = crc32Update(state, reinterpret_cast<uint8_t*>(buffer), length);
        progress.progress(size + offset + length, total);
      }
      env_.yield();
    }
    if (status == Status::Ok && ~state != crc) {
      stage_ = "verify-primary";
      return Status::BadId;
    }
    const uint32_t metas[] = {kRecoveryMetaA, kRecoveryMetaB};
    for (uint32_t meta : metas) {
      if (status != Status::Ok) break;
      status = dap_.readBlock(kXipBase + meta, buffer, kPageBytes / 4);
      if (status == Status::Ok &&
          memcmp(buffer, page, kPageBytes) != 0) {
        stage_ = "verify-override";
        return Status::BadId;
      }
    }
    return status;
  }

  Status prepareCall(const RomFunctions& rom, uint32_t function, uint32_t a0,
                     uint32_t a1, uint32_t a2, uint32_t a3) {
    const uint32_t args[] = {a0, a1, a2, a3};
    Status status = Status::Ok;
    for (uint8_t reg = 0; status == Status::Ok && reg < 4; ++reg) {
      status = writeReg(reg, args[reg]);
    }
    if (status == Status::Ok) status = writeReg(7, function);
    if (status == Status::Ok) status = writeReg(kRegSp, kStackTop);
    if (status == Status::Ok) status = writeReg(kRegLr, rom.trampoline | 1u);
    if (status == Status::Ok) status = writeReg(kRegPc, rom.trampoline & ~1u);
    if (status == Status::Ok) status = writeReg(kRegXpsr, kThumbXpsr);
    return status;
  }

  Status waitRegReady() {
    for (uint16_t attempt = 0; attempt < 100; ++attempt) {
      uint32_t dhcsr = 0;
      const Status status = dap_.read32(kDhcsr, &dhcsr);
      if (status != Status::Ok) return status;
      if (dhcsr & kRegReady) return Status::Ok;
    }
    return Status::Timeout;
  }

  Status read16(uint32_t address, uint16_t* value) {
    uint32_t word = 0;
    const Status status = dap_.read32(address & ~3u, &word);
    if (status == Status::Ok) {
      *value = static_cast<uint16_t>(word >> ((address & 2u) * 8));
    }
    return status;
  }

  DapT& dap_;
  Env& env_;
  const char* stage_ = "idle";
};

}  // namespace adapt_rp2040_swd
