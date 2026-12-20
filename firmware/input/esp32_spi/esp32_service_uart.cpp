#include "../../product_config.h"

#include "esp32_service_uart.h"
#include "Input_Esp32Spi.h"

#include <Adafruit_TinyUSB.h>
#include <string.h>

#if defined(ARDUINO_ARCH_RP2040) && !defined(ARDUINO_ARCH_MBED)
#include <hardware/gpio.h>
#include <hardware/watchdog.h>
#endif

#include "../../core/rp2040_update_rollback.h"
#include "../../core/serial_command_parser.h"
#include "../../core/usb_device_lock.h"
#include "../../platform/buzzer.h"
#include "esp32_spi_link_recovery.h"

#if defined(ADAPT_CAP_ESP32_CONTROLLER_BRIDGE) && \
    defined(PIN_ESP32_TX) && defined(PIN_ESP32_RX) && \
    defined(PIN_ESP32_GPIO0) && defined(PIN_ESP32_EN)

namespace {

#if defined(ADAPT_ESP32_SERVICE_SHARES_UART1)
#define ESP32_SERVICE_SERIAL Serial2
#else
#define ESP32_SERVICE_SERIAL Serial1
#endif

constexpr uint32_t kEsp32ServiceBaud = 115200;
// Match esptool's ROM-loader synchronization tolerance. The ESP32 can emit
// its "waiting for download" banner after the first request has already been
// transmitted, especially immediately after an RP2040 firmware reboot.
constexpr uint8_t kRomSyncResetAttempts = 5;
constexpr uint8_t kRomSyncPacketAttempts = 5;
constexpr uint32_t kRomSyncAttemptWindowMs = 100;
constexpr uint32_t kRomSyncRetryDelayMs = 50;
// Keep the reset reason, panic backtrace, and the HID transaction immediately
// before it. A 1 KiB tail only retained the ESP-IDF boot banner after the DS4
// caused the bridge to restart.
constexpr size_t kCaptureSize = 4096;
constexpr uint8_t kManagementCdcInstance = 0;
constexpr size_t kBridgeChunkSize = 256;
// Windows can take tens of seconds to release and reopen a composite CDC
// interface after the management handle hands it to esptool. Keep the raw
// bridge armed across that driver recovery window; once any host byte arrives,
// the shorter active-transfer idle watchdog takes over.
constexpr uint32_t kBridgeStartTimeoutMs = 60000;
constexpr uint32_t kBridgeIdleTimeoutMs = 30000;
constexpr uint32_t kBridgeMaximumDurationMs = 900000;

enum class BridgeExitReason : uint8_t {
  None,
  StartTimeout,
  ActiveIdleTimeout,
  MaximumDuration,
};

bool initialized = false;
#if defined(ADAPT_ESP32_SERVICE_SHARES_UART1) && defined(ADAPT_SHARED_UART1_DEFAULT_DEBUG)
Esp32SharedUart1Owner sharedUart1Owner = Esp32SharedUart1Owner::DebugCh340;
#else
Esp32SharedUart1Owner sharedUart1Owner = Esp32SharedUart1Owner::Esp32Service;
#endif
bool bridgeActive = false;
bool bridgeDebugUartHost = false;
bool bridgeSawHostTraffic = false;
uint32_t bridgeStartedAtMs = 0;
uint32_t bridgeLastActivityAtMs = 0;
BridgeExitReason bridgeLastExitReason = BridgeExitReason::None;
uint32_t receivedBytes = 0;
uint32_t transmittedBytes = 0;
uint8_t capture[kCaptureSize] = {};
size_t captureLength = 0;
size_t captureWrite = 0;
// Hold-offs for the automatic hung-ESP32 reset.
constexpr uint32_t kDeliberateResetHoldMs = 30000;
bool deliberateResetSeen = false;
uint32_t deliberateResetAtMs = 0;
bool bootloaderHold = false;
bool uartByteSeen = false;
uint32_t lastUartByteAtMs = 0;
bool binaryUartByteSeen = false;
uint32_t lastBinaryUartByteAtMs = 0;

bool commandEquals(const char* command, const char* expected) {
  return serialTextEqualsExact(command, expected);
}

bool commandStartsWith(const char* command, const char* expected) {
  char* remainder = nullptr;
  return serialCommandStartsWith(command, expected, &remainder);
}

bool portalStatusCommand(const char* command) {
  return commandEquals(command, "ESP32 PORTAL") ||
         commandEquals(command, "ESP32 PORTAL STATUS") ||
         commandEquals(command, "ESP32 WIFI") ||
         commandEquals(command, "ESP32 WIFI STATUS") ||
         commandEquals(command, "PORTAL") ||
         commandEquals(command, "PORTAL STATUS") ||
         commandEquals(command, "WEB") ||
         commandEquals(command, "WEB STATUS") ||
         commandEquals(command, "WIFI") ||
         commandEquals(command, "WIFI STATUS");
}

bool portalCredentialsCommand(const char* command) {
  return commandEquals(command, "ESP32 PORTAL CREDENTIALS") ||
         commandEquals(command, "ESP32 WIFI CREDENTIALS") ||
         commandEquals(command, "PORTAL CREDENTIALS") ||
         commandEquals(command, "WEB CREDENTIALS") ||
         commandEquals(command, "WIFI CREDENTIALS");
}

bool portalStartCommand(const char* command) {
  return commandEquals(command, "ESP32 PORTAL START") ||
         commandEquals(command, "ESP32 WIFI START") ||
         commandEquals(command, "PORTAL START") ||
         commandEquals(command, "WEB START") ||
         commandEquals(command, "WIFI START");
}

bool portalStopCommand(const char* command) {
  return commandEquals(command, "ESP32 PORTAL STOP") ||
         commandEquals(command, "ESP32 WIFI STOP") ||
         commandEquals(command, "PORTAL STOP") ||
         commandEquals(command, "WEB STOP") ||
         commandEquals(command, "WIFI STOP");
}

bool wifiSetupCommand(const char* command) {
  return commandEquals(command, "ESP32 PORTAL SETUP") ||
         commandEquals(command, "ESP32 WIFI SETUP") ||
         commandEquals(command, "PORTAL SETUP") ||
         commandEquals(command, "WEB SETUP") ||
         commandEquals(command, "WIFI SETUP");
}

bool wifiForgetConfirmedCommand(const char* command) {
  return commandEquals(command, "ESP32 WIFI FORGET CONFIRM") ||
         commandEquals(command, "WIFI FORGET CONFIRM");
}

bool wifiForgetUnconfirmedCommand(const char* command) {
  return commandEquals(command, "ESP32 WIFI FORGET") ||
         commandEquals(command, "WIFI FORGET");
}

bool wifiConfigHexCommand(const char* command) {
  return commandStartsWith(command, "ESP32 WIFI CONFIGHEX") ||
         commandStartsWith(command, "WIFI CONFIGHEX");
}

bool wifiRequiresSetupPortalCommand(const char* command) {
  return commandStartsWith(command, "ESP32 WIFI SCAN") ||
         commandStartsWith(command, "ESP32 WIFI NETWORKS") ||
         commandStartsWith(command, "ESP32 WIFI CONFIG") ||
         commandStartsWith(command, "ESP32 WIFI CONNECT") ||
         commandStartsWith(command, "ESP32 WIFI SET") ||
         commandStartsWith(command, "ESP32 WIFI SSID") ||
         commandStartsWith(command, "ESP32 WIFI CREDENTIALS") ||
         commandStartsWith(command, "WIFI SCAN") ||
         commandStartsWith(command, "WIFI NETWORKS") ||
         commandStartsWith(command, "WIFI CONFIG") ||
         commandStartsWith(command, "WIFI CONNECT") ||
         commandStartsWith(command, "WIFI SET") ||
         commandStartsWith(command, "WIFI SSID") ||
         commandStartsWith(command, "WIFI CREDENTIALS");
}

void printHexByte(Print& out, uint8_t value) {
  if (value < 0x10) out.print('0');
  out.print(value, HEX);
}

void captureByte(uint8_t value) {
  uartByteSeen = true;
  lastUartByteAtMs = millis();
  if (esp32UartByteLooksBinary(value)) {
    binaryUartByteSeen = true;
    lastBinaryUartByteAtMs = lastUartByteAtMs;
  }
  capture[captureWrite] = value;
  captureWrite = (captureWrite + 1) % kCaptureSize;
  if (captureLength < kCaptureSize) {
    captureLength++;
  }
}

bool btOutputTraceCommand(const char* command) {
  return commandEquals(command, "BT OUTPUT TRACE") ||
         commandEquals(command, "BT OUTPUT TRACE CLEAR") ||
         commandEquals(command, "BT OUTPUT TRACE ON") ||
         commandEquals(command, "BT OUTPUT TRACE OFF");
}

bool traceResponseLine(const char* line) {
  return strncmp(line, "BTOUTTRACE ", 11) == 0 ||
         strncmp(line, "OK:BT_OUTPUT_TRACE_", 19) == 0 ||
         strncmp(line, "ERR:BT_OUTPUT_TRACE_", 20) == 0;
}

bool traceResponseComplete(const char* command, const char* line) {
  if (commandEquals(command, "BT OUTPUT TRACE")) {
    return strncmp(line, "BTOUTTRACE END ", 15) == 0;
  }
  return strncmp(line, "OK:BT_OUTPUT_TRACE_", 19) == 0 ||
         strncmp(line, "ERR:BT_OUTPUT_TRACE_", 20) == 0;
}

bool esp32OtaCommand(const char* command) {
  char* remainder = nullptr;
  return serialCommandStartsWith(command, "ESP32 OTA", &remainder) &&
         (remainder != nullptr) && (*remainder == '\0' || *remainder != '\0');
}

void forwardEsp32OtaCommand(const char* command, Print& out) {
  if (bridgeActive) {
    out.println(F("ERR:ESP32_OTA_UART_BUSY"));
    return;
  }
  if (rp2040UpdateRollbackTrialActive()) {
    out.println(F("ERR:ESP32_OTA_RP2040_TRIAL"));
    return;
  }

  while (ESP32_SERVICE_SERIAL.available() > 0) {
    const int raw = ESP32_SERVICE_SERIAL.read();
    if (raw < 0) break;
    captureByte(static_cast<uint8_t>(raw));
    ++receivedBytes;
  }

  const size_t commandLength = strlen(command);
  size_t sent = 0;
  while (sent < commandLength) {
    const size_t chunk = (commandLength - sent) > 64u ? 64u : (commandLength - sent);
    ESP32_SERVICE_SERIAL.write(
        reinterpret_cast<const uint8_t*>(command + sent), chunk);
    sent += chunk;
    #if defined(ARDUINO_ARCH_RP2040) && !defined(ARDUINO_ARCH_MBED)
    TinyUSB_Device_Task();
    if (!rp2040UpdateRollbackTrialOwnsWatchdog()) watchdog_update();
    #else
    TinyUSBDevice.task();
    #endif
  }
  ESP32_SERVICE_SERIAL.write('\n');
  ESP32_SERVICE_SERIAL.flush();
  transmittedBytes += static_cast<uint32_t>(commandLength + 1u);

  constexpr size_t kOtaLineSize = 320;
  constexpr uint32_t kOtaResponseTimeoutMs = 10000;
  char line[kOtaLineSize] = {};
  size_t lineLength = 0;
  bool discardLine = false;
  bool complete = false;
  const uint32_t startedAtMs = millis();
  while (!complete &&
         static_cast<uint32_t>(millis() - startedAtMs) <
             kOtaResponseTimeoutMs) {
    while (ESP32_SERVICE_SERIAL.available() > 0) {
      const int raw = ESP32_SERVICE_SERIAL.read();
      if (raw < 0) break;
      const uint8_t byte = static_cast<uint8_t>(raw);
      captureByte(byte);
      ++receivedBytes;
      if (byte == '\r') continue;
      if (byte != '\n') {
        if (!discardLine && lineLength + 1u < sizeof(line)) {
          line[lineLength++] = static_cast<char>(byte);
        } else {
          discardLine = true;
        }
        continue;
      }
      if (!discardLine && lineLength != 0) {
        line[lineLength] = '\0';
        if (strncmp(line, "OK:ESP32_OTA", 12) == 0 ||
            strncmp(line, "ERR:ESP32_OTA", 13) == 0) {
          out.println(line);
          complete = true;
        }
      }
      lineLength = 0;
      discardLine = false;
    }
    if (!complete) {
      #if defined(ARDUINO_ARCH_RP2040) && !defined(ARDUINO_ARCH_MBED)
      TinyUSB_Device_Task();
      if (!rp2040UpdateRollbackTrialOwnsWatchdog()) watchdog_update();
      #else
      TinyUSBDevice.task();
      #endif
      delay(1);
    }
  }
  if (!complete) out.println(F("ERR:ESP32_OTA_TIMEOUT"));
}

void forwardWifiConfigHexCommand(const char* command, Print& out) {
  if (bridgeActive) {
    out.println(F("ERR:ESP32_WIFI_CONFIG_UART_BUSY"));
    return;
  }

  while (ESP32_SERVICE_SERIAL.available() > 0) {
    const int raw = ESP32_SERVICE_SERIAL.read();
    if (raw < 0) break;
    captureByte(static_cast<uint8_t>(raw));
    ++receivedBytes;
  }

  const size_t commandLength = strlen(command);
  ESP32_SERVICE_SERIAL.write(reinterpret_cast<const uint8_t*>(command), commandLength);
  ESP32_SERVICE_SERIAL.write('\n');
  ESP32_SERVICE_SERIAL.flush();
  transmittedBytes += static_cast<uint32_t>(commandLength + 1u);

  constexpr size_t kResponseLineSize = 128;
  constexpr uint32_t kResponseTimeoutMs = 1500;
  char line[kResponseLineSize] = {};
  size_t lineLength = 0;
  bool discardLine = false;
  bool complete = false;
  const uint32_t startedAtMs = millis();
  while (!complete &&
         static_cast<uint32_t>(millis() - startedAtMs) <
             kResponseTimeoutMs) {
    while (ESP32_SERVICE_SERIAL.available() > 0) {
      const int raw = ESP32_SERVICE_SERIAL.read();
      if (raw < 0) break;
      const uint8_t byte = static_cast<uint8_t>(raw);
      captureByte(byte);
      ++receivedBytes;
      if (byte == '\r') continue;
      if (byte != '\n') {
        if (!discardLine && lineLength + 1u < sizeof(line)) {
          line[lineLength++] = static_cast<char>(byte);
        } else {
          discardLine = true;
        }
        continue;
      }
      if (!discardLine && lineLength != 0) {
        line[lineLength] = '\0';
        if (strncmp(line, "OK:ESP32_WIFI_CONFIG_",
                    strlen("OK:ESP32_WIFI_CONFIG_")) == 0 ||
            strncmp(line, "ERR:ESP32_WIFI_CONFIG_",
                    strlen("ERR:ESP32_WIFI_CONFIG_")) == 0) {
          out.println(line);
          complete = true;
        }
      }
      lineLength = 0;
      discardLine = false;
    }
    if (!complete) delay(1);
  }
  if (!complete) out.println(F("ERR:ESP32_WIFI_CONFIG_TIMEOUT"));
}

void forwardBtOutputTraceCommand(const char* command, Print& out) {
  if (bridgeActive) {
    out.println(F("ERR:BT_OUTPUT_TRACE_UART_BUSY"));
    return;
  }

  // Discard only unread console bytes. They remain preserved in the ordinary
  // capture ring, while the response parser below owns UART RX synchronously.
  while (ESP32_SERVICE_SERIAL.available() > 0) {
    const int raw = ESP32_SERVICE_SERIAL.read();
    if (raw < 0) break;
    captureByte(static_cast<uint8_t>(raw));
    ++receivedBytes;
  }

  const size_t commandLength = strlen(command);
  ESP32_SERVICE_SERIAL.write(reinterpret_cast<const uint8_t*>(command), commandLength);
  ESP32_SERVICE_SERIAL.write('\n');
  ESP32_SERVICE_SERIAL.flush();
  transmittedBytes += static_cast<uint32_t>(commandLength + 1u);

  constexpr size_t kTraceLineSize = 320;
  constexpr uint32_t kTraceResponseTimeoutMs = 1000;
  char line[kTraceLineSize] = {};
  size_t lineLength = 0;
  bool discardLine = false;
  bool complete = false;
  const uint32_t startedAtMs = millis();
  while (!complete &&
         static_cast<uint32_t>(millis() - startedAtMs) <
             kTraceResponseTimeoutMs) {
    while (ESP32_SERVICE_SERIAL.available() > 0) {
      const int raw = ESP32_SERVICE_SERIAL.read();
      if (raw < 0) break;
      const uint8_t byte = static_cast<uint8_t>(raw);
      captureByte(byte);
      ++receivedBytes;
      if (byte == '\r') continue;
      if (byte != '\n') {
        if (!discardLine && lineLength + 1u < sizeof(line)) {
          line[lineLength++] = static_cast<char>(byte);
        } else {
          discardLine = true;
        }
        continue;
      }
      if (!discardLine && lineLength != 0) {
        line[lineLength] = '\0';
        if (traceResponseLine(line)) out.println(line);
        complete = traceResponseComplete(command, line);
      }
      lineLength = 0;
      discardLine = false;
    }
    if (!complete) delay(1);
  }
  if (!complete) out.println(F("ERR:BT_OUTPUT_TRACE_TIMEOUT"));
}

uint8_t capturedByteAt(size_t logicalIndex) {
  const size_t start = (captureWrite + kCaptureSize - captureLength) % kCaptureSize;
  return capture[(start + logicalIndex) % kCaptureSize];
}

bool captureContainsRomSyncResponse() {
  for (size_t index = 0; index + 2 < captureLength; ++index) {
    if (capturedByteAt(index) == 0xC0 &&
        capturedByteAt(index + 1) == 0x01 &&
        capturedByteAt(index + 2) == 0x08) {
      return true;
    }
  }
  return false;
}

void serviceNativeUsbAndEsp32Uart(bool drainEsp32Uart) {
  // Resetting the ESP32 must never interrupt the RP2040's native management
  // CDC device. Service TinyUSB explicitly instead of relying on delay()'s
  // platform-specific yield behavior. Arduino-Pico also services tud_task()
  // from USB IRQ context, so use its mutex-protected entry point instead of
  // calling TinyUSBDevice.task() directly.
  #if defined(ARDUINO_ARCH_RP2040) && !defined(ARDUINO_ARCH_MBED)
  TinyUSB_Device_Task();
  watchdog_update();
  #else
  TinyUSBDevice.task();
  #endif
  if (drainEsp32Uart) {
    esp32ServiceUartTask();
  }
}

void keepNativeUsbAliveFor(uint32_t durationMs, bool drainEsp32Uart) {
  const uint32_t startedAtMs = millis();
  while ((millis() - startedAtMs) < durationMs) {
    serviceNativeUsbAndEsp32Uart(drainEsp32Uart);
    delay(1);
  }
}

void resetEsp32(bool bootloader, bool deliberate = true) {
  if (deliberate) {
    deliberateResetSeen = true;
    deliberateResetAtMs = millis();
    // The ROM loader stays until someone resets the ESP32 again; never
    // pulse it out from under a flashing tool.
    bootloaderHold = bootloader;
  }
  // GPIO0 must be released before EN rises for application recovery. Keeping
  // it low would immediately return an abandoned bridge to the ROM loader.
  digitalWrite(PIN_ESP32_GPIO0, bootloader ? LOW : HIGH);
  digitalWrite(PIN_ESP32_EN, LOW);
  keepNativeUsbAliveFor(50, false);
  digitalWrite(PIN_ESP32_EN, HIGH);
  keepNativeUsbAliveFor(100, true);
  // GPIO0 is sampled at reset. Release it afterward so later resets run the
  // application unless BOOT is explicitly requested again.
  digitalWrite(PIN_ESP32_GPIO0, HIGH);
}

void recoverAbandonedBridge(BridgeExitReason reason) {
  bridgeActive = false;
  bridgeSawHostTraffic = false;
  bridgeLastExitReason = reason;
  // esptool uses --after no-reset because the RP2040 owns EN/GPIO0. Release
  // GPIO0 and pulse EN so either a never-opened bridge or a stalled active
  // transfer returns the ESP32 to its application while RP2040 CDC stays up.
  resetEsp32(false);
}

void printBridgeExitReason(Print& out) {
  switch (bridgeLastExitReason) {
    case BridgeExitReason::StartTimeout:
      out.print(F("START_TIMEOUT"));
      break;
    case BridgeExitReason::ActiveIdleTimeout:
      out.print(F("ACTIVE_IDLE_TIMEOUT"));
      break;
    case BridgeExitReason::MaximumDuration:
      out.print(F("MAX_DURATION"));
      break;
    case BridgeExitReason::None:
    default:
      out.print(F("NONE"));
      break;
  }
}

void sendEsp32RomSync() {
  static const uint8_t prefix[] = {
      0xC0, 0x00, 0x08, 0x24, 0x00, 0x00, 0x00, 0x00,
      0x07, 0x07, 0x12, 0x20,
  };
  ESP32_SERVICE_SERIAL.write(prefix, sizeof(prefix));
  transmittedBytes += sizeof(prefix);
  for (uint8_t index = 0; index < 32; ++index) {
    ESP32_SERVICE_SERIAL.write(0x55);
    transmittedBytes++;
  }
  ESP32_SERVICE_SERIAL.write(0xC0);
  transmittedBytes++;
  ESP32_SERVICE_SERIAL.flush();
}

void printCapture(Print& out) {
  const size_t start = (captureWrite + kCaptureSize - captureLength) % kCaptureSize;
  for (size_t index = 0; index < captureLength; ++index) {
    const uint8_t value = capture[(start + index) % kCaptureSize];
    if (value < 0x10) out.print('0');
    out.print(value, HEX);
  }
}

bool portalRadioBusy(const Esp32SpiRuntimeStatus& status) {
  return esp32SpiPortalRadioBusy(status);
}

bool wifiSetupBusy(const Esp32SpiRuntimeStatus& status) {
  return esp32SpiWifiSetupBusy(status);
}

void printPortalStatus(Print& out, const Esp32SpiRuntimeStatus& status) {
  out.print(F("ESP32PORTAL READY="));
  out.print(status.ready ? 1 : 0);
  out.print(F(" SUPPORTED="));
  out.print(status.portal_supported ? 1 : 0);
  out.print(F(" ACTIVE="));
  out.print(status.portal_active ? 1 : 0);
  out.print(F(" BLOCKED="));
  out.print(status.portal_blocked ? 1 : 0);
  out.print(F(" SAVED="));
  out.print(status.wifi_configured ? 1 : 0);
  out.print(F(" MODE="));
  out.print(status.portal_provisioning ? F("SETUP_AP") :
            (status.portal_active ? F("HOME_STA") : F("IDLE")));
  out.print(F(" IP="));
  if (status.portal_active && status.wifi_configured &&
      status.portal_display_token[0] != 0) {
    for (uint8_t index = 0; index < 4; ++index) {
      if (index != 0) out.print('.');
      out.print(status.portal_display_token[index]);
    }
  } else {
    out.print('-');
  }
  out.print(F(" CODE="));
  if (status.portal_active && status.wifi_configured &&
      !status.portal_provisioning) {
    for (uint8_t index = 4; index < 6; ++index) {
      if (status.portal_display_token[index] < 0x10) out.print('0');
      out.print(status.portal_display_token[index], HEX);
    }
  } else {
    out.print('-');
  }
  out.print(F(" BUSY="));
  out.print(portalRadioBusy(status) ? 1 : 0);
  out.print(F(" BTLINK="));
  out.print(status.connected_mask != 0 ? 1 : 0);
  out.print(F(" PAIR="));
  out.print(status.pairing ? 1 : 0);
  out.print(F(" SCAN="));
  out.print(status.scanning ? 1 : 0);
  out.print(F(" BTOUT="));
  out.println(status.bt_output_active ? 1 : 0);
}

void printPortalCredentials(Print& out,
                            const Esp32SpiRuntimeStatus& status) {
  // READY is the live DMA handshake level and is inactive between valid
  // transactions. Management availability is the debounced bridge snapshot;
  // bridgeSeen is cleared by the SPI driver after its 250 ms stale timeout.
  if (!status.seen) {
    out.println(F("ERR:ESP32_PORTAL_NOT_READY"));
    return;
  }
  if (!status.portal_supported) {
    out.println(F("ERR:ESP32_PORTAL_UNSUPPORTED"));
    return;
  }
  if (!status.portal_active) {
    out.println(F("ERR:ESP32_PORTAL_NOT_ACTIVE"));
    return;
  }

  if (status.wifi_configured && !status.portal_provisioning) {
    if (status.portal_display_token[0] == 0) {
      out.print(F("ESP32PORTAL HOME=1 URL=WAITING_DHCP CODE="));
      for (uint8_t index = 4; index < 6; ++index) {
        if (status.portal_display_token[index] < 0x10) out.print('0');
        out.print(status.portal_display_token[index], HEX);
      }
      out.println();
      return;
    }
    out.print(F("ESP32PORTAL HOME=1 URL=http://"));
    for (uint8_t index = 0; index < 4; ++index) {
      if (index != 0) out.print('.');
      out.print(status.portal_display_token[index]);
    }
    out.print(F("/index.html?transport=esp32 CODE="));
    for (uint8_t index = 4; index < 6; ++index) {
      if (status.portal_display_token[index] < 0x10) out.print('0');
      out.print(status.portal_display_token[index], HEX);
    }
    out.println();
    return;
  }

  out.print(F("ESP32PORTALCRED SSID=Adapt-Modern2USB-"));
  printHexByte(out, status.portal_display_token[0]);
  printHexByte(out, status.portal_display_token[1]);
  out.print(F(" KEY=A"));
  for (uint8_t index = 2; index < 6; ++index) {
    printHexByte(out, status.portal_display_token[index]);
  }
  out.println(F(" URL=http://10.77.0.1/"));
}

#if defined(ADAPT_ESP32_SERVICE_SHARES_UART1) && defined(ARDUINO_ARCH_RP2040) && !defined(ARDUINO_ARCH_MBED)
void parkSharedUartPair(uint8_t txPin, uint8_t rxPin) {
  gpio_set_function(txPin, GPIO_FUNC_SIO);
  gpio_set_dir(txPin, GPIO_IN);
  gpio_pull_up(txPin);
  gpio_set_function(rxPin, GPIO_FUNC_SIO);
  gpio_set_dir(rxPin, GPIO_IN);
  gpio_pull_up(rxPin);
}

void applySharedUart1Mux(Esp32SharedUart1Owner owner) {
  Serial2.flush();
  Serial2.end();
#if defined(PIN_DEBUG_UART_TX) && defined(PIN_DEBUG_UART_RX)
  parkSharedUartPair(PIN_DEBUG_UART_TX, PIN_DEBUG_UART_RX);
#endif
  parkSharedUartPair(PIN_ESP32_TX, PIN_ESP32_RX);
  if (owner == Esp32SharedUart1Owner::DebugCh340) {
#if defined(PIN_DEBUG_UART_TX) && defined(PIN_DEBUG_UART_RX)
    Serial2.setTX(PIN_DEBUG_UART_TX);
    Serial2.setRX(PIN_DEBUG_UART_RX);
    Serial2.setFIFOSize(4096);
    Serial2.begin(kEsp32ServiceBaud);
#endif
  } else {
    Serial2.setTX(PIN_ESP32_TX);
    Serial2.setRX(PIN_ESP32_RX);
    Serial2.setFIFOSize(1024);
    Serial2.begin(kEsp32ServiceBaud);
  }
}
#endif

}  // namespace

bool esp32ServiceSharesUart1() {
#if defined(ADAPT_ESP32_SERVICE_SHARES_UART1)
  return true;
#else
  return false;
#endif
}

Esp32SharedUart1Owner esp32SharedUart1Owner() {
  return sharedUart1Owner;
}

bool esp32SelectSharedUart1Owner(Esp32SharedUart1Owner owner) {
#if defined(ADAPT_ESP32_SERVICE_SHARES_UART1)
  if (bridgeActive) return false;
#if !defined(PIN_DEBUG_UART_TX) || !defined(PIN_DEBUG_UART_RX)
  if (owner == Esp32SharedUart1Owner::DebugCh340) return false;
#endif
  if (initialized && sharedUart1Owner == owner) return true;
  sharedUart1Owner = owner;
  if (initialized) {
#if defined(ARDUINO_ARCH_RP2040) && !defined(ARDUINO_ARCH_MBED)
    applySharedUart1Mux(owner);
#endif
  }
  return true;
#else
  return owner == Esp32SharedUart1Owner::Esp32Service;
#endif
}

void esp32ServiceUartSetup() {
  if (initialized) {
    return;
  }
  pinMode(PIN_ESP32_GPIO0, OUTPUT);
  digitalWrite(PIN_ESP32_GPIO0, HIGH);
  pinMode(PIN_ESP32_EN, OUTPUT);
  digitalWrite(PIN_ESP32_EN, HIGH);
#if defined(ADAPT_ESP32_SERVICE_SHARES_UART1) && defined(ARDUINO_ARCH_RP2040) && !defined(ARDUINO_ARCH_MBED)
  applySharedUart1Mux(sharedUart1Owner);
#else
  ESP32_SERVICE_SERIAL.setTX(PIN_ESP32_TX);
  ESP32_SERVICE_SERIAL.setRX(PIN_ESP32_RX);
  ESP32_SERVICE_SERIAL.setFIFOSize(1024);
  ESP32_SERVICE_SERIAL.begin(kEsp32ServiceBaud);
#endif
  initialized = true;
}

void esp32ServiceUartTask() {
  if (!initialized || bridgeActive ||
      sharedUart1Owner != Esp32SharedUart1Owner::Esp32Service) {
    return;
  }
  while (ESP32_SERVICE_SERIAL.available() > 0) {
    const int raw = ESP32_SERVICE_SERIAL.read();
    if (raw < 0) {
      break;
    }
    captureByte(static_cast<uint8_t>(raw));
    receivedBytes++;
  }
}

bool esp32ServiceUartHandleCommand(const char* command, Print& out) {
  const bool portalStatus = portalStatusCommand(command);
  const bool portalCredentials = portalCredentialsCommand(command);
  const bool portalStart = portalStartCommand(command);
  const bool portalStop = portalStopCommand(command);
  const bool wifiSetup = wifiSetupCommand(command);
  const bool wifiForgetConfirmed = wifiForgetConfirmedCommand(command);
  const bool wifiForgetUnconfirmed = wifiForgetUnconfirmedCommand(command);
  const bool wifiConfigHex = wifiConfigHexCommand(command);
  const bool wifiRequiresSetupPortal =
      !wifiConfigHex && wifiRequiresSetupPortalCommand(command);
  const bool btTrace = btOutputTraceCommand(command);
  const bool esp32Ota = esp32OtaCommand(command);
  char* uart1Arguments = nullptr;
  const bool uart1Select = serialCommandStartsWith(
      command, "ESP32 UART1", &uart1Arguments);
  char* spiBenchmarkArguments = nullptr;
  const bool spiBenchmark = serialCommandStartsWith(
      command, "ESP32 SPI BENCH", &spiBenchmarkArguments);

  if (!commandEquals(command, "ESP32") &&
      !commandEquals(command, "ESP32 STATUS") &&
      !commandEquals(command, "ESP32 RESET") &&
      !commandEquals(command, "ESP32 BOOT") &&
      !commandEquals(command, "ESP32 SYNC") &&
      !commandEquals(command, "ESP32 SPI") &&
      !commandEquals(command, "ESP32 FLASH") &&
      !commandEquals(command, "ESP32 CLEAR") &&
      !uart1Select &&
      !spiBenchmark &&
      !btTrace &&
      !esp32Ota &&
      !portalStatus &&
      !portalCredentials &&
      !portalStart &&
      !portalStop &&
      !wifiSetup &&
      !wifiForgetConfirmed &&
      !wifiForgetUnconfirmed &&
      !wifiConfigHex &&
      !wifiRequiresSetupPortal) {
    return false;
  }

  esp32ServiceUartSetup();
  if (uart1Select) {
    uart1Arguments = serialSkipSpaces(uart1Arguments);
    if (*uart1Arguments == '\0' || serialTextEqualsExact(uart1Arguments, "STATUS")) {
      out.print(F("ESP32UART1 SHARED="));
      out.print(esp32ServiceSharesUart1() ? 1 : 0);
      out.print(F(" OWNER="));
      out.println(sharedUart1Owner == Esp32SharedUart1Owner::DebugCh340 ? F("DEBUG") : F("ESP32"));
      return true;
    }
    Esp32SharedUart1Owner requestedOwner = Esp32SharedUart1Owner::Esp32Service;
    if (serialTextEqualsExact(uart1Arguments, "ESP32")) {
      requestedOwner = Esp32SharedUart1Owner::Esp32Service;
    } else if (serialTextEqualsExact(uart1Arguments, "DEBUG") ||
               serialTextEqualsExact(uart1Arguments, "CH340")) {
      requestedOwner = Esp32SharedUart1Owner::DebugCh340;
    } else {
      out.println(F("ERR:ESP32_UART1_ARG USE=ESP32|DEBUG|STATUS"));
      return true;
    }
    if (bridgeActive) {
      out.println(F("ERR:ESP32_UART1_BUSY"));
      return true;
    }
    if (!esp32ServiceSharesUart1() &&
        requestedOwner != Esp32SharedUart1Owner::Esp32Service) {
      out.println(F("ERR:ESP32_UART1_NOT_SHARED"));
      return true;
    }
    const bool switchingAwayFromReplyStream =
        esp32ServiceSharesUart1() && (&out == static_cast<Print*>(&Serial2)) &&
        sharedUart1Owner == Esp32SharedUart1Owner::DebugCh340 &&
        requestedOwner == Esp32SharedUart1Owner::Esp32Service;
    if (switchingAwayFromReplyStream) {
      out.println(F("OK:ESP32_UART1 OWNER=ESP32"));
      Serial2.flush();
    }
    if (!esp32SelectSharedUart1Owner(requestedOwner)) {
      if (!switchingAwayFromReplyStream) {
        out.println(F("ERR:ESP32_UART1_SWITCH_FAILED"));
      }
      return true;
    }
    if (!switchingAwayFromReplyStream) {
      out.print(F("OK:ESP32_UART1 OWNER="));
      out.println(requestedOwner == Esp32SharedUart1Owner::DebugCh340 ? F("DEBUG") : F("ESP32"));
    }
    return true;
  }

  const bool requiresEsp32UartPins =
      wifiConfigHex || btTrace || esp32Ota ||
      commandEquals(command, "ESP32 SYNC") ||
      commandEquals(command, "ESP32 FLASH");
  if (requiresEsp32UartPins && esp32ServiceSharesUart1()) {
    if (&out == static_cast<Print*>(&Serial2)) {
      out.println(F("ERR:ESP32_UART1_SHARED_WITH_HOST"));
      return true;
    }
    (void)esp32SelectSharedUart1Owner(Esp32SharedUart1Owner::Esp32Service);
  }
  esp32ServiceUartTask();

  if (esp32Ota) {
    forwardEsp32OtaCommand(command, out);
    return true;
  }

  if (wifiConfigHex) {
    forwardWifiConfigHexCommand(command, out);
    return true;
  }

  if (spiBenchmark) {
    if (*spiBenchmarkArguments == '\0' ||
        serialTextEqualsExact(spiBenchmarkArguments, "STATUS")) {
      esp32SpiWriteLinkBenchmarkStatus(out);
      return true;
    }
    if (serialTextEqualsExact(spiBenchmarkArguments, "STOP")) {
      out.println(esp32SpiStopLinkBenchmark()
                      ? F("OK:ESP32_SPI_BENCH_STOPPED")
                      : F("OK:ESP32_SPI_BENCH_ALREADY_STOPPED"));
      esp32SpiWriteLinkBenchmarkStatus(out);
      return true;
    }

    char* startArguments = nullptr;
    if (!serialCommandStartsWith(
            spiBenchmarkArguments, "START", &startArguments)) {
      out.println(F("ERR:ESP32_SPI_BENCH_BAD_COMMAND"));
      return true;
    }

    uint32_t sampleCount = 1000;
    startArguments = serialSkipSpaces(startArguments);
    if (*startArguments != '\0') {
      if (!serialParseUint32Token(startArguments, &sampleCount) ||
          *startArguments != '\0' ||
          sampleCount == 0 || sampleCount > 10000) {
        out.println(F("ERR:ESP32_SPI_BENCH_BAD_SAMPLES RANGE=1-10000"));
        return true;
      }
    }

    const Esp32SpiLinkBenchmarkStartResult result =
        esp32SpiStartLinkBenchmark(sampleCount);
    switch (result) {
      case ESP32_SPI_LINK_BENCHMARK_STARTED:
        out.print(F("OK:ESP32_SPI_BENCH_STARTED SAMPLES="));
        out.println(sampleCount);
        esp32SpiWriteLinkBenchmarkStatus(out);
        return true;
      case ESP32_SPI_LINK_BENCHMARK_INVALID_SAMPLES:
        out.println(F("ERR:ESP32_SPI_BENCH_BAD_SAMPLES RANGE=1-10000"));
        return true;
      case ESP32_SPI_LINK_BENCHMARK_ALREADY_RUNNING:
        out.println(F("ERR:ESP32_SPI_BENCH_ALREADY_RUNNING"));
        esp32SpiWriteLinkBenchmarkStatus(out);
        return true;
      case ESP32_SPI_LINK_BENCHMARK_NOT_READY:
        out.println(F("ERR:ESP32_SPI_BENCH_LINK_NOT_READY"));
        return true;
      case ESP32_SPI_LINK_BENCHMARK_OUTPUT_INACTIVE:
        out.println(F("ERR:ESP32_SPI_BENCH_OUTPUT_INACTIVE"));
        return true;
      case ESP32_SPI_LINK_BENCHMARK_OUTPUT_CONNECTED:
        out.println(F("ERR:ESP32_SPI_BENCH_OUTPUT_CONNECTED"));
        return true;
      case ESP32_SPI_LINK_BENCHMARK_DIAGNOSTICS_UNAVAILABLE:
        out.println(F("ERR:ESP32_SPI_BENCH_DIAGNOSTICS_UNAVAILABLE"));
        return true;
      case ESP32_SPI_LINK_BENCHMARK_FIRMWARE_UPDATE_ACTIVE:
        out.println(F("ERR:ESP32_SPI_BENCH_FIRMWARE_UPDATE_ACTIVE"));
        return true;
      case ESP32_SPI_LINK_BENCHMARK_CONTROL_BUSY:
        out.println(F("ERR:ESP32_SPI_BENCH_CONTROL_BUSY"));
        return true;
      case ESP32_SPI_LINK_BENCHMARK_RADIO_BUSY:
      default:
        out.println(F("ERR:ESP32_SPI_BENCH_RADIO_BUSY"));
        return true;
    }
  }

  if (btTrace) {
    forwardBtOutputTraceCommand(command, out);
    return true;
  }

  if (commandEquals(command, "ESP32 RESET")) {
    resetEsp32(false);
    out.println(F("OK:ESP32_RESET"));
  } else if (commandEquals(command, "ESP32 BOOT")) {
    resetEsp32(true);
    out.println(F("OK:ESP32_BOOTLOADER"));
  } else if (commandEquals(command, "ESP32 SYNC")) {
    captureLength = 0;
    captureWrite = 0;
    const uint32_t rxBefore = receivedBytes;
    const uint32_t txBefore = transmittedBytes;
    uint8_t syncResets = 0;
    uint8_t syncAttempts = 0;
    for (; syncResets < kRomSyncResetAttempts &&
           !captureContainsRomSyncResponse(); ++syncResets) {
      resetEsp32(true);
      for (uint8_t packetAttempt = 0;
           packetAttempt < kRomSyncPacketAttempts &&
           !captureContainsRomSyncResponse(); ++packetAttempt) {
        ++syncAttempts;
        sendEsp32RomSync();
        const uint32_t attemptStartedAt = millis();
        while (static_cast<uint32_t>(millis() - attemptStartedAt) <
                   kRomSyncAttemptWindowMs &&
               !captureContainsRomSyncResponse()) {
          serviceNativeUsbAndEsp32Uart(true);
          delay(1);
        }
        if (!captureContainsRomSyncResponse() &&
            packetAttempt + 1u < kRomSyncPacketAttempts) {
          keepNativeUsbAliveFor(kRomSyncRetryDelayMs, true);
        }
      }
      if (!captureContainsRomSyncResponse() &&
          syncResets + 1u < kRomSyncResetAttempts) {
        keepNativeUsbAliveFor(kRomSyncRetryDelayMs, true);
      }
    }
    out.print(captureContainsRomSyncResponse()
                  ? F("OK:ESP32_SYNC_RESPONSE")
                  : F("ERR:ESP32_SYNC_TIMEOUT"));
    out.print(F(" RESETS="));
    out.print(syncResets);
    out.print(F(" ATTEMPTS="));
    out.print(syncAttempts);
    out.print(F(" EN_PIN="));
    out.print(PIN_ESP32_EN);
    out.print(F(" GPIO0_PIN="));
    out.print(PIN_ESP32_GPIO0);
    out.print(F(" EN="));
    out.print(digitalRead(PIN_ESP32_EN) != LOW ? 1 : 0);
    out.print(F(" GPIO0="));
    out.print(digitalRead(PIN_ESP32_GPIO0) != LOW ? 1 : 0);
    out.print(F(" RX_DELTA="));
    out.print(receivedBytes - rxBefore);
    out.print(F(" TX_DELTA="));
    out.println(transmittedBytes - txBefore);
  } else if (commandEquals(command, "ESP32 FLASH")) {
    // The raw UART bridge takes exclusive runtime priority, so the normal
    // buzzer scheduler will not run again until flashing finishes. Stop PWM
    // before entering the bridge or the current boot-jingle note stays latched.
    buzzer.stop();
#if defined(ENABLE_DEBUG_UART) && defined(PIN_DEBUG_UART_TX) && \
    defined(PIN_DEBUG_UART_RX)
    bridgeDebugUartHost = static_cast<Print*>(&Serial2) == &out;
#else
    bridgeDebugUartHost = false;
#endif
    resetEsp32(true);
    while (ESP32_SERVICE_SERIAL.available() > 0) {
      ESP32_SERVICE_SERIAL.read();
    }
    // Keep the final acknowledgement last. The deployer waits for this line,
    // which guarantees the preceding bridge contract was transferred before
    // it closes the management handle and lets esptool reopen the CDC port.
    out.println(F("ESP32 FLASH EXPERIMENTAL=1 USE_ESPHOTOOL_WITH_NO_RESET=1 START_TIMEOUT_MS=60000 IDLE_TIMEOUT_MS=30000"));
    out.println(F("OK:ESP32_FLASH_BRIDGE"));
    bridgeStartedAtMs = millis();
    bridgeLastActivityAtMs = bridgeStartedAtMs;
    bridgeSawHostTraffic = false;
    bridgeLastExitReason = BridgeExitReason::None;
    bridgeActive = true;
    // Do not append the common UART status footer: the deployer closes its
    // command handle as soon as it sees this final acknowledgement, and any
    // later line can remain queued across the raw esptool reopen.
    return true;
  } else if (commandEquals(command, "ESP32 CLEAR")) {
    captureLength = 0;
    captureWrite = 0;
    out.println(F("OK:ESP32_CAPTURE_CLEAR"));
  } else if (portalStatus) {
    printPortalStatus(out, esp32SpiRuntimeStatus());
  } else if (portalCredentials) {
    printPortalCredentials(out, esp32SpiRuntimeStatus());
  } else if (portalStart) {
    const Esp32SpiRuntimeStatus status = esp32SpiRuntimeStatus();
    if (!status.seen) {
      out.println(F("ERR:ESP32_PORTAL_NOT_READY"));
    } else if (!status.portal_supported) {
      out.println(F("ERR:ESP32_PORTAL_UNSUPPORTED"));
    } else if (status.portal_active) {
      out.println(F("OK:ESP32_PORTAL_ALREADY_ACTIVE"));
    } else if (status.wifi_configured
                   ? portalRadioBusy(status)
                   : wifiSetupBusy(status)) {
      out.println(F("ERR:ESP32_PORTAL_BLUETOOTH_BUSY"));
    } else {
      esp32SpiSetPortalEnabled(true);
      out.println(F("OK:ESP32_PORTAL_START_REQUESTED"));
    }
  } else if (portalStop) {
    const Esp32SpiRuntimeStatus status = esp32SpiRuntimeStatus();
    if (!status.seen) {
      out.println(F("ERR:ESP32_PORTAL_NOT_READY"));
    } else if (!status.portal_supported) {
      out.println(F("ERR:ESP32_PORTAL_UNSUPPORTED"));
    } else {
      // Clear the requested portal state even if the last SPI snapshot already
      // looks inactive. A prior SETUP request can otherwise be replayed after
      // CONFIGHEX starts a headless station session.
      esp32SpiSetPortalEnabled(false);
      out.println(status.portal_active
                      ? F("OK:ESP32_PORTAL_STOP_REQUESTED")
                      : F("OK:ESP32_PORTAL_ALREADY_STOPPED"));
    }
  } else if (wifiSetup) {
    const Esp32SpiRuntimeStatus status = esp32SpiRuntimeStatus();
    if (!status.seen) {
      out.println(F("ERR:ESP32_PORTAL_NOT_READY"));
    } else if (!status.portal_supported) {
      out.println(F("ERR:ESP32_PORTAL_UNSUPPORTED"));
    } else if (wifiSetupBusy(status)) {
      out.println(F("ERR:ESP32_PORTAL_BLUETOOTH_BUSY"));
    } else {
      esp32SpiStartWifiSetup();
      out.println(F("OK:ESP32_WIFI_SETUP_REQUESTED"));
    }
  } else if (wifiForgetUnconfirmed) {
    out.println(F("ERR:CONFIRM_REQUIRED USE=WIFI FORGET CONFIRM"));
  } else if (wifiForgetConfirmed) {
    const Esp32SpiRuntimeStatus status = esp32SpiRuntimeStatus();
    if (!status.seen) {
      out.println(F("ERR:ESP32_PORTAL_NOT_READY"));
    } else if (!status.portal_supported) {
      out.println(F("ERR:ESP32_PORTAL_UNSUPPORTED"));
    } else {
      esp32SpiRequestForgetWifi();
      out.println(F("OK:ESP32_WIFI_FORGET_REQUESTED"));
    }
  } else if (wifiRequiresSetupPortal) {
    out.println(F("ERR:USE_SETUP_PORTAL"));
  }

  if (commandEquals(command, "ESP32 SPI")) {
    esp32SpiWriteStatus(out);
    // Keep cadence telemetry non-intrusive. The full UART capture can be
    // several kilobytes and serializing it here stalls the 1 kHz service loop,
    // making the measurement create the READY misses it is meant to observe.
    // ESP32 STATUS remains the explicit command for the UART diagnostics.
    return true;
  }

  esp32ServiceUartTask();
  out.print(F("ESP32 UART=1 BAUD="));
  out.print(kEsp32ServiceBaud);
  out.print(F(" EN="));
  out.print(digitalRead(PIN_ESP32_EN) != LOW ? 1 : 0);
  out.print(F(" GPIO0="));
  out.print(digitalRead(PIN_ESP32_GPIO0) != LOW ? 1 : 0);
  out.print(F(" BRIDGE="));
  out.print(bridgeActive ? 1 : 0);
  out.print(F(" BRIDGE_EXIT="));
  printBridgeExitReason(out);
  out.print(F(" RX="));
  out.print(receivedBytes);
  out.print(F(" TX="));
  out.print(transmittedBytes);
  out.print(F(" DATA="));
  printCapture(out);
  out.println();
  return true;
}

void esp32ServiceUartAppendHelp(Print& out) {
  out.print(F(",WIFI,WEB|PORTAL,ESP32 <STATUS|SPI|PORTAL|WIFI|RESET|BOOT|SYNC|FLASH|CLEAR>"));
  out.print(F(",BT OUTPUT TRACE [CLEAR|ON|OFF]"));
  out.print(F(",ESP32 SPI BENCH <START [1-10000]|STATUS|STOP>"));
}

bool esp32ServiceUartBridgeActive() {
  return bridgeActive;
}

bool esp32ServiceUartAutoResetBlocked(uint32_t bridgeSilentMs) {
  if (!initialized || bridgeActive || bootloaderHold) return true;
  const uint32_t now = millis();
  if (deliberateResetSeen &&
      static_cast<uint32_t>(now - deliberateResetAtMs) <
          kDeliberateResetHoldMs) {
    return true;
  }
  return esp32UartTrafficHoldsRecovery(
      uartByteSeen, lastUartByteAtMs, binaryUartByteSeen,
      lastBinaryUartByteAtMs, bridgeSilentMs, now);
}

void esp32ServiceUartAutoReset(uint32_t bridgeSilentMs) {
  if (esp32ServiceUartAutoResetBlocked(bridgeSilentMs)) return;
  resetEsp32(false, false);
}

void esp32ServiceUartNoteApplicationAlive() {
  bootloaderHold = false;
}

void esp32ServiceUartBridgeTask(Stream& host) {
  if (!bridgeActive) {
    return;
  }
  (void)host;
  const bool debugUartHost = bridgeDebugUartHost;

  bool activity = false;
  bool forwardedToHost = false;
  uint8_t bridgeBuffer[kBridgeChunkSize];

  // Native CDC needs direct TinyUSB access because esptool clears DTR in
  // no-reset mode. The CH340 management UART has no DTR gate and uses the
  // exact Serial2 transport that received ESP32 FLASH.
  const uint32_t hostAvailable = debugUartHost
      ? static_cast<uint32_t>(Serial2.available())
      : tud_cdc_n_available(kManagementCdcInstance);
  // SerialUART::write(buffer, size) is blocking. Drain the host queue in
  // bounded bursts instead of limiting each firmware loop to the one byte
  // reported by SerialUART::availableForWrite().
  size_t hostToUartCount = static_cast<size_t>(hostAvailable);
  if (hostToUartCount > sizeof(bridgeBuffer)) {
    hostToUartCount = sizeof(bridgeBuffer);
  }
  uint32_t hostToUartRead = 0;
  if (debugUartHost) {
    while (hostToUartRead < hostToUartCount) {
      const int raw = Serial2.read();
      if (raw < 0) break;
      bridgeBuffer[hostToUartRead++] = static_cast<uint8_t>(raw);
    }
  } else if (hostToUartCount > 0) {
    UsbDeviceLock usbLock;  // reading re-arms the OUT endpoint
    hostToUartRead = tud_cdc_n_read(kManagementCdcInstance, bridgeBuffer,
                                    hostToUartCount);
  }
  if (hostToUartRead > 0) {
    const size_t written = ESP32_SERVICE_SERIAL.write(bridgeBuffer, hostToUartRead);
    transmittedBytes += written;
    if (written > 0) {
      bridgeSawHostTraffic = true;
      activity = true;
    }
  }

  const uint32_t hostWriteAvailable = debugUartHost
      ? static_cast<uint32_t>(sizeof(bridgeBuffer))
      : tud_cdc_n_write_available(kManagementCdcInstance);
  const int uartAvailable = ESP32_SERVICE_SERIAL.available();
  size_t uartToHostCount = uartAvailable > 0
      ? static_cast<size_t>(uartAvailable)
      : 0;
  if (uartToHostCount > hostWriteAvailable) {
    uartToHostCount = hostWriteAvailable;
  }
  if (uartToHostCount > sizeof(bridgeBuffer)) {
    uartToHostCount = sizeof(bridgeBuffer);
  }
  size_t uartToHostRead = 0;
  while (uartToHostRead < uartToHostCount) {
    const int raw = ESP32_SERVICE_SERIAL.read();
    if (raw < 0) {
      break;
    }
    bridgeBuffer[uartToHostRead++] = static_cast<uint8_t>(raw);
  }
  if (uartToHostRead > 0) {
    uint32_t written = 0;
    if (debugUartHost) {
      written = static_cast<uint32_t>(Serial2.write(bridgeBuffer, uartToHostRead));
    } else {
      UsbDeviceLock usbLock;  // a full packet flushes, claiming the IN endpoint
      written = tud_cdc_n_write(kManagementCdcInstance, bridgeBuffer,
                                uartToHostRead);
    }
    for (uint32_t index = 0; index < written; ++index) {
      captureByte(bridgeBuffer[index]);
    }
    receivedBytes += written;
    activity = written > 0 || activity;
    forwardedToHost = written > 0;
  }

  if (forwardedToHost) {
    if (debugUartHost) {
      Serial2.flush();
    } else {
      UsbDeviceLock usbLock;
      tud_cdc_n_write_flush(kManagementCdcInstance);
    }
  }

  const uint32_t nowMs = millis();
  if (activity) {
    bridgeLastActivityAtMs = nowMs;
  }
  const bool startTimedOut =
      !bridgeSawHostTraffic &&
      (nowMs - bridgeStartedAtMs) >= kBridgeStartTimeoutMs;
  const bool activeTransferTimedOut =
      bridgeSawHostTraffic &&
      (nowMs - bridgeLastActivityAtMs) >= kBridgeIdleTimeoutMs;
  const bool maximumDurationReached =
      (nowMs - bridgeStartedAtMs) >= kBridgeMaximumDurationMs;
  if (startTimedOut) {
    recoverAbandonedBridge(BridgeExitReason::StartTimeout);
  } else if (activeTransferTimedOut) {
    recoverAbandonedBridge(BridgeExitReason::ActiveIdleTimeout);
  } else if (maximumDurationReached) {
    recoverAbandonedBridge(BridgeExitReason::MaximumDuration);
  }
}

#else

bool esp32ServiceSharesUart1() { return false; }
Esp32SharedUart1Owner esp32SharedUart1Owner() {
  return Esp32SharedUart1Owner::Esp32Service;
}
bool esp32SelectSharedUart1Owner(Esp32SharedUart1Owner owner) {
  return owner == Esp32SharedUart1Owner::Esp32Service;
}
void esp32ServiceUartSetup() {}
void esp32ServiceUartTask() {}
bool esp32ServiceUartHandleCommand(const char*, Print&) { return false; }
void esp32ServiceUartAppendHelp(Print&) {}
bool esp32ServiceUartBridgeActive() { return false; }
void esp32ServiceUartBridgeTask(Stream&) {}
bool esp32ServiceUartAutoResetBlocked(uint32_t) { return true; }
void esp32ServiceUartAutoReset(uint32_t) {}
void esp32ServiceUartNoteApplicationAlive() {}

#endif
