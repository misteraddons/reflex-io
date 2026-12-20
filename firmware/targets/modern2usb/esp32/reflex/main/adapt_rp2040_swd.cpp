#include "adapt_rp2040_swd.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "driver/gpio.h"
#include "esp_cpu.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mbedtls/pk.h"
#include "mbedtls/sha256.h"
#include "soc/gpio_reg.h"
#include "soc/soc.h"

#include "../../../../../core/modern2usb_update_policy.h"
#include "../../../../../core/modern2usb_update_trust.h"
#include "../../../../../input/esp32_spi/esp32_spi_protocol.h"
#include "adapt_rp2040_swd_ops.h"
#include "adapt_rp2040_update.h"
#include "adapt_swd.h"

#ifndef ADAPT_ESP32_RP2040_SWCLK
#define ADAPT_ESP32_RP2040_SWCLK -1
#endif
#ifndef ADAPT_ESP32_RP2040_SWDIO
#define ADAPT_ESP32_RP2040_SWDIO -1
#endif

namespace {

constexpr const char* kTag = "rp2040_swd";
// About 0.5 us per half period at 240 MHz: SWCLK stays at or under 1 MHz.
constexpr uint32_t kHalfPeriodCycles = 120;
constexpr uint32_t kChunkBytes = 8u * 1024u;
constexpr uint32_t kHashChunkBytes = 4096u;
constexpr uint32_t kTaskStackBytes = 6144;
constexpr uint32_t kYieldEveryMs = 20;

portMUX_TYPE statusLock = portMUX_INITIALIZER_UNLOCKED;
AdaptRp2040SwdStatus status{};
TaskHandle_t jobTask = nullptr;
uint32_t jobStartedAtMs = 0;

uint32_t nowMs() {
  return static_cast<uint32_t>(esp_timer_get_time() / 1000);
}

void copyText(char* out, size_t size, const char* text) {
  snprintf(out, size, "%s", text != nullptr ? text : "");
}

class EspSwdPort {
 public:
  EspSwdPort(int clk, int dio) : clk_(clk), dio_(dio) {}

  bool begin() {
    gpio_config_t config = {};
    config.pin_bit_mask = (1ULL << clk_) | (1ULL << dio_);
    config.mode = GPIO_MODE_INPUT_OUTPUT;
    config.pull_up_en = GPIO_PULLUP_DISABLE;
    config.pull_down_en = GPIO_PULLDOWN_DISABLE;
    config.intr_type = GPIO_INTR_DISABLE;
    if (gpio_config(&config) != ESP_OK) return false;
    set(clk_, true);
    enable(clk_, true);
    set(dio_, true);
    enable(dio_, true);
    return true;
  }

  // Leave both RP2040 debug pins undriven.
  void end() {
    enable(dio_, false);
    enable(clk_, false);
    gpio_config_t config = {};
    config.pin_bit_mask = (1ULL << clk_) | (1ULL << dio_);
    config.mode = GPIO_MODE_INPUT;
    config.pull_up_en = GPIO_PULLUP_DISABLE;
    config.pull_down_en = GPIO_PULLDOWN_DISABLE;
    config.intr_type = GPIO_INTR_DISABLE;
    (void)gpio_config(&config);
  }

  void clkLow() { set(clk_, false); }
  void clkHigh() { set(clk_, true); }
  void dioOut(bool level) {
    set(dio_, level);
    enable(dio_, true);
  }
  void dioRelease() { enable(dio_, false); }
  bool dioRead() {
    const uint32_t value = dio_ < 32 ? REG_READ(GPIO_IN_REG)
                                     : REG_READ(GPIO_IN1_REG);
    return (value >> (dio_ % 32)) & 1u;
  }
  void halfPeriod() {
    const uint32_t start = esp_cpu_get_cycle_count();
    while (esp_cpu_get_cycle_count() - start < kHalfPeriodCycles) {
    }
  }

 private:
  static void set(int pin, bool level) {
    const uint32_t bit = 1u << (pin % 32);
    if (pin < 32) {
      REG_WRITE(level ? GPIO_OUT_W1TS_REG : GPIO_OUT_W1TC_REG, bit);
    } else {
      REG_WRITE(level ? GPIO_OUT1_W1TS_REG : GPIO_OUT1_W1TC_REG, bit);
    }
  }
  static void enable(int pin, bool on) {
    const uint32_t bit = 1u << (pin % 32);
    if (pin < 32) {
      REG_WRITE(on ? GPIO_ENABLE_W1TS_REG : GPIO_ENABLE_W1TC_REG, bit);
    } else {
      REG_WRITE(on ? GPIO_ENABLE1_W1TS_REG : GPIO_ENABLE1_W1TC_REG, bit);
    }
  }

  int clk_;
  int dio_;
};

struct EspEnv {
  uint32_t lastYieldMs = 0;
  uint32_t nowMs() { return ::nowMs(); }
  void sleepMs(uint32_t ms) {
    const TickType_t ticks = pdMS_TO_TICKS(ms);
    vTaskDelay(ticks > 0 ? ticks : 1);
    lastYieldMs = ::nowMs();
  }
  void yield() {
    if (::nowMs() - lastYieldMs >= kYieldEveryMs) sleepMs(1);
  }
};

struct StatusProgress {
  void progress(uint32_t done, uint32_t total) {
    portENTER_CRITICAL(&statusLock);
    status.done_bytes = done;
    status.total_bytes = total;
    portEXIT_CRITICAL(&statusLock);
  }
};

// The payload of the staged signed package, padded to whole pages as the UF2
// converter pads (adapt_rp2040_swd::kPadByte).
class StagedSource {
 public:
  StagedSource(FILE* file, uint32_t payloadSize)
      : file_(file), payloadSize_(payloadSize) {}

  bool read(uint32_t offset, uint8_t* out, size_t length) {
    memset(out, adapt_rp2040_swd::kPadByte, length);
    if (offset >= payloadSize_) return true;
    const size_t available = payloadSize_ - offset < length
                                 ? payloadSize_ - offset
                                 : length;
    return fseek(file_, static_cast<long>(offset), SEEK_SET) == 0 &&
           fread(out, 1, available, file_) == available;
  }

 private:
  FILE* file_;
  uint32_t payloadSize_;
};

bool verifySignature(const uint8_t digest[32], const uint8_t* signature) {
  const char* keys[] = {reflex_update_trust::kCurrentPublicKeyPem,
                        reflex_update_trust::kNextPublicKeyPem};
  for (const char* pem : keys) {
    if (pem == nullptr || pem[0] == '\0') continue;
    mbedtls_pk_context key;
    mbedtls_pk_init(&key);
    const bool ok =
        mbedtls_pk_parse_public_key(
            &key, reinterpret_cast<const unsigned char*>(pem),
            strlen(pem) + 1) == 0 &&
        mbedtls_pk_get_type(&key) == MBEDTLS_PK_RSA &&
        mbedtls_pk_get_bitlen(&key) ==
            REFLEX_RP2040_UPDATE_SIGNATURE_SIZE * 8 &&
        mbedtls_pk_verify(&key, MBEDTLS_MD_SHA256, digest, 32, signature,
                          REFLEX_RP2040_UPDATE_SIGNATURE_SIZE) == 0;
    mbedtls_pk_free(&key);
    if (ok) return true;
  }
  return false;
}

// Hash and CRC the payload, check the release signature the RP2040 would
// check (only while signatures are on, modern2usb_update_policy.h), and
// report the padded primary size and its CRC.
bool checkPackage(FILE* file, uint32_t packageSize, uint32_t* payloadSize,
                  uint32_t* primarySize, uint32_t* primaryCrc,
                  const char** failure) {
  constexpr bool kRequireSignature = reflex_update_policy::kRequireSignature;
  constexpr uint32_t kTrailerSize =
      kRequireSignature ? REFLEX_RP2040_UPDATE_SIGNATURE_TRAILER_SIZE : 0;
  if (packageSize <= kTrailerSize) {
    *failure = "staged package is too small";
    return false;
  }
  const uint32_t payload = packageSize - kTrailerSize;
  const uint32_t padded = adapt_rp2040_swd::roundUp(
      payload, adapt_rp2040_swd::kPageBytes);
  if (!adapt_rp2040_swd::primarySizeValid(padded)) {
    *failure = "staged image does not fit the primary slot";
    return false;
  }
  uint8_t* buffer = static_cast<uint8_t*>(malloc(kHashChunkBytes));
  if (buffer == nullptr) {
    *failure = "not enough memory to check the package";
    return false;
  }
  mbedtls_sha256_context sha;
  mbedtls_sha256_init(&sha);
  bool ok = mbedtls_sha256_starts(&sha, 0) == 0 &&
            fseek(file, 0, SEEK_SET) == 0;
  uint32_t crc = 0xFFFFFFFFu;
  for (uint32_t offset = 0; ok && offset < payload;
       offset += kHashChunkBytes) {
    const size_t length = payload - offset < kHashChunkBytes
                              ? payload - offset
                              : kHashChunkBytes;
    ok = fread(buffer, 1, length, file) == length &&
         mbedtls_sha256_update(&sha, buffer, length) == 0;
    if (ok) crc = adapt_rp2040_swd::crc32Update(crc, buffer, length);
    if ((offset / kHashChunkBytes) % 16 == 15) vTaskDelay(1);
  }
  uint8_t digest[32] = {};
  ok = ok && mbedtls_sha256_finish(&sha, digest) == 0;
  mbedtls_sha256_free(&sha);
  uint32_t signatureLength = 0;
  ok = ok &&
       (!kRequireSignature ||
        (fread(buffer, 1, REFLEX_RP2040_UPDATE_SIGNATURE_SIZE, file) ==
             REFLEX_RP2040_UPDATE_SIGNATURE_SIZE &&
         fread(&signatureLength, 1, sizeof(signatureLength), file) ==
             sizeof(signatureLength) &&
         signatureLength == REFLEX_RP2040_UPDATE_SIGNATURE_SIZE));
  if (!ok) {
    free(buffer);
    *failure = "staged package could not be read";
    return false;
  }
  const bool signatureOk =
      !kRequireSignature || verifySignature(digest, buffer);
  free(buffer);
  if (!signatureOk) {
    *failure = "release signature is invalid";
    return false;
  }
  crc = adapt_rp2040_swd::crc32Pad(crc, padded - payload);
  *payloadSize = payload;
  *primarySize = padded;
  *primaryCrc = ~crc;
  return true;
}

using Port = EspSwdPort;
using Dap = adapt_swd::Dap<Port>;
using Target = adapt_rp2040_swd::Target<Dap, EspEnv>;

void finish(adapt_swd::Status result, const char* stage, const char* detail) {
  portENTER_CRITICAL(&statusLock);
  status.state = result == adapt_swd::Status::Ok ? ADAPT_RP_SWD_DONE
                                                 : ADAPT_RP_SWD_FAILED;
  status.elapsed_ms = nowMs() - jobStartedAtMs;
  copyText(status.result, sizeof(status.result),
           adapt_swd::statusName(result));
  copyText(status.stage, sizeof(status.stage), stage);
  copyText(status.detail, sizeof(status.detail), detail);
  portEXIT_CRITICAL(&statusLock);
  ESP_LOGI(kTag, "%s: %s at %s (%s)",
           adaptRp2040SwdActionName(status.action),
           adapt_swd::statusName(result), stage, detail);
}

void runFlash(Target& target) {
  const char* path = nullptr;
  uint32_t packageSize = 0;
  if (!adaptRp2040UpdateLendStaged(&path, &packageSize)) {
    finish(adapt_swd::Status::BadId, "package",
           "no verified staged RP2040 package");
    return;
  }
  FILE* file = fopen(path, "rb");
  uint32_t payloadSize = 0;
  uint32_t primarySize = 0;
  uint32_t primaryCrc = 0;
  const char* failure = "staged package could not be opened";
  if (file == nullptr ||
      !checkPackage(file, packageSize, &payloadSize, &primarySize,
                    &primaryCrc, &failure)) {
    if (file != nullptr) fclose(file);
    adaptRp2040UpdateReturnStaged();
    finish(adapt_swd::Status::BadId, "package", failure);
    return;
  }
  portENTER_CRITICAL(&statusLock);
  status.image_size = primarySize;
  status.image_crc32 = primaryCrc;
  portEXIT_CRITICAL(&statusLock);
  uint32_t* buffer = static_cast<uint32_t*>(malloc(kChunkBytes));
  if (buffer == nullptr) {
    fclose(file);
    adaptRp2040UpdateReturnStaged();
    finish(adapt_swd::Status::Timeout, "memory", "no chunk buffer");
    return;
  }
  StagedSource source(file, payloadSize);
  StatusProgress progress;
  const adapt_swd::Status result = target.writePrimary(
      source, primarySize, primaryCrc, buffer, kChunkBytes, progress);
  free(buffer);
  fclose(file);
  adaptRp2040UpdateReturnStaged();
  finish(result, target.stage(),
         result == adapt_swd::Status::Ok
             ? "primary slot and recovery override written; RP2040 rebooted"
             : "write stopped; the RP2040 is left halted or in its bootrom");
}

void jobMain(void* parameter) {
  const auto action = static_cast<AdaptRp2040SwdAction>(
      reinterpret_cast<uintptr_t>(parameter));
  Port port(ADAPT_ESP32_RP2040_SWCLK, ADAPT_ESP32_RP2040_SWDIO);
  Dap dap(port);
  EspEnv env;
  Target target(dap, env);
  const bool pinsReady = port.begin();
  if (!pinsReady) {
    finish(adapt_swd::Status::NoAck, "pins", "SWD GPIO setup failed");
  }
  switch (pinsReady ? action : ADAPT_RP_SWD_ACTION_NONE) {
    case ADAPT_RP_SWD_ACTION_NONE:
      break;
    case ADAPT_RP_SWD_ACTION_INFO: {
      adapt_rp2040_swd::Info info;
      const adapt_swd::Status result = target.readInfo(&info);
      portENTER_CRITICAL(&statusLock);
      status.dpidr = info.dpidr;
      status.target_id = info.targetId;
      status.cpuid = info.cpuid;
      status.chip_id = info.chipId;
      status.dhcsr = info.dhcsr;
      portEXIT_CRITICAL(&statusLock);
      finish(result, target.stage(), "identified; nothing changed");
      break;
    }
    case ADAPT_RP_SWD_ACTION_RESET:
      finish(target.reset(), target.stage(), "watchdog reboot requested");
      break;
    case ADAPT_RP_SWD_ACTION_BOOTSEL:
      finish(target.enterBootsel(), target.stage(),
             "reset_to_usb_boot called on the halted core");
      break;
    case ADAPT_RP_SWD_ACTION_FLASH:
      runFlash(target);
      break;
    default:
      finish(adapt_swd::Status::BadId, "action", "unknown action");
      break;
  }
  port.end();
  portENTER_CRITICAL(&statusLock);
  status.ctrl_stat = dap.lastCtrlStat();
  jobTask = nullptr;
  portEXIT_CRITICAL(&statusLock);
  vTaskDelete(nullptr);
}

}  // namespace

bool adaptRp2040SwdSupported() {
  return ADAPT_ESP32_RP2040_SWCLK >= 0 && ADAPT_ESP32_RP2040_SWDIO >= 0;
}

bool adaptRp2040SwdBusy() {
  portENTER_CRITICAL(&statusLock);
  const bool busy = jobTask != nullptr;
  portEXIT_CRITICAL(&statusLock);
  return busy;
}

bool adaptRp2040SwdStart(AdaptRp2040SwdAction action, char* error,
                         size_t errorSize) {
  auto refuse = [&](const char* why) {
    if (error != nullptr && errorSize > 0) copyText(error, errorSize, why);
    return false;
  };
  if (!adaptRp2040SwdSupported()) return refuse("SWD pins not configured");
  if (action < ADAPT_RP_SWD_ACTION_INFO ||
      action > ADAPT_RP_SWD_ACTION_FLASH) {
    return refuse("unknown action");
  }
  if (adaptRp2040UpdateMaintenanceActive()) {
    return refuse("an RP2040 update is in progress");
  }
  portENTER_CRITICAL(&statusLock);
  if (jobTask != nullptr) {
    portEXIT_CRITICAL(&statusLock);
    return refuse("another SWD action is running");
  }
  status = {};
  status.state = ADAPT_RP_SWD_RUNNING;
  status.action = action;
  copyText(status.stage, sizeof(status.stage), "starting");
  jobStartedAtMs = nowMs();
  // Reserve the slot before the task exists so a second start is refused.
  jobTask = reinterpret_cast<TaskHandle_t>(1);
  portEXIT_CRITICAL(&statusLock);
  ESP_LOGI(kTag, "starting %s", adaptRp2040SwdActionName(action));
  TaskHandle_t created = nullptr;
  if (xTaskCreate(jobMain, "rp2040_swd", kTaskStackBytes,
                  reinterpret_cast<void*>(static_cast<uintptr_t>(action)),
                  tskIDLE_PRIORITY + 2, &created) != pdPASS) {
    portENTER_CRITICAL(&statusLock);
    jobTask = nullptr;
    status.state = ADAPT_RP_SWD_FAILED;
    copyText(status.detail, sizeof(status.detail), "task not created");
    portEXIT_CRITICAL(&statusLock);
    return refuse("SWD task could not start");
  }
  portENTER_CRITICAL(&statusLock);
  if (jobTask == reinterpret_cast<TaskHandle_t>(1)) jobTask = created;
  portEXIT_CRITICAL(&statusLock);
  return true;
}

AdaptRp2040SwdStatus adaptRp2040SwdStatus() {
  portENTER_CRITICAL(&statusLock);
  AdaptRp2040SwdStatus snapshot = status;
  if (snapshot.state == ADAPT_RP_SWD_RUNNING) {
    snapshot.elapsed_ms = nowMs() - jobStartedAtMs;
  }
  portEXIT_CRITICAL(&statusLock);
  return snapshot;
}

const char* adaptRp2040SwdActionName(AdaptRp2040SwdAction action) {
  switch (action) {
    case ADAPT_RP_SWD_ACTION_INFO: return "info";
    case ADAPT_RP_SWD_ACTION_RESET: return "reset";
    case ADAPT_RP_SWD_ACTION_BOOTSEL: return "bootsel";
    case ADAPT_RP_SWD_ACTION_FLASH: return "flash";
    default: return "none";
  }
}

const char* adaptRp2040SwdStateName(AdaptRp2040SwdState state) {
  switch (state) {
    case ADAPT_RP_SWD_RUNNING: return "running";
    case ADAPT_RP_SWD_DONE: return "done";
    case ADAPT_RP_SWD_FAILED: return "failed";
    default: return "idle";
  }
}

AdaptRp2040SwdAction adaptRp2040SwdParseAction(const char* text) {
  if (text == nullptr) return ADAPT_RP_SWD_ACTION_NONE;
  if (strcmp(text, "info") == 0) return ADAPT_RP_SWD_ACTION_INFO;
  if (strcmp(text, "reset") == 0) return ADAPT_RP_SWD_ACTION_RESET;
  if (strcmp(text, "bootsel") == 0) return ADAPT_RP_SWD_ACTION_BOOTSEL;
  if (strcmp(text, "flash") == 0) return ADAPT_RP_SWD_ACTION_FLASH;
  return ADAPT_RP_SWD_ACTION_NONE;
}
