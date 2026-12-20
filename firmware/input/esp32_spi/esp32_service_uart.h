#pragma once

#include <Arduino.h>

enum class Esp32SharedUart1Owner : uint8_t {
  Esp32Service = 0,
  DebugCh340 = 1,
};

// MODERN2USB's UART is the ESP32 service/programming channel. Real-time
// Bluetooth controller frames use the adjacent SPI link. On boards where the
// CH340 debug header and ESP32 service lines share RP2040 UART1, firmware owns
// one GPIO pair at a time.
bool esp32ServiceSharesUart1();
Esp32SharedUart1Owner esp32SharedUart1Owner();
bool esp32SelectSharedUart1Owner(Esp32SharedUart1Owner owner);
void esp32ServiceUartSetup();
void esp32ServiceUartTask();
bool esp32ServiceUartHandleCommand(const char* command, Print& out);
void esp32ServiceUartAppendHelp(Print& out);
bool esp32ServiceUartBridgeActive();
void esp32ServiceUartBridgeTask(Stream& host);
// Automatic hung-ESP32 recovery (esp32_spi_link_recovery.h) must wait while
// the flash bridge runs, after a deliberate ESP32 reset or bootloader entry,
// and while the ESP32 UART may carry a flasher. `bridgeSilentMs` is how long
// the SPI bridge has been without a valid packet.
bool esp32ServiceUartAutoResetBlocked(uint32_t bridgeSilentMs);
void esp32ServiceUartAutoReset(uint32_t bridgeSilentMs);
// A valid bridge packet: the application runs, so a bootloader hold is over.
void esp32ServiceUartNoteApplicationAlive();
