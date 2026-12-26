/*
 * SPDX-License-Identifier: MIT
 *
 * Pure state machine for Windows-style tap / double-tap / drag on the
 * Azoteq TPS43. No Zephyr dependencies: the input processor feeds it
 * touch edges, movement and timer expiries, and applies the returned
 * action bits (button reports, timer scheduling). Keeping the logic
 * header-only lets tests/test_tap_logic.c exercise it on the host.
 *
 * Why the first tap is withheld: the previous implementation
 * (history d4e67c9..b1b5d45) emitted the first tap as a click
 * immediately, so the second touch always completed a double click
 * before any drag conversion could happen (DESIGN_NOTES 87).
 * Windows precision-touchpad behaviour (measured on a laptop
 * touchpad: the button is pressed on tap and held ~225ms):
 *
 *   - tap -> button down at once, held for pending_window_ms;
 *     nothing follows -> button up, completing the click,
 *   - tap, then a quick second tap -> double click,
 *   - tap, then second touch held / moved -> the same press
 *     continues as a drag, lift drops,
 *   - plain touch-and-move -> cursor movement only, no click,
 *   - stationary long press -> nothing (press-and-hold drag was
 *     removed: it fired when the user did not intend it).
 *
 * Two-finger tap and scroll still come from the sensor gestures;
 * seeing either cancels tap judging for the current touch so a
 * two-finger tap does not also produce a left click.
 */

#ifndef TPS43_TAP_LOGIC_H_
#define TPS43_TAP_LOGIC_H_

#include <stdbool.h>
#include <stdint.h>

struct wtd_config {
    uint32_t pending_window_ms; /* wait for a 2nd touch after a tap */
    uint32_t tap_max_ms;        /* longest contact that is a tap */
    int32_t tap_max_move;       /* most movement (rel units) in a tap */
    int32_t drag_move;          /* 2nd-touch movement that starts drag */
    uint32_t second_hold_ms;    /* 2nd touch held this long starts drag */
};

enum wtd_state {
    WTD_IDLE,
    WTD_TOUCH1,       /* first contact down */
    WTD_PENDING,      /* tap lifted, waiting out the window */
    WTD_TOUCH2,       /* second contact down within the window */
    WTD_DRAGGING,     /* button forced down until lift */
    WTD_CANCELLED,    /* touch down but judging cancelled (2-finger/scroll) */
};

enum wtd_action {
    WTD_ACT_NONE = 0,
    WTD_ACT_CLICK = 1 << 0,         /* emit single click down/up */
    WTD_ACT_DOUBLE_CLICK = 1 << 1,  /* emit down/up/down/up */
    WTD_ACT_BUTTON_DOWN = 1 << 2,   /* drag start */
    WTD_ACT_BUTTON_UP = 1 << 3,     /* drag end (drop) */
    WTD_ACT_SCHED_PENDING = 1 << 4, /* start pending-window timer */
    WTD_ACT_SCHED_HOLD = 1 << 5,    /* start second-hold timer */
    WTD_ACT_CANCEL_TIMER = 1 << 6,
};

struct wtd_logic {
    struct wtd_config cfg;
    enum wtd_state state;
    int64_t touch_start_ms;
    int32_t moved;
};

static inline void wtd_init(struct wtd_logic *l, const struct wtd_config *cfg) {
    l->cfg = *cfg;
    l->state = WTD_IDLE;
    l->touch_start_ms = 0;
    l->moved = 0;
}

static inline uint32_t wtd_touch_down(struct wtd_logic *l, int64_t now_ms) {
    switch (l->state) {
    case WTD_IDLE:
        l->state = WTD_TOUCH1;
        l->touch_start_ms = now_ms;
        l->moved = 0;
        return WTD_ACT_NONE;
    case WTD_PENDING:
        l->state = WTD_TOUCH2;
        l->touch_start_ms = now_ms;
        l->moved = 0;
        return WTD_ACT_CANCEL_TIMER | WTD_ACT_SCHED_HOLD;
    default:
        /* Repeated down edge (contact already tracked): ignore. */
        return WTD_ACT_NONE;
    }
}

static inline uint32_t wtd_touch_up(struct wtd_logic *l, int64_t now_ms) {
    int64_t dur = now_ms - l->touch_start_ms;

    switch (l->state) {
    case WTD_TOUCH1:
        if (dur <= (int64_t)l->cfg.tap_max_ms && l->moved <= l->cfg.tap_max_move) {
            l->state = WTD_PENDING;
            return WTD_ACT_BUTTON_DOWN | WTD_ACT_SCHED_PENDING;
        }
        l->state = WTD_IDLE;
        return WTD_ACT_NONE;
    case WTD_TOUCH2:
        /* Lifted before the hold timer and without dragging: the
         * held first press plus this tap make a double click
         * (up/down/up from here). */
        l->state = WTD_IDLE;
        return WTD_ACT_CANCEL_TIMER | WTD_ACT_DOUBLE_CLICK;
    case WTD_DRAGGING:
        l->state = WTD_IDLE;
        return WTD_ACT_BUTTON_UP;
    case WTD_CANCELLED:
        l->state = WTD_IDLE;
        return WTD_ACT_NONE;
    default:
        return WTD_ACT_NONE;
    }
}

/* delta_abs: |rel_x| or |rel_y| of one movement event. */
static inline uint32_t wtd_move(struct wtd_logic *l, int32_t delta_abs) {
    if (l->state == WTD_TOUCH1 || l->state == WTD_TOUCH2) {
        l->moved += delta_abs;
    }
    if (l->state == WTD_TOUCH2 && l->moved > l->cfg.drag_move) {
        l->state = WTD_DRAGGING;
        return WTD_ACT_CANCEL_TIMER; /* button already down */
    }
    return WTD_ACT_NONE;
}

/* Two-finger tap button, scroll wheel, three-finger swipe or pinch
 * zoom seen: stop judging this touch (and drop a withheld tap).
 * An ongoing drag is left alone. */
static inline uint32_t wtd_cancel(struct wtd_logic *l) {
    switch (l->state) {
    case WTD_TOUCH1:
        l->state = WTD_CANCELLED;
        return WTD_ACT_CANCEL_TIMER;
    case WTD_TOUCH2:
        /* Button is held from the first tap: release it. */
        l->state = WTD_CANCELLED;
        return WTD_ACT_CANCEL_TIMER | WTD_ACT_BUTTON_UP;
    case WTD_PENDING:
        l->state = WTD_IDLE;
        return WTD_ACT_CANCEL_TIMER | WTD_ACT_BUTTON_UP;
    default:
        return WTD_ACT_NONE;
    }
}

static inline uint32_t wtd_timer_expired(struct wtd_logic *l) {
    switch (l->state) {
    case WTD_PENDING:
        /* Held press released: the click completes here. */
        l->state = WTD_IDLE;
        return WTD_ACT_BUTTON_UP;
    case WTD_TOUCH2:
        /* Button already down from the first tap. */
        l->state = WTD_DRAGGING;
        return WTD_ACT_NONE;
    default:
        return WTD_ACT_NONE;
    }
}

/* Pinch zoom: accumulate REL_MISC deltas from the sensor and convert
 * to whole Ctrl+wheel steps. Returns the signed number of steps to
 * emit now; the remainder stays in *acc for the next event. A step
 * of <= 0 disables conversion (always 0 steps). */
static inline int32_t wtd_zoom_steps(int32_t *acc, int32_t delta, int32_t step) {
    if (step <= 0) {
        return 0;
    }
    *acc += delta;
    int32_t steps = *acc / step;
    *acc -= steps * step;
    return steps;
}

#endif /* TPS43_TAP_LOGIC_H_ */
