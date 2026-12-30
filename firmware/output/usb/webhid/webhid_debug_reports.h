#pragma once

#include <stdint.h>

uint16_t webhid_get_input_state_report(uint8_t* buffer);
void webhid_set_input_state_player(const uint8_t* buffer, uint16_t bufsize);
// The player the page asked for last. Nothing has to be connected there.
uint8_t webhid_get_input_state_player();
uint16_t webhid_get_gpio_state_report(uint8_t* buffer);
uint16_t webhid_get_raw_data_report(uint8_t* buffer);
void webhid_set_raw_data_report(const uint8_t* buffer, uint16_t bufsize);
