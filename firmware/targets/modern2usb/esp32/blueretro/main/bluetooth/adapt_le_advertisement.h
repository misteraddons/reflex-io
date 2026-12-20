/*
 * SPDX-License-Identifier: Apache-2.0
 * Bounded parser for the legacy LE advertisement payloads used by Adapt's
 * controller discovery. Kept header-only so it can be exercised by host tests.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    bool accepted;
    bool is_switch2;
    bool malformed;
} adapt_le_adv_identity_t;

static inline uint16_t adapt_le_adv_read_u16(const uint8_t *data) {
    return (uint16_t)data[0] | ((uint16_t)data[1] << 8);
}


static inline bool adapt_le_adv_contains_uuid16(const uint8_t *data,
        size_t length, uint16_t uuid) {
    if (data == NULL || (length & 1u) != 0) return false;
    for (size_t offset = 0; offset < length; offset += 2u) {
        if (adapt_le_adv_read_u16(data + offset) == uuid) return true;
    }
    return false;
}

static inline bool adapt_le_adv_contains_text(const uint8_t *data,
        size_t length, const char *text, size_t text_length) {
    if (data == NULL || text == NULL || text_length == 0 ||
            text_length > length) return false;
    for (size_t offset = 0; offset <= length - text_length; ++offset) {
        size_t index = 0;
        while (index < text_length && data[offset + index] ==
                (uint8_t)text[index]) ++index;
        if (index == text_length) return true;
    }
    return false;
}

static inline adapt_le_adv_identity_t adapt_le_adv_classify(
        const uint8_t *data, size_t length, bool explicit_pairing) {
    adapt_le_adv_identity_t result = {false, false, false};
    size_t offset = 0;
    while (offset < length) {
        const uint8_t field_length = data[offset++];
        if (field_length == 0) break;
        if ((size_t)field_length > length - offset) {
            result.malformed = true;
            return result;
        }

        const uint8_t type = data[offset];
        const uint8_t *payload = data + offset + 1;
        const size_t payload_length = field_length - 1u;
        switch (type) {
            case 0x08:  /* Shortened local name */
            case 0x09:  /* Complete local name */
                /* Some 8BitDo HOGP pads expose their HID service only after
                 * connection. During an explicit pairing window, admit the
                 * stable vendor name and verify HID through ATT discovery. */
                if (explicit_pairing && adapt_le_adv_contains_text(
                        payload, payload_length, "8BitDo", 6u)) {
                    result.accepted = true;
                }
                break;
            case 0x02:  /* Incomplete list of 16-bit Service UUIDs */
            case 0x03:  /* Complete list of 16-bit Service UUIDs */
                if (explicit_pairing && adapt_le_adv_contains_uuid16(
                        payload, payload_length, 0x1812)) {
                    result.accepted = true;
                }
                break;
            case 0x19:  /* GAP Appearance */
                if (payload_length >= 2) {
                    const uint16_t appearance = adapt_le_adv_read_u16(payload);
                    if ((appearance >> 6) == 0x00F &&
                            (appearance & 0x3F) > 0 &&
                            (appearance & 0x3F) < 5) {
                        result.accepted = true;
                    }
                }
                break;
            case 0xFF:  /* Manufacturer data */
                if (payload_length >= 2 &&
                        adapt_le_adv_read_u16(payload) == 0x0553) {
                    result.is_switch2 = true;
                    if (explicit_pairing ||
                            (payload_length >= 7 &&
                             adapt_le_adv_read_u16(payload + 5) == 0x057E)) {
                        result.accepted = true;
                    }
                }
                break;
            default:
                break;
        }
        offset += field_length;
    }
    return result;
}
