#pragma once

#include <stdint.h>

class SSD1306AsciiWire;

#include "menu_action.h"
#include "menu_item_defs.h"

void printCenteredMenuTitle(SSD1306AsciiWire& target, const char* title);
void printLeftMenuTitle(SSD1306AsciiWire& target, const char* title);
void printOledMarqueeText(SSD1306AsciiWire& target, const char* text,
                          uint8_t max_chars, bool selected,
                          uint32_t marquee_start_ms = 0);
void beginMenuListRow(SSD1306AsciiWire& target, const char* label, bool selected,
                      bool submenu = false);
void finishMenuListRow(SSD1306AsciiWire& target, bool submenu = false);
// Every selectable OLED row uses the same full-width inverted bar (owner,
// 2026-11-26): begin prints the leading blank cell, the caller prints the row's
// text, and finishMenuListRow fills to the right edge and ends the inversion.
void beginMenuCursorRow(SSD1306AsciiWire& target, bool selected);
// Line-cached pages mark a selected row with this first character; the row
// then draws as the inverted bar with the rest of the text.
constexpr char kMenuCursorMark = '\x1f';
// A whole selectable row of text at (0, row), cleared to the right edge.
void printMenuCursorLine(SSD1306AsciiWire& target, uint8_t row, bool selected, const char* text);
// A selectable label with its value right-aligned on the same bar.
void printMenuValueRow(SSD1306AsciiWire& target, uint8_t row, bool selected,
                       const char* label, const char* value);

bool should_hide_menu_item(menu_item_enum item);
uint8_t getVisibleItemCount();
uint8_t getActualIndex(uint8_t visible_index);
uint8_t getVisibleIndex(uint8_t actual_index);
void clearRow(uint8_t row);
bool is_mode_specific_setting(menu_item_enum item);
bool is_per_input_quick_setting(menu_item_enum item);
bool is_system_setting(menu_item_enum item);
void printMenuItem(uint8_t actual_index, uint8_t row, bool selected);
void renderBottomRow(bool on_bottom_row, bool right_selected);
// Selectable text buttons. The selected one is inverted inside a filled box;
// every button keeps the same padding so selection never moves the row.
constexpr uint8_t kMenuButtonPadLeft = 3;
constexpr uint8_t kMenuButtonPadRight = 2;
uint8_t menuButtonWidth(const char* label);
void printMenuButton(SSD1306AsciiWire& target, const char* label, bool selected);
// One row of a value list: the inverted bar on the cursor, '*' on the stored value.
void printMenuChoiceRow(SSD1306AsciiWire& target, uint8_t row, bool selected, bool current,
                        const char* name);
// One to three buttons on a text row: the first at the left edge, the last
// at the right edge, a middle one centred between them. selected < 0: none.
void renderMenuButtonRow(uint8_t row, const char* const* labels, uint8_t count,
                         int8_t selected);
void renderScrollIndicator(uint8_t scroll_offset);
void renderMenu(uint8_t selected_visible, uint8_t scroll_offset, bool bottom_right_selected);
void menuResetAllItems();
void menuSaveAllItems();
void handleMenuItemAction(menu_item_enum item, menu_item_action action);
