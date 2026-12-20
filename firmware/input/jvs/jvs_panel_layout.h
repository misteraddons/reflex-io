#pragma once

#include <stdint.h>

/*
 * JVS reports panel buttons as positional switch bits, Push1-Push10.  A panel
 * of six or fewer is P1-P3 then K1-K3; seven or more is P1-P4 then K1-K4,
 * with Push9/Push10 as L3/R3.
 *
 * Each arcade button lands on the neutral bit of the shared Reflex order
 * (docs/unified-mister-arcade-output.md, owner 2026-11-12): the punch row is
 * the PlayStation top row and the kick row its bottom row, as PlayStation and
 * Xbox arcade sticks are wired.  P1 Square (X), P2 Triangle (Y), P3 R1,
 * P4 L1; K1 Cross (A), K2 Circle (B), K3 R2, K4 L2.  A JVS cabinet, a
 * MiSTercade panel and a Reflex Encode then send every button on the same
 * DInput button, so one map serves them all.
 */
constexpr uint8_t kJvsPanelNoBit = 0xffu;

// digital_buttons bit for Push `push` (1-based) on a `panelButtons` panel.
constexpr uint8_t jvsPanelButtonBit(uint8_t panelButtons, uint8_t push) {
  if (push == 0 || push > panelButtons || push > 10) return kJvsPanelNoBit;
  const uint8_t punches = panelButtons <= 6 ? 3 : 4;
  if (push <= punches) {
    switch (push) {
      case 1: return 2;  // P1 -> X (Square)
      case 2: return 3;  // P2 -> Y (Triangle)
      case 3: return 5;  // P3 -> R1
      default: return 4; // P4 -> L1
    }
  }
  switch (push - punches) {
    case 1: return 0;  // K1 -> A (Cross)
    case 2: return 1;  // K2 -> B (Circle)
    case 3: return 7;  // K3 -> R2
    case 4: return push == 8 ? 6 : kJvsPanelNoBit;  // K4 -> L2
    default: break;
  }
  return push == 9 ? 8 : push == 10 ? 9 : kJvsPanelNoBit;  // L3, R3
}

// Learn Panel roles in prompt order (jvs_panel_map.h): P1-P4, then K1-K4.
constexpr uint8_t kJvsPanelRoleCount = 8;
constexpr uint8_t kJvsPanelRoleP4 = 3;
constexpr uint8_t kJvsPanelRoleK1 = 4;
constexpr uint8_t kJvsPanelRoleK4 = 7;
constexpr uint8_t kJvsPanelMaxPush = 10;

// digital_buttons bit for a role, the same bits jvsPanelButtonBit() gives.
constexpr uint8_t jvsPanelRoleBit(uint8_t role) {
  switch (role) {
    case 0: return 2;  // P1 -> X (Square)
    case 1: return 3;  // P2 -> Y (Triangle)
    case 2: return 5;  // P3 -> R1
    case 3: return 4;  // P4 -> L1
    case 4: return 0;  // K1 -> A (Cross)
    case 5: return 1;  // K2 -> B (Circle)
    case 6: return 7;  // K3 -> R2
    case 7: return 6;  // K4 -> L2
    default: return kJvsPanelNoBit;
  }
}

// Push1-Push10 from one player's switch bytes, bit 0 = Push1: Push1/Push2
// are SW0 bits 1/0, Push3-Push10 are SW1 bits 7..0.
inline uint16_t jvsPanelPushMask(uint8_t sw0, uint8_t sw1) {
  uint16_t mask = (uint16_t)(((sw0 >> 1) & 1u) | ((sw0 & 1u) << 1));
  for (uint8_t bit = 0; bit < 8; ++bit) {
    if (sw1 & (0x80u >> bit)) mask |= (uint16_t)(1u << (bit + 2));
  }
  return mask;
}
