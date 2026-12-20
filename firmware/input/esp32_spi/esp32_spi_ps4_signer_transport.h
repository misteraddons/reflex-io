#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "esp32_spi_protocol.h"

// RP2040 side of the ESP32-offloaded PS4 nonce signature. Kept free of
// Arduino calls so host tests drive it against the real ESP32 signer.
//
// An ESP32 that sets ESP32_SPI_PS4_SIGN_CAP_SESSION_HOLD in a zero-length
// response keeps the session across heartbeats flagged SIGNER_HOLD. With it,
// requests alternate with normal bridge transactions and polls for the
// finished signature are spaced, so Bluetooth input keeps flowing while the
// RSA operation runs. Without it (earlier ESP32 images) every transaction
// carries a signer request, as before.
constexpr uint32_t kEsp32SpiPs4SignerProbeTimeoutMs = 150;
constexpr uint32_t kEsp32SpiPs4SignerOperationTimeoutMs = 3000;
constexpr uint32_t kEsp32SpiPs4SignerPollIntervalMs = 4;

struct Esp32SpiPs4SignerTransport {
  bool active;
  bool ready;
  bool failed;
  bool response_seen;
  bool interleave;
  bool last_was_request;
  bool polled;
  uint8_t sequence;
  uint8_t stage;
  uint32_t started_at_ms;
  uint32_t last_poll_ms;
  uint32_t duration_us;
  uint8_t rsa_n[256];
  uint8_t rsa_e[256];
  uint8_t rsa_p[128];
  uint8_t rsa_q[128];
  uint8_t nonce[256];
  uint8_t signature[256];
};

using Esp32SpiCrc16Function = uint16_t (*)(const uint8_t*, size_t);

constexpr uint8_t kEsp32SpiPs4SignerPollStage =
    ESP32_SPI_PS4_SIGN_KEY_CHUNKS + ESP32_SPI_PS4_SIGN_NONCE_CHUNKS;
constexpr uint8_t kEsp32SpiPs4SignerDoneStage =
    kEsp32SpiPs4SignerPollStage + ESP32_SPI_PS4_SIGN_SIGNATURE_CHUNKS;

// The heartbeat of a transaction that skips a request must carry SIGNER_HOLD.
inline bool esp32SpiPs4SignerHoldActive(
    const Esp32SpiPs4SignerTransport& signer) {
  return signer.active && signer.interleave;
}

// Queued control commands wait while a held session runs: only a heartbeat
// can carry SIGNER_HOLD, and any other packet ends the ESP32 session.
inline bool esp32SpiPs4SignerDefersControl(
    const Esp32SpiPs4SignerTransport& signer) {
  return esp32SpiPs4SignerHoldActive(signer);
}

// True when this transaction carries `request`; false lets it carry a normal
// control packet or heartbeat.
inline bool esp32SpiPs4SignerBuildRequest(
    Esp32SpiPs4SignerTransport& signer, Esp32SpiPs4SignRequest& request,
    uint32_t now_ms, Esp32SpiCrc16Function crc16) {
  if (!signer.active) {
    signer.last_was_request = false;
    return false;
  }
  const uint32_t elapsedMs =
      static_cast<uint32_t>(now_ms - signer.started_at_ms);
  const uint32_t timeoutMs = signer.response_seen
      ? kEsp32SpiPs4SignerOperationTimeoutMs
      : kEsp32SpiPs4SignerProbeTimeoutMs;
  if (elapsedMs >= timeoutMs) {
    signer.active = false;
    signer.failed = true;
    signer.last_was_request = false;
    return false;
  }
  const bool polling = signer.stage >= kEsp32SpiPs4SignerPollStage;
  if (signer.interleave) {
    // The response to the previous request arrives in this transaction.
    if (signer.last_was_request) {
      signer.last_was_request = false;
      return false;
    }
    if (polling && signer.polled &&
        static_cast<uint32_t>(now_ms - signer.last_poll_ms) <
            kEsp32SpiPs4SignerPollIntervalMs) {
      return false;
    }
  }

  request = {};
  request.magic = ESP32_SPI_PS4_SIGN_REQUEST_MAGIC;
  request.version = ESP32_SPI_BRIDGE_VERSION;
  request.sequence = signer.sequence;
  request.chunk = signer.stage;
  if (signer.stage < ESP32_SPI_PS4_SIGN_KEY_CHUNKS) {
    request.operation = ESP32_SPI_PS4_SIGN_OP_KEY;
    request.length = ESP32_SPI_PS4_SIGN_CHUNK_SIZE;
    switch (signer.stage) {
      case 0:
      case 1:
        memcpy(request.data,
               signer.rsa_n + signer.stage * ESP32_SPI_PS4_SIGN_CHUNK_SIZE,
               request.length);
        break;
      case 2:
      case 3:
        memcpy(request.data,
               signer.rsa_e +
                   (signer.stage - 2u) * ESP32_SPI_PS4_SIGN_CHUNK_SIZE,
               request.length);
        break;
      case 4:
        memcpy(request.data, signer.rsa_p, request.length);
        break;
      case 5:
        memcpy(request.data, signer.rsa_q, request.length);
        break;
    }
  } else if (!polling) {
    request.operation = ESP32_SPI_PS4_SIGN_OP_NONCE;
    request.chunk =
        static_cast<uint8_t>(signer.stage - ESP32_SPI_PS4_SIGN_KEY_CHUNKS);
    request.length = ESP32_SPI_PS4_SIGN_CHUNK_SIZE;
    memcpy(request.data,
           signer.nonce + request.chunk * ESP32_SPI_PS4_SIGN_CHUNK_SIZE,
           request.length);
  } else {
    request.operation = ESP32_SPI_PS4_SIGN_OP_POLL;
    request.chunk =
        static_cast<uint8_t>(signer.stage - kEsp32SpiPs4SignerPollStage);
    signer.polled = true;
    signer.last_poll_ms = now_ms;
  }
  request.crc16 = crc16(
      reinterpret_cast<const uint8_t*>(&request),
      sizeof(request) - sizeof(request.crc16));
  signer.last_was_request = true;
  return true;
}

// Returns true when `rx_bytes` holds a signer response (consumed, so not a
// bridge packet), whether or not it matched the session.
inline bool esp32SpiPs4SignerHandleResponse(
    Esp32SpiPs4SignerTransport& signer, const uint8_t* rx_bytes,
    Esp32SpiCrc16Function crc16) {
  Esp32SpiPs4SignResponse response{};
  memcpy(&response, rx_bytes, sizeof(response));
  if (response.magic != ESP32_SPI_PS4_SIGN_RESPONSE_MAGIC) {
    return false;
  }
  if (response.version != ESP32_SPI_BRIDGE_VERSION ||
      response.length > ESP32_SPI_PS4_SIGN_CHUNK_SIZE ||
      crc16(reinterpret_cast<const uint8_t*>(&response),
            sizeof(response) - sizeof(response.crc16)) != response.crc16) {
    return true;
  }
  if (!signer.active || response.sequence != signer.sequence) {
    return true;
  }

  uint8_t expectedOperation = ESP32_SPI_PS4_SIGN_OP_POLL;
  uint8_t expectedChunk =
      static_cast<uint8_t>(signer.stage - kEsp32SpiPs4SignerPollStage);
  if (signer.stage < ESP32_SPI_PS4_SIGN_KEY_CHUNKS) {
    expectedOperation = ESP32_SPI_PS4_SIGN_OP_KEY;
    expectedChunk = signer.stage;
  } else if (signer.stage < kEsp32SpiPs4SignerPollStage) {
    expectedOperation = ESP32_SPI_PS4_SIGN_OP_NONCE;
    expectedChunk =
        static_cast<uint8_t>(signer.stage - ESP32_SPI_PS4_SIGN_KEY_CHUNKS);
  }
  if (response.operation != expectedOperation ||
      response.chunk != expectedChunk) {
    return true;
  }

  signer.response_seen = true;
  signer.duration_us = response.duration_us;
  if (response.length == 0 &&
      (response.data[0] & ESP32_SPI_PS4_SIGN_CAP_SESSION_HOLD) != 0) {
    signer.interleave = true;
  }
  if (response.status == ESP32_SPI_PS4_SIGN_STATUS_ERROR) {
    signer.active = false;
    signer.failed = true;
    return true;
  }
  if (expectedOperation != ESP32_SPI_PS4_SIGN_OP_POLL) {
    if (response.status == ESP32_SPI_PS4_SIGN_STATUS_ACK) {
      ++signer.stage;
    }
    return true;
  }
  if (response.status == ESP32_SPI_PS4_SIGN_STATUS_BUSY) {
    return true;
  }
  if (response.status != ESP32_SPI_PS4_SIGN_STATUS_READY ||
      response.length != ESP32_SPI_PS4_SIGN_CHUNK_SIZE) {
    return true;
  }

  memcpy(signer.signature + expectedChunk * ESP32_SPI_PS4_SIGN_CHUNK_SIZE,
         response.data, response.length);
  ++signer.stage;
  signer.polled = false;
  if (signer.stage == kEsp32SpiPs4SignerDoneStage) {
    signer.active = false;
    signer.ready = true;
  }
  return true;
}
