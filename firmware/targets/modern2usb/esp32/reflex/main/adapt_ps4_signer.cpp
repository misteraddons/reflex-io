#include "adapt_ps4_signer.h"

#include <string.h>

#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mbedtls/rsa.h"
#include "mbedtls/platform_util.h"
#include "mbedtls/sha256.h"

#include "adapt_checksum.h"

namespace {

constexpr uint8_t kAllKeyChunks =
    static_cast<uint8_t>((1u << ESP32_SPI_PS4_SIGN_KEY_CHUNKS) - 1u);
constexpr uint8_t kAllNonceChunks =
    static_cast<uint8_t>((1u << ESP32_SPI_PS4_SIGN_NONCE_CHUNKS) - 1u);
constexpr UBaseType_t kSignerTaskPriority = 3;
constexpr BaseType_t kSignerTaskCore = 0;
// A held session may span interleaved bridge transactions for at most this
// long; the RP2040 gives up after 3 s. Afterwards the key is wiped as before.
constexpr int64_t kSessionHoldLimitUs = 5000000;

portMUX_TYPE signerMux = portMUX_INITIALIZER_UNLOCKED;
TaskHandle_t signerTaskHandle = nullptr;
Esp32SpiPs4SignResponse response = {};
bool responseActive = false;
uint8_t activeSequence = 0;
int64_t sessionStartedUs = 0;
uint8_t keyChunkMask = 0;
uint8_t nonceChunkMask = 0;
bool signBusy = false;
bool signReady = false;
bool signError = false;
uint32_t signDurationUs = 0;
uint8_t rsaN[256] = {};
uint8_t rsaE[256] = {};
uint8_t rsaP[128] = {};
uint8_t rsaQ[128] = {};
uint8_t nonce[256] = {};
uint8_t signature[256] = {};

uint16_t crc16CcittFalse(const uint8_t* data, size_t length) {
  return adapt_checksum::crc16CcittFalse(data, length);
}

bool validRequest(const Esp32SpiPs4SignRequest& request) {
  if (request.magic != ESP32_SPI_PS4_SIGN_REQUEST_MAGIC ||
      request.version != ESP32_SPI_BRIDGE_VERSION ||
      request.sequence == 0 ||
      request.length > ESP32_SPI_PS4_SIGN_CHUNK_SIZE) {
    return false;
  }
  return crc16CcittFalse(
             reinterpret_cast<const uint8_t*>(&request),
             sizeof(request) - sizeof(request.crc16)) == request.crc16;
}

void publishResponseLocked(
    const Esp32SpiPs4SignRequest& request, uint8_t status,
    const uint8_t* data = nullptr, uint8_t length = 0) {
  response = {};
  response.magic = ESP32_SPI_PS4_SIGN_RESPONSE_MAGIC;
  response.version = ESP32_SPI_BRIDGE_VERSION;
  response.sequence = request.sequence;
  response.operation = request.operation;
  response.chunk = request.chunk;
  response.status = status;
  response.length = length;
  response.duration_us = signDurationUs;
  if (data != nullptr && length != 0) {
    memcpy(response.data, data, length);
  } else {
    // Zero-length responses advertise what this signer supports.
    response.data[0] = ESP32_SPI_PS4_SIGN_CAP_SESSION_HOLD;
  }
  response.crc16 = crc16CcittFalse(
      reinterpret_cast<const uint8_t*>(&response),
      sizeof(response) - sizeof(response.crc16));
  responseActive = true;
}

int espRandom(void*, unsigned char* output, size_t length) {
  esp_fill_random(output, length);
  return 0;
}

void resetSessionLocked(bool wipeKey);

void signerTask(void*) {
  while (true) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

    uint8_t localN[256] = {};
    uint8_t localE[256] = {};
    uint8_t localP[128] = {};
    uint8_t localQ[128] = {};
    uint8_t localNonce[256] = {};
    uint8_t localSignature[256] = {};
    uint8_t sequence = 0;
    portENTER_CRITICAL(&signerMux);
    sequence = activeSequence;
    const bool maySign =
        signBusy && keyChunkMask == kAllKeyChunks &&
        nonceChunkMask == kAllNonceChunks;
    if (maySign) {
      memcpy(localN, rsaN, sizeof(localN));
      memcpy(localE, rsaE, sizeof(localE));
      memcpy(localP, rsaP, sizeof(localP));
      memcpy(localQ, rsaQ, sizeof(localQ));
      memcpy(localNonce, nonce, sizeof(localNonce));
    }
    portEXIT_CRITICAL(&signerMux);
    if (!maySign) continue;

    const int64_t startedUs = esp_timer_get_time();
    uint8_t hash[32] = {};
    int result = mbedtls_sha256(
        localNonce, sizeof(localNonce), hash, 0);
    mbedtls_rsa_context rsa;
    mbedtls_rsa_init(&rsa);
    if (result == 0) {
      result = mbedtls_rsa_import_raw(
          &rsa,
          localN, sizeof(localN),
          localP, sizeof(localP),
          localQ, sizeof(localQ),
          nullptr, 0,
          localE, sizeof(localE));
    }
    if (result == 0) result = mbedtls_rsa_complete(&rsa);
    if (result == 0) result = mbedtls_rsa_check_privkey(&rsa);
    if (result == 0) {
      mbedtls_rsa_set_padding(
          &rsa, MBEDTLS_RSA_PKCS_V21, MBEDTLS_MD_SHA256);
      result = mbedtls_rsa_rsassa_pss_sign(
          &rsa, espRandom, nullptr, MBEDTLS_MD_SHA256,
          sizeof(hash), hash, localSignature);
    }
    mbedtls_rsa_free(&rsa);
    const uint32_t durationUs =
        static_cast<uint32_t>(esp_timer_get_time() - startedUs);

    portENTER_CRITICAL(&signerMux);
    if (activeSequence == sequence && signBusy) {
      signDurationUs = durationUs;
      signBusy = false;
      signReady = result == 0;
      signError = result != 0;
      if (signReady) {
        memcpy(signature, localSignature, sizeof(signature));
      }
    } else if (activeSequence == 0 && signBusy) {
      // The session ended while RSA ran (endSessionLocked): discard the
      // result and wipe the key now, as an idle end would have.
      resetSessionLocked(true);
    }
    portEXIT_CRITICAL(&signerMux);
    mbedtls_platform_zeroize(localN, sizeof(localN));
    mbedtls_platform_zeroize(localE, sizeof(localE));
    mbedtls_platform_zeroize(localP, sizeof(localP));
    mbedtls_platform_zeroize(localQ, sizeof(localQ));
    mbedtls_platform_zeroize(localNonce, sizeof(localNonce));
    mbedtls_platform_zeroize(localSignature, sizeof(localSignature));
    mbedtls_platform_zeroize(hash, sizeof(hash));
  }
}

void resetSessionLocked(bool wipeKey) {
  activeSequence = 0;
  keyChunkMask = 0;
  nonceChunkMask = 0;
  signBusy = false;
  signReady = false;
  signError = false;
  signDurationUs = 0;
  memset(nonce, 0, sizeof(nonce));
  memset(signature, 0, sizeof(signature));
  if (wipeKey) {
    memset(rsaN, 0, sizeof(rsaN));
    memset(rsaE, 0, sizeof(rsaE));
    memset(rsaP, 0, sizeof(rsaP));
    memset(rsaQ, 0, sizeof(rsaQ));
  }
}

}  // namespace

void adaptPs4SignerInit() {
  if (signerTaskHandle != nullptr) return;
  const BaseType_t created = xTaskCreatePinnedToCore(
      signerTask, "adapt_ps4_sign", 12288, nullptr,
      kSignerTaskPriority, &signerTaskHandle, kSignerTaskCore);
  if (created != pdPASS) {
    signerTaskHandle = nullptr;
  }
}

bool adaptPs4SignerHandleRequest(const Esp32SpiPs4SignRequest& request) {
  if (!validRequest(request)) return false;

  portENTER_CRITICAL(&signerMux);
  if (request.operation == ESP32_SPI_PS4_SIGN_OP_CANCEL) {
    resetSessionLocked(true);
    publishResponseLocked(request, ESP32_SPI_PS4_SIGN_STATUS_ACK);
    portEXIT_CRITICAL(&signerMux);
    return true;
  }

  if (request.operation == ESP32_SPI_PS4_SIGN_OP_KEY) {
    if (request.chunk >= ESP32_SPI_PS4_SIGN_KEY_CHUNKS ||
        request.length != ESP32_SPI_PS4_SIGN_CHUNK_SIZE) {
      publishResponseLocked(request, ESP32_SPI_PS4_SIGN_STATUS_ERROR);
      portEXIT_CRITICAL(&signerMux);
      return true;
    }
    if (request.chunk == 0 && activeSequence != request.sequence) {
      resetSessionLocked(true);
      activeSequence = request.sequence;
      sessionStartedUs = esp_timer_get_time();
    }
    if (activeSequence != request.sequence || signBusy) {
      publishResponseLocked(request, ESP32_SPI_PS4_SIGN_STATUS_ERROR);
      portEXIT_CRITICAL(&signerMux);
      return true;
    }
    switch (request.chunk) {
      case 0:
      case 1:
        memcpy(rsaN + request.chunk * ESP32_SPI_PS4_SIGN_CHUNK_SIZE,
               request.data, request.length);
        break;
      case 2:
      case 3:
        memcpy(rsaE + (request.chunk - 2u) *
                         ESP32_SPI_PS4_SIGN_CHUNK_SIZE,
               request.data, request.length);
        break;
      case 4:
        memcpy(rsaP, request.data, request.length);
        break;
      case 5:
        memcpy(rsaQ, request.data, request.length);
        break;
      default:
        break;
    }
    keyChunkMask |= static_cast<uint8_t>(1u << request.chunk);
    publishResponseLocked(request, ESP32_SPI_PS4_SIGN_STATUS_ACK);
    portEXIT_CRITICAL(&signerMux);
    return true;
  }

  if (request.operation == ESP32_SPI_PS4_SIGN_OP_NONCE) {
    if (activeSequence != request.sequence ||
        keyChunkMask != kAllKeyChunks ||
        request.chunk >= ESP32_SPI_PS4_SIGN_NONCE_CHUNKS ||
        request.length != ESP32_SPI_PS4_SIGN_CHUNK_SIZE) {
      publishResponseLocked(request, ESP32_SPI_PS4_SIGN_STATUS_ERROR);
      portEXIT_CRITICAL(&signerMux);
      return true;
    }
    memcpy(nonce + request.chunk * ESP32_SPI_PS4_SIGN_CHUNK_SIZE,
           request.data, request.length);
    nonceChunkMask |= static_cast<uint8_t>(1u << request.chunk);
    if (nonceChunkMask == kAllNonceChunks &&
        !signBusy && !signReady && !signError) {
      signBusy = true;
      if (signerTaskHandle != nullptr) {
        xTaskNotifyGive(signerTaskHandle);
      } else {
        signBusy = false;
        signError = true;
      }
    }
    publishResponseLocked(request, ESP32_SPI_PS4_SIGN_STATUS_ACK);
    portEXIT_CRITICAL(&signerMux);
    return true;
  }

  if (request.operation == ESP32_SPI_PS4_SIGN_OP_POLL) {
    if (activeSequence != request.sequence ||
        request.chunk >= ESP32_SPI_PS4_SIGN_SIGNATURE_CHUNKS) {
      publishResponseLocked(request, ESP32_SPI_PS4_SIGN_STATUS_ERROR);
    } else if (signReady) {
      publishResponseLocked(
          request, ESP32_SPI_PS4_SIGN_STATUS_READY,
          signature + request.chunk * ESP32_SPI_PS4_SIGN_CHUNK_SIZE,
          ESP32_SPI_PS4_SIGN_CHUNK_SIZE);
    } else if (signBusy) {
      publishResponseLocked(request, ESP32_SPI_PS4_SIGN_STATUS_BUSY);
    } else {
      publishResponseLocked(request, ESP32_SPI_PS4_SIGN_STATUS_ERROR);
    }
    portEXIT_CRITICAL(&signerMux);
    return true;
  }

  publishResponseLocked(request, ESP32_SPI_PS4_SIGN_STATUS_ERROR);
  portEXIT_CRITICAL(&signerMux);
  return true;
}

bool adaptPs4SignerResponseActive() {
  portENTER_CRITICAL(&signerMux);
  const bool active = responseActive;
  portEXIT_CRITICAL(&signerMux);
  return active;
}

void adaptPs4SignerCopyResponse(Esp32SpiPs4SignResponse& output) {
  portENTER_CRITICAL(&signerMux);
  output = response;
  portEXIT_CRITICAL(&signerMux);
}

namespace {

void endSessionLocked() {
  responseActive = false;
  if (!signBusy) {
    resetSessionLocked(true);
  } else {
    // The RSA call cannot be cancelled mid-operation. Invalidate its sequence;
    // the worker discards the result and wipes the key when it returns.
    activeSequence = 0;
  }
}

}  // namespace

void adaptPs4SignerHandleNonSignerPacket() {
  portENTER_CRITICAL(&signerMux);
  endSessionLocked();
  portEXIT_CRITICAL(&signerMux);
}

void adaptPs4SignerHandleHeldPacket() {
  const int64_t nowUs = esp_timer_get_time();
  portENTER_CRITICAL(&signerMux);
  // The response for the previous request has crossed the wire; let this
  // transaction's MISO carry a normal bridge packet again.
  responseActive = false;
  if (activeSequence == 0 ||
      nowUs - sessionStartedUs > kSessionHoldLimitUs) {
    endSessionLocked();
  }
  portEXIT_CRITICAL(&signerMux);
}

#if defined(ADAPT_PS4_SIGNER_TEST_HOOKS)
bool adaptPs4SignerTestKeyResident(bool* busy) {
  portENTER_CRITICAL(&signerMux);
  uint8_t any = 0;
  for (uint8_t value : rsaN) any |= value;
  for (uint8_t value : rsaE) any |= value;
  for (uint8_t value : rsaP) any |= value;
  for (uint8_t value : rsaQ) any |= value;
  if (busy != nullptr) *busy = signBusy;
  portEXIT_CRITICAL(&signerMux);
  return any != 0;
}
#endif
