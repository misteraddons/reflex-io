// Copyright 2021 Takashi Toyoshima <toyoshim@gmail.com>. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "JVSIO_c.h"

#include <stdlib.h>
#include <string.h>
#if defined(JVS_LIB_DEBUG)
#include <stdio.h>
#endif

enum {
  // Finding a lost board again must stay inside the 1500 ms that
  // input_jvs_poll.cpp keeps its players, so these three add up to one second.
  kResetInterval = 500,        // Before the first RESET
  kResetRepeatInterval = 50,   // Between the two RESETs
  kResetSettleInterval = 450,  // After the second, before the first address
  kResponseTimeout = 50,  // Must be > kInterByteTimeout for forcePacketComplete to work
  kStartupResponseTimeout = 200,  // During startup, when a board may be slower
  kMaxSyncFailures = 3,   // Consecutive failed polls before re-enumerating
  kSenseSettleTimeout = 50,  // How long sense may take to fall after an address ack
  // Each coin is one Coin press this long, then a release this long before the
  // next coin is taken from the board, so two coins never read as one press.
  kCoinPressMs = 100,
  kCoinReleaseMs = 100,
  kMaxCoinSlots = 4,  // Per board
};

enum State {
  kStateDisconnected,
  kStateConnected,
  kStateReset,
  kStateResetWaitInterval,
  kStateReset2,
  kStateReset2WaitInterval,
  kStateAddress,
  kStateAddressWaitResponse,
  kStateReadyCheck,
  kStateRequestIoId,
  kStateWaitIoIdResponse,
  kStateRequestCommandRev,
  kStateWaitCommandRevResponse,
  kStateRequestJvRev,
  kStateWaitJvRevResponse,
  kStateRequestProtocolVer,
  kStateWaitProtocolVerResponse,
  kStateRequestFunctionCheck,
  kStateWaitFunctionCheckResponse,
  kStateRequestMainId,
  kStateWaitMainIdResponse,
  kStateRequestDriverInit,
  kStateWaitDriverInitResponse,

  kStateReady,

  kStateRequestSync,
  kStateWaitSyncResponse,
  kStateWaitCoinSyncResponse,

  kStateTimeout,
  kStateInvalidResponse,
  kStateUnexpected,
};

struct JVSIO_Work {
  struct JVSIO_DataClient* data;
  struct JVSIO_SenseClient* sense;
  struct JVSIO_LedClient* led;
  struct JVSIO_TimeClient* time;
  uint8_t nodes;
  uint8_t rx_data[256];
  uint16_t rx_size;
  uint16_t rx_read_ptr;
  uint16_t rx_last_size;
  uint32_t rx_last_tick;
  bool rx_receiving;
  bool rx_escaping;
  bool rx_available;
  bool rx_error;
  uint8_t address[2];
  uint8_t new_address;
  uint8_t tx_data[256];
  uint8_t tx_report_size;
  bool downstream_ready;
  enum JVSIO_CommSupMode comm_mode;
#if !defined(__NO_JVS_HOST__)
  enum State state;
  uint32_t tick;
  uint8_t devices;
  uint8_t target;
  uint8_t players[JVSIO_MAX_DEVICES];
  uint8_t buttons[JVSIO_MAX_DEVICES];
  uint8_t coin_slots[JVSIO_MAX_DEVICES];
  JVSIO_CoinObserver coin_observer;
  uint8_t analog_ch[JVSIO_MAX_DEVICES];  // Analog channels per device.
  uint8_t output_bytes[JVSIO_MAX_DEVICES];  // Bytes that hold a device's outputs.
  uint8_t player_device[JVSIO_MAX_DEVICES];
  uint8_t analog_device[JVSIO_MAX_ANALOG_CHANNELS];
  uint8_t total_player;
  uint8_t coin_state;
  uint8_t sw_state0[4];
  uint8_t sw_state1[4];
  uint8_t analog_channels;
  uint16_t analog_values[JVSIO_MAX_ANALOG_CHANNELS];
  uint32_t coin_time[JVSIO_MAX_DEVICES];  // Last coin detection per slot.
  // Coins already pressed that the board still counts, because it refused to
  // take them off. They would otherwise be pressed again on every poll.
  uint16_t coins_kept[JVSIO_MAX_DEVICES][kMaxCoinSlots];
  // The counts before the first complete poll, which no press belongs to on a
  // board that never takes a coin off.
  uint16_t coins_before[JVSIO_MAX_DEVICES][kMaxCoinSlots];
  // The coin just asked off the counter: its board, 0 once the board agreed,
  // its slot, and the count it was in.
  uint8_t coin_asked_target;
  uint8_t coin_asked_slot;
  uint8_t coin_asked_mask;  // Its player's bit in coin_state.
  uint16_t coin_asked_count;
  uint8_t sync_failures;
  uint8_t step;        // The state the host last worked in.
  uint8_t fault_step;  // The step where startup last failed.
  bool sync_established;
  bool start_answered;  // A valid reply has arrived since the last RESET.
  bool probe_chain;
  struct JVSIO_HostClient* host_client;
#endif
};

static struct JVSIO_Lib lib;
static struct JVSIO_Work work;

enum {
  kHostAddress = 0x00,
  kBroadcastAddress = 0xFF,
  kMarker = 0xD0,
  kSync = 0xE0,
};

static void writeEscapedByte(struct JVSIO_DataClient* client, uint8_t data) {
  if (data == kMarker || data == kSync) {
    client->write(client, kMarker);
    client->write(client, data - 1);
  } else {
    client->write(client, data);
  }
}

static uint8_t getCommandSize(struct JVSIO_Work* work,
                              uint8_t* command,
                              uint8_t len) {
  switch (*command) {
    case kCmdReset:
    case kCmdAddressSet:
      return 2;
    case kCmdIoId:
    case kCmdCommandRev:
    case kCmdJvRev:
    case kCmdProtocolVer:
    case kCmdFunctionCheck:
      return 1;
    case kCmdMainId:
      break;  // handled later
    case kCmdSwInput:
      return 3;
    case kCmdCoinInput:
    case kCmdAnalogInput:
    case kCmdRotaryInput:
      return 2;
    case kCmdKeyCodeInput:
      return 1;
    case kCmdScreenPositionInput:
      return 2;
    case kCmdRetry:
      return 1;
    case kCmdCoinSub:
    case kCmdCoinAdd:
      return 4;
    case kCmdDriverOutput:
      return command[1] + 2;
    case kCmdAnalogOutput:
      return command[1] * 2 + 2;
    case kCmdCharacterOutput:
      return command[1] + 2;
    case kCmdNamco:
      switch (command[4]) {
        case 0x02:
          return 7;
        case 0x14:
          return 12;
        case 0x80:
          return 6;
      }
      return 0;  // not supported
    case kCmdCommSup:
      return 1;
    case kCmdCommChg:
      return 2;
    default:
      work->data->dump(work->data, "unknown command", command, 1);
      return 0;  // not supported
  }
  uint8_t size = 2;
  for (uint8_t i = 1; i < len && command[i]; ++i)
    size++;
  return size;
}

static bool matchAddress(struct JVSIO_Work* work) {
  uint8_t target = work->rx_data[0];
  for (uint8_t i = 0; i < work->nodes; ++i) {
    if (target == work->address[i])
      return true;
  }
  return false;
}

static void senseNotReady(struct JVSIO_Work* work) {
  work->sense->set(work->sense, false);
  work->led->set(work->led, false);
}

static void senseReady(struct JVSIO_Work* work) {
  work->sense->set(work->sense, true);
  work->led->set(work->led, true);
}

static void sendPacket(struct JVSIO_Work* work, const uint8_t* data) {
  work->data->startTransaction(work->data);
  work->data->write(work->data, kSync);
  uint8_t sum = 0;

  for (uint8_t i = 0; i <= data[1]; ++i) {
    sum += data[i];
    writeEscapedByte(work->data, data[i]);
  }
  writeEscapedByte(work->data, sum);
  work->data->endTransaction(work->data);

  work->data->setInput(work->data);
}

static void sendStatus(struct JVSIO_Work* work) {
  // Should not reply if the rx_receiving is reset, e.g. for broadcast commands.
  if (!work->rx_receiving)
    return;

  work->rx_available = false;
  work->rx_receiving = false;

  // Direction should be changed within 100usec from sending/receiving a packet.
  work->data->setOutput(work->data);

  if (work->comm_mode == k115200) {
    // Spec requires 100usec interval at minimum between each packet.
    // But response should be sent within 1msec from the last byte received.
    work->time->delayMicroseconds(work->time, 100);
  }

  // Address is just assigned.
  // This timing to negate the sense signal is subtle. The spec expects this
  // signal should be done in 1msec. This place meets this requiment, but if
  // this action was too quick, the direct upstream client may misunderstand
  // that the last address command was for the upstream client. So, this signal
  // should be changed lately as we can as possible within the spec requiment.
  // However, as described below, sending response packet may take over 1msec.
  // Thus, this is the last place to negate the signal in a simle way.
  if (kBroadcastAddress != work->new_address) {
    for (uint8_t i = 0; i < work->nodes; ++i) {
      if (work->address[i] != kBroadcastAddress)
        continue;
      work->address[i] = work->new_address;
      if (i == (work->nodes - 1))
        senseReady(work);
      break;
    }
    work->new_address = kBroadcastAddress;
  }

  // We can send about 14 bytes per 1msec at maximum. So, it will take over 18
  // msec to send the largest packet. Actual packet will have interval time
  // between each byte. In total, it may take more time.
  sendPacket(work, work->tx_data);
}

static void sendOverflowStatus(struct JVSIO_Work* work) {
  work->tx_data[0] = kHostAddress;
  work->tx_data[1] = 2;
  work->tx_data[2] = 0x04;
  sendStatus(work);
}

static void sendOkStatus(struct JVSIO_Work* work) {
  if (work->tx_report_size > 253)
    return sendOverflowStatus(work);
  work->tx_data[0] = kHostAddress;
  work->tx_data[1] = 2 + work->tx_report_size;
  work->tx_data[2] = 0x01;
  sendStatus(work);
}

static void sendUnknownCommandStatus(struct JVSIO_Work* work) {
  if (work->tx_report_size > 253)
    return sendOverflowStatus(work);
  work->tx_data[0] = kHostAddress;
  work->tx_data[1] = 2 + work->tx_report_size;
  work->tx_data[2] = 0x02;
  sendStatus(work);
}

static void sendSumErrorStatus(struct JVSIO_Work* work) {
  work->tx_data[0] = kHostAddress;
  work->tx_data[1] = 2;
  work->tx_data[2] = 0x03;
  sendStatus(work);
}

static void pushReport(struct JVSIO_Lib* lib, uint8_t report) {
  struct JVSIO_Work* work = lib->work;
  if (work->tx_report_size == 253) {
    sendOverflowStatus(work);
    work->tx_report_size++;
  } else if (work->tx_report_size < 253) {
    work->tx_data[3 + work->tx_report_size] = report;
    work->tx_report_size++;
  }
}

static void sendUnknownStatus(struct JVSIO_Lib* lib) {
  return sendUnknownCommandStatus(lib->work);
}

static void resetReceiveState(struct JVSIO_Work* work, bool error) {
  work->rx_size = 0;
  work->rx_read_ptr = 0;
  work->rx_last_size = 0;
  work->rx_last_tick = 0;
  work->rx_receiving = false;
  work->rx_escaping = false;
  work->rx_available = false;
  work->rx_error = error;
}

static bool appendReceivedByte(struct JVSIO_Work* work, uint8_t data) {
  if (work->rx_size >= sizeof(work->rx_data)) {
    resetReceiveState(work, true);
    return false;
  }
  work->rx_data[work->rx_size++] = data;
  return true;
}

static void receive(struct JVSIO_Work* work) {
  while (!work->rx_available && work->data->available(work->data) > 0) {
    uint8_t data = work->data->read(work->data);
    if (data == kSync) {
      resetReceiveState(work, false);
      work->rx_receiving = true;
      work->downstream_ready = work->sense->isReady(work->sense);
      continue;
    }
    if (!work->rx_receiving)
      continue;
    if (data == kMarker) {
      work->rx_escaping = true;
      continue;
    }
    if (work->rx_escaping) {
      if (!appendReceivedByte(work, (uint8_t)(data + 1))) {
        return;
      }
      work->rx_escaping = false;
    } else {
      if (!appendReceivedByte(work, data)) {
        return;
      }
    }
    // The length byte counts at least the checksum, so 0 is no packet. Its
    // "checksum" would be the length byte itself, and the reply left in
    // rx_data would be parsed again as this one.
    if (work->rx_size == 2 && work->rx_data[1] == 0) {
      resetReceiveState(work, true);
      return;
    }
    // Check for packet completion:
    // 1. Standard: exact match of declared length
    // 2. Workaround: minimum viable packet (for boards with wrong length field)
    bool packet_complete =
        work->rx_size >= 2 &&
        ((uint16_t)work->rx_data[1] + 2u) == work->rx_size;
    if (packet_complete) {
      uint8_t sum = 0;
      for (size_t i = 0; i < (work->rx_size - 1u); ++i)
        sum += work->rx_data[i];
      if ((work->rx_data[0] == kBroadcastAddress &&
           (work->rx_data[2] == kCmdReset ||
            work->rx_data[2] == kCmdCommChg)) ||
          matchAddress(work)) {
        // Broadcasrt or for this device.
        if (work->rx_data[work->rx_size - 1] != sum) {
          // Handles check sum error cases.
          if (work->address[0] == kHostAddress) {
            // Host mode does not need to send an error response back.
            // Set `rx_error` flag instead for later references.
            work->rx_error = true;
          } else {
            sendSumErrorStatus(work);
            work->rx_size = 0;
          }
        } else {
          work->rx_read_ptr = 2;  // Skip address and length
          work->rx_available = true;
          work->tx_report_size = 0;
        }
      } else {
        // For other devices.
        work->rx_size = 0;
      }
    }
  }
}

// Workaround for boards that send fewer bytes than declared in length field.
// Call this after inter-byte timeout to force packet completion.
static void forcePacketComplete(struct JVSIO_Work* work) {
  if (!work->rx_receiving || work->rx_error ||
      work->rx_size < 4 || work->rx_available)
    return;

  // A few boards overstate the length byte. Accept their complete short packet
  // only when its original bytes still carry a valid checksum.
  uint8_t sum = 0;
  for (uint16_t i = 0; i + 1u < work->rx_size; ++i) {
    sum += work->rx_data[i];
  }
  if (sum != work->rx_data[work->rx_size - 1u]) {
    resetReceiveState(work, true);
    return;
  }

  if (matchAddress(work)) {
    const uint8_t actual_len = (uint8_t)(work->rx_size - 2u);
    work->rx_data[1] = actual_len;
    work->rx_read_ptr = 2;
    work->rx_available = true;
    work->tx_report_size = 0;
#if defined(JVS_LIB_DEBUG)
    printf("forcePacketComplete: patched len to %d\n", actual_len);
#endif
  } else {
    resetReceiveState(work, false);
  }
}

static void begin(struct JVSIO_Lib* lib) {
  lib->work->data->setInput(lib->work->data);
  lib->work->sense->begin(lib->work->sense);
  lib->work->led->begin(lib->work->led);
}

static void end(struct JVSIO_Lib* lib) {
  lib->begin = NULL;
  lib->end = NULL;
  lib->getNextCommand = NULL;
}

static uint8_t* getNextCommand(struct JVSIO_Lib* lib,
                               uint8_t* len,
                               uint8_t* node) {
  struct JVSIO_Work* work = lib->work;
  uint8_t i;

  for (;;) {
    receive(work);
    if (!work->rx_available)
      return NULL;

    if (node != NULL) {
      *node = 255;
      for (i = 0; i < work->nodes; ++i) {
        if (work->address[i] == work->rx_data[0])
          *node = i;
      }
    }
    uint8_t max_command_size = work->rx_data[1] - work->rx_read_ptr + 1;
    if (!max_command_size) {
      sendOkStatus(work);
      continue;
    }
    uint8_t command_size = getCommandSize(
        work, &work->rx_data[work->rx_read_ptr], max_command_size);
    if (!command_size) {
      sendUnknownCommandStatus(work);
      continue;
    }
    if (command_size > max_command_size) {
      pushReport(lib, kReportParamErrorNoResponse);
      sendUnknownCommandStatus(work);
      continue;
    }
    switch (work->rx_data[work->rx_read_ptr]) {
      case kCmdReset:
        senseNotReady(work);
        for (i = 0; i < work->nodes; ++i)
          work->address[i] = kBroadcastAddress;
        work->rx_available = false;
        work->rx_receiving = false;
        work->data->dump(work->data, "reset", NULL, 0);
        work->rx_read_ptr += command_size;
        *len = command_size;
        return &work->rx_data[work->rx_read_ptr - command_size];
      case kCmdAddressSet:
        if (work->downstream_ready) {
          work->new_address = work->rx_data[work->rx_read_ptr + 1];
          work->data->dump(work->data, "address",
                           &work->rx_data[work->rx_read_ptr + 1], 1);
        }
        pushReport(lib, kReportOk);
        break;
      case kCmdCommandRev:
        pushReport(lib, kReportOk);
        pushReport(lib, 0x13);
        break;
      case kCmdJvRev:
        pushReport(lib, kReportOk);
        pushReport(lib, 0x30);
        break;
      case kCmdProtocolVer:
        pushReport(lib, kReportOk);
        if (work->data->setCommSupMode &&
            (work->data->setCommSupMode(work->data, k1M, true) ||
             work->data->setCommSupMode(work->data, k3M, true))) {
          // Activate the JVS Dash high speed modes if underlying implementation
          // provides functionalities to upgrade the protocol.
          pushReport(lib, 0x20);
        } else {
          pushReport(lib, 0x10);
        }
        break;
      case kCmdMainId:
        // We may hold the Id to provide it for the client code, but let's just
        // ignore it for now. It seems newer namco boards send this command,
        // e.g. BNGI.;WinArc;Ver"2.2.4";JPN, and expects OK status to proceed.
        pushReport(lib, kReportOk);
        break;
      case kCmdRetry:
        sendStatus(work);
        break;
      case kCmdCommSup:
        pushReport(lib, kReportOk);
        pushReport(
            lib,
            1 | (work->data->setCommSupMode(work->data, k1M, true) ? 2 : 0) |
                (work->data->setCommSupMode(work->data, k3M, true) ? 4 : 0));
        break;
      case kCmdCommChg:
        if (work->data->setCommSupMode(
                work->data, work->rx_data[work->rx_read_ptr + 1], false)) {
          work->comm_mode = work->rx_data[work->rx_read_ptr + 1];
        }
        work->rx_available = false;
        work->rx_receiving = false;
        return NULL;
      case kCmdIoId:
      case kCmdFunctionCheck:
      case kCmdSwInput:
      case kCmdCoinInput:
      case kCmdAnalogInput:
      case kCmdRotaryInput:
      case kCmdKeyCodeInput:
      case kCmdScreenPositionInput:
      case kCmdCoinSub:
      case kCmdDriverOutput:
      case kCmdAnalogOutput:
      case kCmdCharacterOutput:
      case kCmdCoinAdd:
      case kCmdNamco:
        *len = command_size;
        work->rx_read_ptr += command_size;
        return &work->rx_data[work->rx_read_ptr - command_size];
      default:
        sendUnknownCommandStatus(work);
        break;
    }
    work->rx_read_ptr += command_size;
  }
}

#if !defined(__NO_JVS_HOST__)
static bool timeInRange(uint32_t start, uint32_t now, uint32_t duration) {
  uint32_t end = start + duration;
  if (end < start) {
    // The uint32_t value wraps. So, "end < now < start" is out of the range.
    return !(end < now && now < start);
  }
  return start <= now && now <= end;
}

// Inter-byte timeout for incomplete packet detection (ms)
enum { kInterByteTimeout = 20 };

// Polls stay quick. So does asking for one more board, because silence is the
// normal answer there.
static uint32_t responseTimeout(const struct JVSIO_Work* work) {
  if (work->sync_established ||
      (work->state == kStateAddressWaitResponse && work->devices > 1))
    return kResponseTimeout;
  return kStartupResponseTimeout;
}

static uint8_t* receiveStatus(struct JVSIO_Work* work, uint8_t* len) {
  work->address[0] = kHostAddress;
  receive(work);
  if (work->state == kStateUnexpected)
    return NULL;  // A line fault already ended this transaction.

  // Check for inter-byte timeout (workaround for boards with wrong length field)
  uint32_t now = work->time->getTick(work->time);
  if (work->rx_receiving && work->rx_size > 0) {
    if (work->rx_size != work->rx_last_size) {
      // New byte received, update tick
      work->rx_last_tick = now;
      work->rx_last_size = work->rx_size;
    } else if (work->rx_size >= 4 && !work->rx_available) {
      // No new bytes, check if we should force completion
      if (!timeInRange(work->rx_last_tick, now, kInterByteTimeout)) {
        forcePacketComplete(work);
      }
    }
  } else {
    work->rx_last_size = 0;
  }

  if (work->rx_error || !work->rx_available) {
#if defined(JVS_LIB_DEBUG)
    if (work->rx_error)
      printf("receiveStatus: rx_error (checksum?)\n");
#endif
    // The FIFO was read first: a stalled main loop keeps a reply that arrived.
    if (!timeInRange(work->tick, now, responseTimeout(work))) {
      work->state = kStateTimeout;
#if defined(JVS_LIB_DEBUG)
      printf("receiveStatus: TIMEOUT rx_size=%d rx_receiving=%d\n",
             work->rx_size, work->rx_receiving);
#endif
    }
    return NULL;
  }

  *len = work->rx_data[1] - 1;
#if defined(JVS_LIB_DEBUG)
  printf("receiveStatus: len=%d status[0]=%02X\n", *len, work->rx_data[2]);
#endif
  work->rx_size = 0;
  work->rx_available = false;
  work->rx_receiving = false;
  work->rx_last_size = 0;
  work->start_answered = true;
  return &work->rx_data[2];
}

// A failed poll costs that reply. Enumeration clears the board's identity and
// takes over a second, so it waits until replies stay missing.
static bool retrySync(struct JVSIO_Work* work) {
  if (!work->sync_established || ++work->sync_failures >= kMaxSyncFailures)
    return false;
  resetReceiveState(work, false);
  work->state = kStateReady;
  return true;
}

// Every board on the chain has an address: start reading them.
static void finishAddressing(struct JVSIO_Work* work) {
  resetReceiveState(work, false);
  work->target = 1;
  work->state = kStateRequestIoId;
}

// This board's outputs are done: go to the next board, or start polling.
static void finishDriverInit(struct JVSIO_Work* work) {
  if (work->target != work->devices) {
    work->state = kStateRequestDriverInit;
    work->target++;
  } else {
    work->state = kStateReady;
  }
}

// The board with the most players is the panel. A trackball or turntable board
// lists one player of its own and often takes address 1, at the far end of the
// chain, but it is not player 1. Boards alike keep the order of the chain.
static uint8_t firstPlayerOf(const struct JVSIO_Work* work, uint8_t device) {
  uint8_t first = 0;
  for (uint8_t i = 0; i < JVSIO_MAX_DEVICES; ++i) {
    if (work->players[i] > work->players[device] ||
        (i < device && work->players[i] == work->players[device]))
      first += work->players[i];
  }
  return first;
}

// A board may refuse a request for inputs it does not have, which would fail
// the whole poll, so each is asked only for what it lists. One that lists
// nothing is still asked for its Test switch, and may refuse that.
static bool listsInputs(const struct JVSIO_Work* work, uint8_t device) {
  return work->players[device] > 0 || work->coin_slots[device] > 0 ||
         work->analog_ch[device] > 0;
}

static bool asksSwitches(const struct JVSIO_Work* work, uint8_t device) {
  return work->players[device] > 0 || !listsInputs(work, device);
}

// This board has been read: go to the next one, or report the complete poll.
static void finishSync(struct JVSIO_Work* work, struct JVSIO_HostClient* client) {
  if (work->target != work->devices) {
    work->state = kStateRequestSync;
    work->target++;
    return;
  }
  work->state = kStateReady;
  work->sync_established = true;
  work->sync_failures = 0;
  if (client->synced) {
    client->synced(client, work->total_player, work->coin_state,
                   work->sw_state0, work->sw_state1,
                   work->analog_channels, work->analog_values,
                   work->player_device, work->analog_device);
  }
}

// The board still counts the coin it was asked to take off, so it is only
// remembered as pressed. A board that takes none keeps its old coins too, and
// the first refusal is about one of those.
static void keepAskedCoin(struct JVSIO_Work* work, bool takes_none) {
  const uint8_t device = (uint8_t)(work->coin_asked_target - 1u);
  const uint8_t slot = work->coin_asked_slot;
  uint16_t* const kept = &work->coins_kept[device][slot];
  if (takes_none && *kept == 0 && work->coins_before[device][slot] != 0) {
    *kept = work->coins_before[device][slot];
    work->coin_state &= (uint8_t)~work->coin_asked_mask;
  } else {
    ++*kept;
  }
  work->coin_asked_target = 0;
}

static bool host(struct JVSIO_Lib* lib, struct JVSIO_HostClient* client) {
  struct JVSIO_Work* work = lib->work;
  uint8_t* status = 0;
  uint8_t status_len = 0;
  work->host_client = client;
  bool connected = work->sense->isConnected(work->sense);
  if (!connected) {
    if (work->state != kStateDisconnected && client->resetMetadata)
      client->resetMetadata(client);
    work->state = kStateDisconnected;
    work->fault_step = kStateDisconnected;  // Unplugged, so nothing failed.
  }
  if (work->state < kStateTimeout)
    work->step = (uint8_t)work->state;

  switch (work->state) {
    case kStateDisconnected:
      if (connected) {
        work->tick = work->time->getTick(work->time);
        work->state = kStateConnected;
      }
      return false;
    case kStateConnected:
      // Wait til 500[ms] to operate the RESET.
      if (timeInRange(work->tick, work->time->getTick(work->time),
                      kResetInterval)) {
        return false;
      }
      break;
    case kStateResetWaitInterval:
      if (timeInRange(work->tick, work->time->getTick(work->time),
                      kResetRepeatInterval)) {
        return false;
      }
      break;
    case kStateReset2WaitInterval:
      // A board still busy with the RESET would miss its address.
      if (timeInRange(work->tick, work->time->getTick(work->time),
                      kResetSettleInterval)) {
        return false;
      }
      break;
    case kStateReset:
    case kStateReset2:
      if (work->state == kStateReset) {
        if (client->fault)
          client->fault(client, kJvsioFaultBusReset);
        work->start_answered = false;
      }
      if (client->resetMetadata)
        client->resetMetadata(client);
      work->sync_established = false;
      work->sync_failures = 0;
      work->data->dump(0, "RESET", 0, 0);
      work->tx_data[0] = kBroadcastAddress;
      work->tx_data[1] = 3;  // Bytes
      work->tx_data[2] = kCmdReset;
      work->tx_data[3] = 0xd9;  // Magic number.
      work->data->setOutput(work->data);
      sendPacket(work, work->tx_data);
      work->tick = work->time->getTick(work->time);
      work->devices = 0;
      work->total_player = 0;
      work->coin_state = 0;
      // Clear per-device capability arrays for fresh enumeration
      for (uint8_t i = 0; i < JVSIO_MAX_DEVICES; i++) {
        work->players[i] = 0;
        work->buttons[i] = 0;
        work->coin_slots[i] = 0;
        work->analog_ch[i] = 0;
        work->output_bytes[i] = 0;
        work->player_device[i] = 0xff;
        work->coin_time[i] = 0;
      }
      break;
    case kStateAddress:
      if (work->devices >= JVSIO_MAX_DEVICES) {
        finishAddressing(work);
        return false;
      }
      work->tx_data[0] = kBroadcastAddress;
      work->tx_data[1] = 3;  // Bytes
      work->tx_data[2] = kCmdAddressSet;
      work->tx_data[3] = ++work->devices;
      work->data->setOutput(work->data);
      sendPacket(work, work->tx_data);
      work->tick = work->time->getTick(work->time);
      break;
    case kStateAddressWaitResponse:
      status = receiveStatus(work, &status_len);
      if (!status) {
        // An addressed node ignores Set Address, so silence after the first
        // board ends the chain. If sense went low a node did take the address
        // and only its ack was lost, so that restarts enumeration instead.
        if (work->state == kStateTimeout && work->devices > 1 &&
            !work->sense->isReady(work->sense)) {
          work->devices--;
          finishAddressing(work);
        }
        return false;
      }
      if (status_len != 2 || status[0] != 1 || status[1] != 1) {
        work->state = kStateInvalidResponse;
        return false;
      }
      work->tick = work->time->getTick(work->time);
      break;
    case kStateReadyCheck:
#ifndef ADAPT_JVS_SINGLE_NODE
      // A board may take a while to pull sense low after its ack. Probing the
      // next address first would read that late fall as a lost ack and restart
      // enumeration every time, so give it as long as a reply.
      if (work->probe_chain && !work->sense->isReady(work->sense)) {
        if (!timeInRange(work->tick, work->time->getTick(work->time),
                         kSenseSettleTimeout)) {
          // More I/O devices exist. Assign for the next.
          work->state = kStateAddress;
        }
        return false;
      }
#endif
      work->target = 1;
      break;
    case kStateRequestIoId:
      work->tx_data[0] = work->target;
      work->tx_data[1] = 2;  // Bytes
      work->tx_data[2] = kCmdIoId;
      work->data->setOutput(work->data);
      sendPacket(work, work->tx_data);
      work->tick = work->time->getTick(work->time);
      break;
    case kStateWaitIoIdResponse:
      status = receiveStatus(work, &status_len);
      if (!status)
        return false;
      // Relaxed validation for Taito boards that send minimal responses
      if (status_len < 2 || status[0] != 1) {
        work->state = kStateInvalidResponse;
        return false;
      }
      if (client->receiveIoId && status_len > 2)
        client->receiveIoId(client, work->target, &status[2], status_len - 2);
      break;
    // Nothing uses the three version replies, so a board that answers one with
    // "unknown command" is still read.
    case kStateRequestCommandRev:
      work->tx_data[0] = work->target;
      work->tx_data[1] = 2;  // Bytes
      work->tx_data[2] = kCmdCommandRev;
      work->data->setOutput(work->data);
      sendPacket(work, work->tx_data);
      work->tick = work->time->getTick(work->time);
      break;
    case kStateWaitCommandRevResponse:
      status = receiveStatus(work, &status_len);
      if (!status)
        return false;
      if (client->receiveCommandRev && status_len >= 3 && status[0] == 1)
        client->receiveCommandRev(client, work->target, status[2]);
      break;
    case kStateRequestJvRev:
      work->tx_data[0] = work->target;
      work->tx_data[1] = 2;  // Bytes
      work->tx_data[2] = kCmdJvRev;
      work->data->setOutput(work->data);
      sendPacket(work, work->tx_data);
      work->tick = work->time->getTick(work->time);
      break;
    case kStateWaitJvRevResponse:
      status = receiveStatus(work, &status_len);
      if (!status)
        return false;
      if (client->receiveJvRev && status_len >= 3 && status[0] == 1)
        client->receiveJvRev(client, work->target, status[2]);
      break;
    case kStateRequestProtocolVer:
      work->tx_data[0] = work->target;
      work->tx_data[1] = 2;  // Bytes
      work->tx_data[2] = kCmdProtocolVer;
      work->data->setOutput(work->data);
      sendPacket(work, work->tx_data);
      work->tick = work->time->getTick(work->time);
      break;
    case kStateWaitProtocolVerResponse:
      status = receiveStatus(work, &status_len);
      if (!status)
        return false;
      if (client->receiveProtocolVer && status_len >= 3 && status[0] == 1)
        client->receiveProtocolVer(client, work->target, status[2]);
      break;
    case kStateRequestFunctionCheck:
      work->tx_data[0] = work->target;
      work->tx_data[1] = 2;  // Bytes
      work->tx_data[2] = kCmdFunctionCheck;
      work->data->setOutput(work->data);
      sendPacket(work, work->tx_data);
      work->tick = work->time->getTick(work->time);
      break;
    case kStateWaitFunctionCheckResponse:
      status = receiveStatus(work, &status_len);
      if (!status)
        return false;
      // Relaxed validation for Taito boards
      if (status_len < 2 || status[0] != 1) {
        work->state = kStateInvalidResponse;
        return false;
      }
      if (work->target <= JVSIO_MAX_DEVICES && status_len >= 3) {
        // Doesn't support 5+ devices.
        for (uint8_t i = 2; i + 3 < status_len; i += 4) {
          switch (status[i]) {
            case 0x01:
              {
              const uint8_t remaining =
                  work->total_player < 4 ? (uint8_t)(4 - work->total_player) : 0;
              work->players[work->target - 1] =
                  status[i + 1] < remaining ? status[i + 1] : remaining;
              work->buttons[work->target - 1] = status[i + 2];
              work->total_player += work->players[work->target - 1];
              }
              break;
            case 0x02:
              work->coin_slots[work->target - 1] =
                  status[i + 1] < kMaxCoinSlots ? status[i + 1] : kMaxCoinSlots;
              break;
            case 0x03:
              // Analog inputs: store channel count
              work->analog_ch[work->target - 1] =
                  status[i + 1] < JVSIO_MAX_ANALOG_CHANNELS
                      ? status[i + 1]
                      : JVSIO_MAX_ANALOG_CHANNELS;
              break;
            case 0x12:
              // General-purpose outputs: eight fit in a byte
              work->output_bytes[work->target - 1] =
                  (uint8_t)((status[i + 1] + 7) >> 3);
              break;
            default:
              break;
          }
        }
      }
      if (client->receiveFunctionCheck) {
        client->receiveFunctionCheck(client, work->target, &status[2],
                                     status_len - 2);
      }
      if (work->target != work->devices) {
        work->state = kStateRequestIoId;
        work->target++;
        return false;
      }
      work->target = 1;  // Driver init below visits every board.
      break;
    case kStateRequestMainId: {
      // Main ID options:
      // 0 = Skip Main ID (board returned status=02 "unknown command")
      // 1 = JVSIO2USB custom ID
      // 2 = Sega NAOMI style ID
#define MAIN_ID_MODE 0

#if MAIN_ID_MODE == 0
      // Skip Main ID entirely - some boards don't support it
#if defined(JVS_LIB_DEBUG)
      printf("Skipping Main ID (not supported by board)\n");
#endif
      break;
#else
#if MAIN_ID_MODE == 2
      // Try Sega NAOMI style Main ID
      static const char main_id[] = "SEGA ENTERPRISES,LTD.;NAOMI GD-ROM;Ver1.00";
#else
      // Default JVSIO2USB ID
      static const char main_id[] = "JVSIO2USB;Ver1.0";
#endif
      uint8_t id_len = sizeof(main_id);  // includes null terminator
      work->tx_data[0] = work->target;
      work->tx_data[1] = 1 + id_len;  // command + string with null
      work->tx_data[2] = kCmdMainId;
      for (uint8_t i = 0; i < id_len; i++) {
        work->tx_data[3 + i] = main_id[i];
      }
      work->data->setOutput(work->data);
      sendPacket(work, work->tx_data);
      work->tick = work->time->getTick(work->time);
#if defined(JVS_LIB_DEBUG)
      printf("Sent Main ID: %s\n", main_id);
#endif
#endif
      break;
    }
    case kStateWaitMainIdResponse:
#if MAIN_ID_MODE == 0
      // Skipped Main ID, nothing to wait for
      break;
#else
      status = receiveStatus(work, &status_len);
      if (!status)
        return false;
      // Relaxed validation - some boards may not respond or respond differently
      if (status_len >= 2 && status[0] == 1) {
#if defined(JVS_LIB_DEBUG)
        printf("Main ID accepted\n");
#endif
      } else {
#if defined(JVS_LIB_DEBUG)
        printf("Main ID response: len=%d status=%02X (continuing anyway)\n",
               status_len, status_len > 0 ? status[0] : 0);
#endif
      }
      // Continue regardless - not all boards require/support Main ID
      break;
#endif
    case kStateRequestDriverInit: {
      // Initialize optional GPO outputs to the electrically safe OFF state.
      const uint8_t output_bytes = work->output_bytes[work->target - 1];
      if (output_bytes == 0) {
        finishDriverInit(work);
        return false;
      }
      work->tx_data[0] = work->target;
      work->tx_data[1] = (uint8_t)(output_bytes + 3);  // command + count + data + sum
      work->tx_data[2] = kCmdDriverOutput;  // 0x32
      work->tx_data[3] = output_bytes;
      for (uint8_t i = 0; i < output_bytes; ++i)
        work->tx_data[4 + i] = 0;
      work->data->setOutput(work->data);
      sendPacket(work, work->tx_data);
      work->tick = work->time->getTick(work->time);
#if defined(JVS_LIB_DEBUG)
      printf("Sent Driver Init (%d bytes GPO)\n", output_bytes);
#endif
      break;
    }
    case kStateWaitDriverInitResponse:
      status = receiveStatus(work, &status_len);
      if (!status) {
        if (work->state != kStateTimeout)
          return false;
        // No input depends on this reply, so a board that stays silent is
        // still read. Restarting would only bring the same silence again.
        work->fault_step = work->step;
        if (client->fault)
          client->fault(client, work->rx_error ? kJvsioFaultBadReply
                                               : kJvsioFaultTimeout);
        resetReceiveState(work, false);
      }
      // Relaxed validation - continue regardless of response
#if defined(JVS_LIB_DEBUG)
      printf("Driver Init response: len=%d status=%02X\n",
             status_len, status_len > 0 ? status[0] : 0);
#endif
      finishDriverInit(work);
      return false;
    case kStateReady:
      return true;
    case kStateRequestSync: {
      if (work->target == 0 || work->target > work->devices ||
          work->target > 4) {
        work->state = kStateInvalidResponse;
        return false;
      }
      uint8_t target_index = work->target - 1;
      if (target_index == 0) {
        work->coin_state &= (uint8_t)~0x80u;  // Test follows this poll's boards.
        work->analog_channels = 0;
      for (uint8_t i = 0; i < JVSIO_MAX_ANALOG_CHANNELS; ++i)
        work->analog_values[i] = 0;
      for (uint8_t i = 0; i < JVSIO_MAX_ANALOG_CHANNELS; ++i)
        work->analog_device[i] = 0xff;
      }
      uint8_t size = 2;
      work->tx_data[0] = work->target;
      if (asksSwitches(work, target_index)) {
        work->tx_data[size++] = kCmdSwInput;
        work->tx_data[size++] = work->players[target_index];
        work->tx_data[size++] = (work->buttons[target_index] + 7) >> 3;
      }
      if (work->coin_slots[target_index] > 0) {
        work->tx_data[size++] = kCmdCoinInput;
        work->tx_data[size++] = work->coin_slots[target_index];
      }
      // Some boards (like Sega 837-14572) may require polling all capabilities
      if (work->analog_ch[target_index] > 0) {
        work->tx_data[size++] = kCmdAnalogInput;
        work->tx_data[size++] = work->analog_ch[target_index];
      }
      work->tx_data[1] = (uint8_t)(size - 1);  // The commands and the checksum
      work->data->setOutput(work->data);
      sendPacket(work, work->tx_data);
      work->tick = work->time->getTick(work->time);
      break;
    }
    case kStateWaitSyncResponse: {
      status = receiveStatus(work, &status_len);
      if (!status)
        return false;
      if (work->target == 0 || work->target > work->devices ||
          work->target > 4) {
        work->state = kStateInvalidResponse;
        return false;
      }
      uint8_t target_index = work->target - 1;
      uint8_t button_bytes = (work->buttons[target_index] + 7) >> 3;
      // The reply has a section for each request that was sent.
      const bool has_switches = asksSwitches(work, target_index);
      const bool has_coins = work->coin_slots[target_index] > 0;
      const bool has_analog = work->analog_ch[target_index] > 0;
      const uint16_t sw_report_index = 1u;
      const uint16_t test_index = sw_report_index + 1u;
      const uint16_t sw_data_index = test_index + 1u;
      const uint16_t coin_report_index =
          has_switches ? sw_data_index + (uint16_t)button_bytes *
                                             work->players[target_index]
                       : sw_report_index;
      const uint16_t coin_data_index = coin_report_index + 1u;
      const uint16_t analog_report_index =
          has_coins ? coin_data_index +
                          (uint16_t)work->coin_slots[target_index] * 2u
                    : coin_report_index;
      const uint16_t analog_data_index = analog_report_index + 1u;
      const uint16_t required_status_bytes =
          has_analog ? analog_data_index +
                           (uint16_t)work->analog_ch[target_index] * 2u
                     : analog_report_index;
#if defined(JVS_LIB_DEBUG)
      printf("Sync: len=%d buttons=%d coin_at=%d analog_ch=%d data=",
             status_len, work->buttons[target_index], (int)coin_report_index,
             work->analog_ch[target_index]);
      for (uint8_t i = 0; i < status_len && i < 20; i++) {
        printf("%02X ", status[i]);
      }
      printf("\n");
#endif

      // Every requested section must include both its report byte and complete
      // payload before any state is read. This prevents truncated analog or
      // coin replies from being interpreted past the received packet.
      if (required_status_bytes > UINT8_MAX ||
          status_len < required_status_bytes ||
          status[0] != 1 ||
          (has_switches && status[sw_report_index] != 1) ||
          (has_coins && status[coin_report_index] != 1) ||
          (has_analog && status[analog_report_index] != 1)) {
        // A board with only lamps or a rotary has nothing to read. The boards
        // behind it are still polled.
        if (!listsInputs(work, target_index) &&
            (status[0] == 1 || status[0] == 2))
          finishSync(work, client);
        else
          work->state = kStateInvalidResponse;
        return false;
      }
      const uint8_t player_index = firstPlayerOf(work, target_index);
      if (has_switches)
        work->coin_state |= status[test_index] & 0x80;
      for (uint8_t player = 0; player < work->players[target_index]; ++player) {
        const uint8_t slot = (uint8_t)(player_index + player);
        if (slot >= 4) {
          break;
        }
        const uint16_t switch_index =
            sw_data_index + (uint16_t)button_bytes * player;
        work->sw_state0[slot] =
            button_bytes >= 1 ? status[switch_index] : 0;
        work->sw_state1[slot] =
            button_bytes >= 2 ? status[switch_index + 1u] : 0;
        work->player_device[slot] = target_index;
      }
      if (has_analog) {
        uint8_t analog_base = 0;
        for (uint8_t i = 0; i < target_index; ++i)
          analog_base += work->analog_ch[i];
        const uint8_t channels = work->analog_ch[target_index];
        for (uint8_t channel = 0;
             channel < channels && analog_base + channel < JVSIO_MAX_ANALOG_CHANNELS;
             ++channel) {
          const uint16_t index = analog_data_index + (uint16_t)channel * 2u;
          work->analog_values[analog_base + channel] =
              ((uint16_t)status[index] << 8) | status[index + 1];
          work->analog_device[analog_base + channel] = target_index;
        }
        const uint8_t total = analog_base + channels;
        work->analog_channels = total < JVSIO_MAX_ANALOG_CHANNELS
                                    ? total
                                    : JVSIO_MAX_ANALOG_CHANNELS;
      }
      if (work->coin_observer) {
        work->coin_observer(target_index, player_index, work->players[target_index],
                            work->coin_slots[target_index], has_coins ? status + coin_data_index : NULL);
        finishSync(work, client);
        return false;
      }
      // The board's counter queues the coins: one is taken per press, and only
      // once the previous press has been released. A coin slot past the
      // board's players belongs to its last player, not the next board's.
      const uint8_t board_players = work->players[target_index];
      const uint32_t coin_now = work->time->getTick(work->time);
      for (uint8_t coin_slot = 0; !work->sync_established &&
           coin_slot < work->coin_slots[target_index]; ++coin_slot) {
        const uint16_t index = coin_data_index + (uint16_t)coin_slot * 2u;
        work->coins_before[target_index][coin_slot] =
            ((status[index] << 8) | status[index + 1]) & 0x3fff;
      }
      // The answer to the last coin request was lost. The count tells whether
      // the board took that coin off, before another slot asks.
      if (work->coin_asked_target == work->target &&
          work->coin_asked_slot < work->coin_slots[target_index]) {
        const uint16_t index =
            coin_data_index + (uint16_t)work->coin_asked_slot * 2u;
        const uint16_t coin = (status[index] << 8) | status[index + 1];
        if (!(coin & 0x4000)) {
          if ((coin & 0x3fff) >= work->coin_asked_count)
            keepAskedCoin(work, !work->sync_established);
          work->coin_asked_target = 0;
        }
      }
      for (uint8_t coin_slot = 0;
           board_players > 0 && coin_slot < work->coin_slots[target_index];
           ++coin_slot) {
        const uint8_t owner =
            coin_slot < board_players ? coin_slot : (uint8_t)(board_players - 1u);
        const uint8_t slot = (uint8_t)(player_index + owner);
        if (slot >= 4) {
          continue;
        }
        const uint16_t index = coin_data_index + (uint16_t)coin_slot * 2u;
        const uint16_t coin = (status[index] << 8) | status[index + 1];
        // The top bits are 0 for normal and 2 for an unplugged coin meter,
        // which still counts. A jam (1) or a busy counter (3) has no count.
        const bool counted = !(coin & 0x4000);
        const uint16_t count = coin & 0x3fff;
        uint16_t* const kept = &work->coins_kept[target_index][coin_slot];
        if (counted && *kept > count)
          *kept = count;
        const uint8_t mask = (uint8_t)(1u << slot);
        if (work->coin_state & mask) {
          if (!timeInRange(work->coin_time[slot], coin_now, kCoinPressMs)) {
            work->coin_state &= (uint8_t)~mask;
            work->coin_time[slot] = coin_now;
          }
          continue;
        }
        if (timeInRange(work->coin_time[slot], coin_now, kCoinReleaseMs)) {
          continue;
        }
        if (counted && count > *kept) {
          work->coin_state |= mask;
          work->coin_time[slot] = coin_now;
          work->coin_asked_target = work->target;
          work->coin_asked_slot = coin_slot;
          work->coin_asked_mask = mask;
          work->coin_asked_count = count;
          work->tx_data[0] = work->target;
          work->tx_data[1] = 5;  // Bytes
          work->tx_data[2] = kCmdCoinSub;
          work->tx_data[3] = 1 + coin_slot;
          work->tx_data[4] = 0;
          work->tx_data[5] = 1;
          work->data->setOutput(work->data);
          sendPacket(work, work->tx_data);
          work->tick = work->time->getTick(work->time);
          work->state = kStateWaitCoinSyncResponse;
          return false;
        }
      }
      finishSync(work, client);
      return false;
    }
    case kStateWaitCoinSyncResponse:
      status = receiveStatus(work, &status_len);
      if (!status)
        return false;
      if (status[0] == 1 && status_len == 2 && status[1] == 1) {
        work->coin_asked_target = 0;
      } else if (status[0] == 2 || (status[0] == 1 && status_len == 2)) {
        keepAskedCoin(work, true);  // An answer, so no poll was lost.
      } else {
        work->state = kStateInvalidResponse;
        return false;
      }
      finishSync(work, client);
      return false;
    case kStateTimeout:
    case kStateInvalidResponse:
    case kStateUnexpected:
      if (!work->sync_established)
        work->fault_step = work->step;
      if (work->state != kStateUnexpected && client->fault) {
        client->fault(client, work->state == kStateTimeout && !work->rx_error
                                  ? kJvsioFaultTimeout
                                  : kJvsioFaultBadReply);
      }
      if (retrySync(work))
        return false;
      if (!work->sync_established) {
        // A single board that answers every address runs the host to its limit
        // with sense still high, then goes quiet at address 1. The next
        // enumeration reads one board. Any other fault keeps probing the chain.
        if (work->devices >= JVSIO_MAX_DEVICES &&
            !work->sense->isReady(work->sense))
          work->probe_chain = false;
        else if (work->devices <= 1)
          work->probe_chain = true;
      }
      // A cut-off or bad reply leaves the receiver mid-packet. Carried into
      // enumeration, the first noise byte would read as a fault inside it.
      resetReceiveState(work, false);
      work->state = kStateDisconnected;
      return false;
    default:
      break;
  }
  work->state++;
  return false;
}

static void sync(struct JVSIO_Lib* lib) {
  struct JVSIO_Work* work = lib->work;
  if (work->state != kStateReady)
    return;
  work->state = kStateRequestSync;
  work->target = 1;
}
#endif

struct JVSIO_Lib* JVSIO_open(struct JVSIO_DataClient* data,
                             struct JVSIO_SenseClient* sense,
                             struct JVSIO_LedClient* led,
                             struct JVSIO_TimeClient* time,
                             uint8_t nodes) {
  lib.work = &work;
  struct JVSIO_Lib* jvsio = &lib;
  struct JVSIO_Work* work = jvsio->work;

  jvsio->begin = begin;
  jvsio->end = end;
  jvsio->getNextCommand = getNextCommand;
  jvsio->pushReport = pushReport;
  jvsio->sendUnknownStatus = sendUnknownStatus;
#if !defined(__NO_JVS_HOST__)
  jvsio->host = host;
  jvsio->sync = sync;

  work->state = kStateDisconnected;
  work->step = kStateDisconnected;
  work->fault_step = kStateDisconnected;
  work->sync_failures = 0;
  work->sync_established = false;
  work->start_answered = false;
  work->probe_chain = true;
  work->coin_observer = NULL;
  memset(work->coins_kept, 0, sizeof(work->coins_kept));
  memset(work->coins_before, 0, sizeof(work->coins_before));
  work->coin_asked_target = 0;
#endif

  work->data = data;
  work->sense = sense;
  work->led = led;
  work->time = time;
  work->nodes = nodes ? (nodes > 2 ? 2 : nodes) : 1;
  work->rx_size = 0;
  work->rx_read_ptr = 0;
  work->rx_last_size = 0;
  work->rx_last_tick = 0;
  work->rx_receiving = false;
  work->rx_escaping = false;
  work->rx_available = false;
  work->rx_error = false;
  work->new_address = kBroadcastAddress;
  work->tx_report_size = 0;
  work->downstream_ready = false;
  work->comm_mode = k115200;
  work->host_client = NULL;
  for (uint8_t i = 0; i < work->nodes; ++i)
    work->address[i] = kBroadcastAddress;
  return jvsio;
}

void JVSIO_close(struct JVSIO_Lib* lib) {}

#if !defined(__NO_JVS_HOST__)
void JVSIO_setCoinObserver(struct JVSIO_Lib* lib, JVSIO_CoinObserver observer) {
  lib->work->coin_observer = observer;
}

uint8_t JVSIO_getHostState(struct JVSIO_Lib* lib) {
  return (uint8_t)lib->work->state;
}

uint8_t JVSIO_getHostFaultStep(struct JVSIO_Lib* lib) {
  return lib->work->fault_step;
}

bool JVSIO_isHostUnanswered(struct JVSIO_Lib* lib) {
  return lib->work->fault_step == kStateAddressWaitResponse;
}

bool JVSIO_wasHostAnswered(struct JVSIO_Lib* lib) {
  return lib->work->start_answered;
}

bool JVSIO_isHostDisplaySafe(struct JVSIO_Lib* lib) {
  if (!lib || !lib->work) {
    return false;
  }

  switch (lib->work->state) {
    case kStateDisconnected:
    case kStateConnected:
    case kStateResetWaitInterval:
    case kStateReset2WaitInterval:
      return true;
    default:
      return false;
  }
}

void JVSIO_resetHost(struct JVSIO_Lib* lib) {
  if (!lib || !lib->work) {
    return;
  }
  struct JVSIO_Work* work = lib->work;
  if (work->host_client && work->host_client->resetMetadata)
    work->host_client->resetMetadata(work->host_client);
  resetReceiveState(work, false);
  work->state = kStateDisconnected;
  work->tick = work->time->getTick(work->time);
  work->devices = 0;
  work->target = 0;
}

bool JVSIO_isReceivingPacket(struct JVSIO_Lib* lib) {
  return lib && lib->work && lib->work->rx_receiving;
}

void JVSIO_abortTransaction(struct JVSIO_Lib* lib) {
  if (!lib || !lib->work) {
    return;
  }
  struct JVSIO_Work* work = lib->work;
  if (!work->sync_established) {
    work->fault_step = work->step;
    JVSIO_resetHost(lib);
    return;
  }
  resetReceiveState(work, false);
  work->state = kStateUnexpected;
}
#endif
