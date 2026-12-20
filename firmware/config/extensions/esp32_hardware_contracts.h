#pragma once

#if defined(ENABLE_INPUT_ESP32_SPI) && !defined(ADAPT_HAS_ESP32_BRIDGE)
  #error "ESP32 input requires an explicit ADAPT_HAS_ESP32_BRIDGE hardware capability"
#endif

#if defined(ADAPT_HAS_ESP32_BRIDGE) && !defined(ADAPT_HARDWARE_STUB)
  #if !defined(PIN_ESP32_SPI_MISO) || !defined(PIN_ESP32_SPI_CS) || \
      !defined(PIN_ESP32_SPI_SCK) || !defined(PIN_ESP32_SPI_MOSI) || \
      !defined(PIN_ESP32_SPI_READY)
    #error "ESP32 bridge capability requires the complete SPI pin contract"
  #endif
#endif

#if defined(ADAPT_HARDWARE_STUB) && defined(ADAPT_HAS_ESP32_BRIDGE)
  #error "Hardware stubs cannot claim an ESP32 bridge"
#endif
