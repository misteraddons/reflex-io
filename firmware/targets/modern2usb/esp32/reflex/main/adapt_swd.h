#pragma once

// Serial Wire Debug host: wire protocol, debug port and MEM-AP access.
//
// Written for Modern2USB, where ESP32 IO32/IO33 reach the RP2040's SWCLK and
// SWDIO through R371/R372. It follows ARM's ADIv5.2 specification (the
// dormant-state wake-up and SWD multi-drop TARGETSEL). It is header-only and
// templated on a pin port so host tests can drive it against a model target.
//
// Port contract (all methods are called from one task):
//   void clkLow(); void clkHigh();
//   void dioOut(bool level);    // drive SWDIO (also enables the output)
//   void dioRelease();          // stop driving SWDIO
//   bool dioRead();
//   void halfPeriod();          // wait half a clock period

#include <stddef.h>
#include <stdint.h>

namespace adapt_swd {

enum class Status : uint8_t {
  Ok = 0,
  Wait,      // the target answered WAIT on every retry
  Fault,     // FAULT acknowledgement; sticky errors need clearing
  NoAck,     // nobody answered (no target, or a wiring fault)
  Parity,    // read data parity mismatch
  Timeout,   // a polled condition never came true
  BadId,     // the debug port answered with an unexpected identity
};

// ADIv5 debug port registers (A[3:2] << 2).
constexpr uint8_t kDpIdr = 0x0;        // read
constexpr uint8_t kDpAbort = 0x0;      // write
constexpr uint8_t kDpCtrlStat = 0x4;   // bank 0
constexpr uint8_t kDpTargetId = 0x4;   // bank 2 (DPv2)
constexpr uint8_t kDpSelect = 0x8;     // write
constexpr uint8_t kDpRdBuff = 0xC;     // read
constexpr uint8_t kDpTargetSel = 0xC;  // write, multi-drop only

constexpr uint32_t kAbortClearAll = 0x1E;  // STKCMP, STKERR, WDERR, ORUNERR
constexpr uint32_t kCsysPwrUpReq = 1u << 30;
constexpr uint32_t kCsysPwrUpAck = 1u << 31;
constexpr uint32_t kCdbgPwrUpReq = 1u << 28;
constexpr uint32_t kCdbgPwrUpAck = 1u << 29;

// MEM-AP registers (bank 0) and CSW values for 32-bit transfers.
constexpr uint8_t kApCsw = 0x00;
constexpr uint8_t kApTar = 0x04;
constexpr uint8_t kApDrw = 0x0C;
constexpr uint32_t kCswWord = 0x23000002u;
constexpr uint32_t kCswWordIncrement = 0x23000012u;
// TAR auto-increment is only guaranteed inside a 1 KiB window.
constexpr uint32_t kTarWrapBytes = 1024;

// Wake-up sequences, sent least significant bit first (ADIv5.2 B5.3).
// JTAG to dormant: >= 5 cycles high, then the 31-bit select 0x33BBBBBA.
constexpr uint8_t kJtagToDormant[] = {0xFF, 0x75, 0x77, 0x77, 0x67};
constexpr size_t kJtagToDormantBits = 40;
// Dormant to SWD: >= 8 cycles high, the 128-bit selection alert, 4 cycles
// low, the SWD activation code 0x1A, then a line reset (>= 50 high, 2 low).
constexpr uint8_t kDormantToSwd[] = {
    0xFF, 0x92, 0xF3, 0x09, 0x62, 0x95, 0x2D, 0x85, 0x86, 0xE9,
    0xAF, 0xDD, 0xE3, 0xA2, 0x0E, 0xBC, 0x19, 0xA0, 0xF1, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00};
constexpr size_t kDormantToSwdBits = 224;
constexpr uint8_t kLineReset[] = {0xFF, 0xFF, 0xFF, 0xFF,
                                  0xFF, 0xFF, 0xFF, 0x00};
constexpr size_t kLineResetBits = 64;

constexpr uint8_t kAckOk = 0x1;
constexpr uint8_t kAckWait = 0x2;
constexpr uint8_t kAckFault = 0x4;

constexpr uint8_t parity32(uint32_t value) {
  value ^= value >> 16;
  value ^= value >> 8;
  value ^= value >> 4;
  value ^= value >> 2;
  value ^= value >> 1;
  return static_cast<uint8_t>(value & 1u);
}

// Packet request: Start, APnDP, RnW, A[2:3], parity, Stop, Park.
constexpr uint8_t request(bool accessPort, bool read, uint8_t address) {
  const uint8_t a2 = (address >> 2) & 1u;
  const uint8_t a3 = (address >> 3) & 1u;
  const uint8_t parity =
      static_cast<uint8_t>((accessPort ? 1u : 0u) ^ (read ? 1u : 0u) ^ a2 ^ a3);
  return static_cast<uint8_t>(0x81u | ((accessPort ? 1u : 0u) << 1) |
                              ((read ? 1u : 0u) << 2) | (a2 << 3) |
                              (a3 << 4) | (parity << 5));
}

template <typename Port>
class Wire {
 public:
  explicit Wire(Port& port) : port_(port) {}

  void writeBit(bool bit) {
    port_.dioOut(bit);
    port_.clkLow();
    port_.halfPeriod();
    port_.clkHigh();
    port_.halfPeriod();
  }

  bool readBit() {
    port_.clkLow();
    port_.halfPeriod();
    const bool bit = port_.dioRead();
    port_.clkHigh();
    port_.halfPeriod();
    return bit;
  }

  void cycle() {
    port_.clkLow();
    port_.halfPeriod();
    port_.clkHigh();
    port_.halfPeriod();
  }

  void writeBits(uint32_t value, uint8_t count) {
    for (uint8_t bit = 0; bit < count; ++bit) writeBit((value >> bit) & 1u);
  }

  uint32_t readBits(uint8_t count) {
    uint32_t value = 0;
    for (uint8_t bit = 0; bit < count; ++bit) {
      if (readBit()) value |= 1u << bit;
    }
    return value;
  }

  void sequence(const uint8_t* bytes, size_t bits) {
    for (size_t bit = 0; bit < bits; ++bit) {
      writeBit((bytes[bit / 8] >> (bit % 8)) & 1u);
    }
  }

  void idle(uint8_t cycles) {
    for (uint8_t i = 0; i < cycles; ++i) writeBit(false);
  }

  // One packet. Reads store into *data; writes send *data.
  Status transfer(uint8_t packetRequest, uint32_t* data) {
    const bool read = (packetRequest & 0x04u) != 0;
    writeBits(packetRequest, 8);
    port_.dioRelease();
    cycle();  // turnaround to target
    const uint8_t ack = static_cast<uint8_t>(readBits(3));
    if (ack == kAckOk) {
      if (read) {
        const uint32_t value = readBits(32);
        const bool parity = readBit();
        cycle();  // turnaround to host
        idle(2);
        if (parity != (parity32(value) != 0)) return Status::Parity;
        *data = value;
        return Status::Ok;
      }
      cycle();  // turnaround to host
      writeBits(*data, 32);
      writeBit(parity32(*data) != 0);
      idle(2);
      return Status::Ok;
    }
    if (ack == kAckWait || ack == kAckFault) {
      cycle();  // turnaround to host; no data phase without overrun detect
      idle(2);
      return ack == kAckWait ? Status::Wait : Status::Fault;
    }
    // No valid acknowledgement: clock out where a data phase would be.
    for (uint8_t i = 0; i < 34; ++i) cycle();
    idle(2);
    return Status::NoAck;
  }

  // TARGETSEL is never acknowledged: the selected target stays silent.
  void writeTargetSel(uint32_t target) {
    writeBits(request(false, false, kDpTargetSel), 8);
    port_.dioRelease();
    for (uint8_t i = 0; i < 5; ++i) cycle();  // turnaround, ACK, turnaround
    writeBits(target, 32);
    writeBit(parity32(target) != 0);
    idle(2);
  }

  void release() { port_.dioRelease(); }

 private:
  Port& port_;
};

template <typename Port>
class Dap {
 public:
  static constexpr uint8_t kWaitRetries = 100;

  explicit Dap(Port& port) : wire_(port) {}

  Wire<Port>& wire() { return wire_; }

  // Wake the line from dormant (or JTAG), line-reset, select one multi-drop
  // target and read its DPIDR, which leaves the reset state.
  Status connect(uint32_t targetSel, uint32_t* dpidr) {
    selectCache_ = 0xFFFFFFFFu;
    cswCache_ = 0;
    // A line reset first deselects every multi-drop DP, so none of them can
    // take the wake-up bits that follow for a packet and answer it.
    wire_.sequence(kLineReset, kLineResetBits);
    wire_.sequence(kJtagToDormant, kJtagToDormantBits);
    wire_.sequence(kDormantToSwd, kDormantToSwdBits);
    wire_.writeTargetSel(targetSel);
    uint32_t id = 0;
    const Status status = raw(request(false, true, kDpIdr), &id);
    if (status != Status::Ok) return status;
    if (dpidr != nullptr) *dpidr = id;
    return Status::Ok;
  }

  Status dpRead(uint8_t address, uint32_t* value) {
    return retry(request(false, true, address), value);
  }

  Status dpWrite(uint8_t address, uint32_t value) {
    return retry(request(false, false, address), &value);
  }

  Status clearErrors() { return dpWrite(kDpAbort, kAbortClearAll); }

  Status select(uint32_t value) {
    if (value == selectCache_) return Status::Ok;
    const Status status = dpWrite(kDpSelect, value);
    selectCache_ = status == Status::Ok ? value : 0xFFFFFFFFu;
    return status;
  }

  Status readTargetId(uint32_t* value) {
    Status status = select(0x2);
    if (status == Status::Ok) status = dpRead(kDpTargetId, value);
    const Status restore = select(0x0);
    return status != Status::Ok ? status : restore;
  }

  // Power up the debug and system domains (polls a bounded number of reads).
  Status powerUp() {
    Status status = select(0x0);
    if (status != Status::Ok) return status;
    status = clearErrors();
    if (status != Status::Ok) return status;
    status = dpWrite(kDpCtrlStat, kCsysPwrUpReq | kCdbgPwrUpReq);
    if (status != Status::Ok) return status;
    for (uint16_t attempt = 0; attempt < 1000; ++attempt) {
      uint32_t ctrl = 0;
      status = dpRead(kDpCtrlStat, &ctrl);
      if (status != Status::Ok) return status;
      lastCtrlStat_ = ctrl;
      const uint32_t acks = kCsysPwrUpAck | kCdbgPwrUpAck;
      if ((ctrl & acks) == acks) return Status::Ok;
    }
    return Status::Timeout;
  }

  // CTRL/STAT as last read by powerUp(), for diagnosing a refused power-up.
  uint32_t lastCtrlStat() const { return lastCtrlStat_; }

  // Posted AP read: the value arrives with the following RDBUFF read.
  Status apRead(uint8_t apsel, uint8_t address, uint32_t* value) {
    Status status = select((static_cast<uint32_t>(apsel) << 24) |
                           (address & 0xF0u));
    if (status != Status::Ok) return status;
    uint32_t discard = 0;
    status = retry(request(true, true, address & 0x0Cu), &discard);
    if (status != Status::Ok) return status;
    return dpRead(kDpRdBuff, value);
  }

  Status apWrite(uint8_t apsel, uint8_t address, uint32_t value) {
    const Status status = select((static_cast<uint32_t>(apsel) << 24) |
                                 (address & 0xF0u));
    if (status != Status::Ok) return status;
    return retry(request(true, false, address & 0x0Cu), &value);
  }

  Status read32(uint32_t address, uint32_t* value) {
    Status status = setCsw(kCswWord);
    if (status == Status::Ok) status = apWrite(0, kApTar, address);
    if (status == Status::Ok) status = apRead(0, kApDrw, value);
    return status;
  }

  Status write32(uint32_t address, uint32_t value) {
    Status status = setCsw(kCswWord);
    if (status == Status::Ok) status = apWrite(0, kApTar, address);
    if (status == Status::Ok) status = apWrite(0, kApDrw, value);
    return status;
  }

  // Word-aligned block write; TAR is rewritten at each 1 KiB boundary.
  Status writeBlock(uint32_t address, const uint32_t* words, size_t count) {
    Status status = setCsw(kCswWordIncrement);
    size_t index = 0;
    while (status == Status::Ok && index < count) {
      const uint32_t at = address + static_cast<uint32_t>(index * 4);
      status = apWrite(0, kApTar, at);
      const size_t room = (kTarWrapBytes - (at % kTarWrapBytes)) / 4;
      for (size_t i = 0; status == Status::Ok && i < room && index < count;
           ++i, ++index) {
        status = apWrite(0, kApDrw, words[index]);
      }
    }
    return status;
  }

  // Word-aligned block read using posted reads (one extra RDBUFF per window).
  Status readBlock(uint32_t address, uint32_t* words, size_t count) {
    Status status = setCsw(kCswWordIncrement);
    size_t index = 0;
    while (status == Status::Ok && index < count) {
      const uint32_t at = address + static_cast<uint32_t>(index * 4);
      status = apWrite(0, kApTar, at);
      if (status != Status::Ok) break;
      const size_t room = (kTarWrapBytes - (at % kTarWrapBytes)) / 4;
      size_t run = count - index < room ? count - index : room;
      uint32_t value = 0;
      status = retry(request(true, true, kApDrw), &value);  // primes the post
      for (size_t i = 1; status == Status::Ok && i < run; ++i) {
        status = retry(request(true, true, kApDrw), &value);
        if (status == Status::Ok) words[index++] = value;
      }
      if (status == Status::Ok) {
        status = dpRead(kDpRdBuff, &value);
        if (status == Status::Ok) words[index++] = value;
      }
    }
    return status;
  }

  // Power the debug domain down and release SWDIO.
  void disconnect() {
    (void)select(0x0);
    (void)dpWrite(kDpCtrlStat, 0);
    wire_.idle(8);
    wire_.release();
    selectCache_ = 0xFFFFFFFFu;
    cswCache_ = 0;
  }

 private:
  Status raw(uint8_t packetRequest, uint32_t* data) {
    return wire_.transfer(packetRequest, data);
  }

  Status retry(uint8_t packetRequest, uint32_t* data) {
    Status status = Status::Wait;
    for (uint8_t attempt = 0; attempt < kWaitRetries; ++attempt) {
      status = raw(packetRequest, data);
      if (status != Status::Wait) break;
    }
    if (status == Status::Fault) {
      uint32_t abort = kAbortClearAll;
      (void)raw(request(false, false, kDpAbort), &abort);
    }
    return status;
  }

  Status setCsw(uint32_t value) {
    if (value == cswCache_) return Status::Ok;
    const Status status = apWrite(0, kApCsw, value);
    cswCache_ = status == Status::Ok ? value : 0;
    return status;
  }

  Wire<Port> wire_;
  uint32_t selectCache_ = 0xFFFFFFFFu;
  uint32_t cswCache_ = 0;
  uint32_t lastCtrlStat_ = 0;
};

inline const char* statusName(Status status) {
  switch (status) {
    case Status::Ok: return "ok";
    case Status::Wait: return "wait";
    case Status::Fault: return "fault";
    case Status::NoAck: return "no-ack";
    case Status::Parity: return "parity";
    case Status::Timeout: return "timeout";
    case Status::BadId: return "bad-id";
  }
  return "unknown";
}

}  // namespace adapt_swd
