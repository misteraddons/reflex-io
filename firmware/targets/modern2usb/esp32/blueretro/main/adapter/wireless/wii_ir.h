/*
 * Copyright (c) 2026, MiSTer Addons
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _WII_IR_H_
#define _WII_IR_H_

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define WII_IR_MAX_X 1023u
#define WII_IR_MAX_Y 767u
#define WII_IR_NORM_MAX 4095u
#define WII_IR_BASIC_LEN 10u

struct wii_ir_dot {
    uint16_t x;
    uint16_t y;
    bool visible;
};

struct wii_ir_pointer {
    uint16_t x_norm;
    uint16_t y_norm;
    int16_t stick_x;
    int16_t stick_y;
    uint8_t visible_dots;
    bool active;
};

static inline bool wii_ir_dot_valid(uint16_t x, uint16_t y) {
    return x < WII_IR_MAX_X && y <= WII_IR_MAX_Y;
}

static inline void wii_ir_decode_basic_pair(
    const uint8_t pair[5], struct wii_ir_dot *dot0, struct wii_ir_dot *dot1) {
    const uint16_t x0 = (uint16_t)pair[0] | (((uint16_t)(pair[2] & 0x30u)) << 4);
    const uint16_t y0 = (uint16_t)pair[1] | (((uint16_t)(pair[2] & 0xC0u)) << 2);
    const uint16_t x1 = (uint16_t)pair[3] | (((uint16_t)(pair[2] & 0x03u)) << 8);
    const uint16_t y1 = (uint16_t)pair[4] | (((uint16_t)(pair[2] & 0x0Cu)) << 6);

    dot0->x = x0;
    dot0->y = y0;
    dot0->visible = wii_ir_dot_valid(x0, y0);

    dot1->x = x1;
    dot1->y = y1;
    dot1->visible = wii_ir_dot_valid(x1, y1);
}

static inline void wii_ir_decode_basic_10(
    const uint8_t ir[WII_IR_BASIC_LEN], struct wii_ir_dot dots[4]) {
    wii_ir_decode_basic_pair(&ir[0], &dots[0], &dots[1]);
    wii_ir_decode_basic_pair(&ir[5], &dots[2], &dots[3]);
}

// The camera can lose one end of the bar well before the pointer reaches
// the edge. Keep the last full separation vector, including any roll.
struct wii_ir_tracker {
    int16_t dx, dy;
    int16_t x, y;
    uint32_t last_ms;
    bool partial;
    bool correcting;
};

static inline int32_t wii_ir_length_squared(int32_t dx, int32_t dy) {
    return dx * dx + dy * dy;
}

static inline int32_t wii_ir_reacquire_axis(int32_t previous, int32_t target, int32_t step) {
    if (target > previous + step) return previous + step;
    if (target < previous - step) return previous - step;
    return target;
}

static inline void wii_ir_track_center(
    struct wii_ir_tracker *track, uint32_t now_ms,
    const struct wii_ir_dot dots[4], uint8_t count, int32_t *x, int32_t *y) {
    // When one emitter appears as two close dots, the first two slots can
    // both belong to that end. Use the widest pair, independent of slot order.
    int32_t dx = 0, dy = 0, span = 0;
    *x = dots[0].x;
    *y = dots[0].y;
    for (uint8_t i = 0; i < count; ++i) {
        for (uint8_t j = 0; j < i; ++j) {
            const int32_t u = dots[i].x - dots[j].x;
            const int32_t v = dots[i].y - dots[j].y;
            const int32_t d = wii_ir_length_squared(u, v);
            if (d > span) {
                dx = u;
                dy = v;
                span = d;
                *x = (dots[i].x + dots[j].x) / 2;
                *y = (dots[i].y + dots[j].y) / 2;
            }
        }
    }
    if (!track) return;

    // Allow a short trip off-screen without carrying geometry across a
    // long pause. Unsigned subtraction also handles millisecond wrap.
    if (now_ms - track->last_ms > 1200u) {
        track->dx = track->dy = 0;
        track->partial = track->correcting = false;
    }
    const int32_t previous = wii_ir_length_squared(track->dx, track->dy);
    const bool pair = span && span * 9 >= previous;
    if (pair) {
        track->dx = dx;
        track->dy = dy;
    } else if (previous) {
        // One dot, or a small cluster under a third of the last span.
        // Pick the endpoint nearest its previous location.
        const int32_t tx = track->x - *x;
        const int32_t ty = track->y - *y;
        const int32_t sign = tx * track->dx + ty * track->dy >= 0 ? 1 : -1;
        *x += sign * track->dx / 2;
        *y += sign * track->dy / 2;
    }
    // Correct a poor single-dot estimate by up to 1/16 of each axis per
    // report, even if the second dot flickers. Full pairs otherwise track
    // directly, so fast motion adds no smoothing delay.
    if ((pair && track->partial) || track->correcting) {
        const int32_t next_x = wii_ir_reacquire_axis(track->x, *x, 64);
        const int32_t next_y = wii_ir_reacquire_axis(track->y, *y, 48);
        track->correcting = next_x != *x || next_y != *y;
        *x = next_x;
        *y = next_y;
    }
    track->partial = !pair;
    track->x = (int16_t)*x;
    track->y = (int16_t)*y;
    track->last_ms = now_ms;
}

static inline bool wii_ir_track_basic_10(
    const uint8_t ir[WII_IR_BASIC_LEN], uint32_t now_ms,
    struct wii_ir_tracker *track, struct wii_ir_pointer *out) {
    struct wii_ir_dot dots[4];
    uint8_t count = 0;

    if (!ir || !out) return false;
    wii_ir_decode_basic_10(ir, dots);
    for (uint8_t i = 0; i < 4; ++i) {
        if (dots[i].visible) dots[count++] = dots[i];
    }
    if (count == 0) {
        // Release immediately. A returning full pair is authoritative.
        if (track) track->partial = track->correcting = false;
        out->x_norm = out->y_norm = 0;
        out->stick_x = out->stick_y = 0;
        out->visible_dots = 0;
        out->active = false;
        return false;
    }

    int32_t x, y;
    wii_ir_track_center(track, now_ms, dots, count, &x, &y);
    // Keep the unclipped midpoint for endpoint association at the edges.
    const uint32_t mid_x = x < 0 ? 0u : (uint32_t)x;
    const uint32_t mid_y = y < 0 ? 0u : (uint32_t)y;

    /* Camera X mirrors aim direction (aiming right moves LED left on sensor). */
    const uint32_t screen_x = (mid_x <= WII_IR_MAX_X) ? (WII_IR_MAX_X - mid_x) : 0u;
    const uint32_t screen_y = (mid_y <= WII_IR_MAX_Y) ? mid_y : WII_IR_MAX_Y;

    const uint32_t x_norm =
        (screen_x * WII_IR_NORM_MAX + (WII_IR_MAX_X / 2u)) / WII_IR_MAX_X;
    const uint32_t y_norm =
        (screen_y * WII_IR_NORM_MAX + (WII_IR_MAX_Y / 2u)) / WII_IR_MAX_Y;

    int32_t sx = (int32_t)((screen_x * 65534u + (WII_IR_MAX_X / 2u)) / WII_IR_MAX_X) - 32767;
    int32_t sy = (int32_t)((screen_y * 65534u + (WII_IR_MAX_Y / 2u)) / WII_IR_MAX_Y) - 32767;
    if (sx < -32767) sx = -32767;
    if (sx > 32767) sx = 32767;
    if (sy < -32767) sy = -32767;
    if (sy > 32767) sy = 32767;

    out->x_norm = (uint16_t)(x_norm > WII_IR_NORM_MAX ? WII_IR_NORM_MAX : x_norm);
    out->y_norm = (uint16_t)(y_norm > WII_IR_NORM_MAX ? WII_IR_NORM_MAX : y_norm);
    out->stick_x = (int16_t)sx;
    out->stick_y = (int16_t)sy;
    out->visible_dots = count;
    out->active = true;
    return true;
}

static inline bool wii_ir_pointer_from_basic_10(
    const uint8_t ir[WII_IR_BASIC_LEN], struct wii_ir_pointer *out) {
    return wii_ir_track_basic_10(ir, 0, 0, out);
}

/* Pack normalized 0..4095 IR coordinates into the Sony-compatible 4-byte
 * ESP32 SPI bridge touch point layout (inactive bit 7, 12-bit X/Y). */
static inline void wii_ir_pack_touch_point(
    const struct wii_ir_pointer *ptr, uint8_t out_data[4]) {
    if (!out_data) {
        return;
    }
    if (!ptr || !ptr->active) {
        out_data[0] = 0x80u;
        out_data[1] = 0x00u;
        out_data[2] = 0x00u;
        out_data[3] = 0x00u;
        return;
    }

    const uint16_t x = ptr->x_norm > WII_IR_NORM_MAX ? WII_IR_NORM_MAX : ptr->x_norm;
    const uint16_t y = ptr->y_norm > WII_IR_NORM_MAX ? WII_IR_NORM_MAX : ptr->y_norm;
    out_data[0] = 0x00u;
    out_data[1] = (uint8_t)(x & 0xFFu);
    out_data[2] = (uint8_t)(((x >> 8) & 0x0Fu) | ((y & 0x0Fu) << 4));
    out_data[3] = (uint8_t)((y >> 4) & 0xFFu);
}

#ifdef __cplusplus
}
#endif

#endif /* _WII_IR_H_ */
