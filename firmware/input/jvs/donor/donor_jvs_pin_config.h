#pragma once

#include "../../../product_config.h"

#ifndef PIN_JVS_TX
  #error "PRODUCT_JVS2USB requires PIN_JVS_TX"
#endif
#ifndef PIN_JVS_RX
  #error "PRODUCT_JVS2USB requires PIN_JVS_RX"
#endif
#ifndef PIN_JVS_DE
  #error "PRODUCT_JVS2USB requires PIN_JVS_DE"
#endif
#ifndef PIN_JVS_SENSE
  #error "PRODUCT_JVS2USB requires PIN_JVS_SENSE"
#endif

#define JVS_TX_PIN      PIN_JVS_TX
#define JVS_RX_PIN      PIN_JVS_RX
#define JVS_DE_PIN      PIN_JVS_DE
#define JVS_SENSE_PIN   PIN_JVS_SENSE
#define JVS_SENSE_ADC   ((JVS_SENSE_PIN) - 26)

#ifdef PIN_JVS_UART_INST
  #define DONOR_JVS_UART_INST PIN_JVS_UART_INST
#else
  #define DONOR_JVS_UART_INST uart0
#endif

#ifndef SENSE_THRESHOLD_READY
  #define SENSE_THRESHOLD_READY     1241
#endif

#ifndef SENSE_THRESHOLD_CONNECTED
  #define SENSE_THRESHOLD_CONNECTED 3103
#endif
