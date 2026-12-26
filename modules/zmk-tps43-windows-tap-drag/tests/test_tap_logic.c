/*
 * SPDX-License-Identifier: MIT
 *
 * Host test for the Windows-style tap state machine.
 * Build & run: cc -std=c11 -Wall -Wextra -o /tmp/test_tap_logic \
 *   tests/test_tap_logic.c && /tmp/test_tap_logic
 */

#include <assert.h>
#include <stdio.h>

#include "../src/tap_logic.h"

static const struct wtd_config CFG = {
    .pending_window_ms = 225,
    .tap_max_ms = 400,
    .tap_max_move = 200,
    .drag_move = 160,
    .second_hold_ms = 200,
};

static struct wtd_logic fresh(void) {
    struct wtd_logic l;
    wtd_init(&l, &CFG);
    return l;
}

/* One tap: down at t, small move, up at t+100. Returns up actions. */
static uint32_t tap(struct wtd_logic *l, int64_t t) {
    assert(wtd_touch_down(l, t) == WTD_ACT_NONE);
    assert(wtd_move(l, 40) == WTD_ACT_NONE);
    return wtd_touch_up(l, t + 100);
}

int main(void) {
    /* Single tap: withheld, click only after the window expires. */
    {
        struct wtd_logic l = fresh();
        assert(tap(&l, 0) == (WTD_ACT_BUTTON_DOWN | WTD_ACT_SCHED_PENDING));
        assert(l.state == WTD_PENDING);
        assert(wtd_timer_expired(&l) == WTD_ACT_BUTTON_UP);
        assert(l.state == WTD_IDLE);
        printf("ok single\n");
    }

    /* Double tap: second quick tap -> double click, no single. */
    {
        struct wtd_logic l = fresh();
        assert(tap(&l, 0) == (WTD_ACT_BUTTON_DOWN | WTD_ACT_SCHED_PENDING));
        uint32_t a = wtd_touch_down(&l, 200); /* within 225ms window */
        assert(a == (WTD_ACT_CANCEL_TIMER | WTD_ACT_SCHED_HOLD));
        assert(wtd_move(&l, 30) == WTD_ACT_NONE);
        a = wtd_touch_up(&l, 300);
        assert(a == (WTD_ACT_CANCEL_TIMER | WTD_ACT_DOUBLE_CLICK));
        assert(l.state == WTD_IDLE);
        printf("ok double\n");
    }

    /* Double-tap drag by movement: button down once movement passes
     * the threshold, up on lift. */
    {
        struct wtd_logic l = fresh();
        assert(tap(&l, 0) == (WTD_ACT_BUTTON_DOWN | WTD_ACT_SCHED_PENDING));
        wtd_touch_down(&l, 200);
        assert(wtd_move(&l, 100) == WTD_ACT_NONE);
        uint32_t a = wtd_move(&l, 100); /* cumulative 200 > 160 */
        assert(a == WTD_ACT_CANCEL_TIMER); /* button already down */
        assert(l.state == WTD_DRAGGING);
        assert(wtd_move(&l, 500) == WTD_ACT_NONE); /* drag movement */
        assert(wtd_touch_up(&l, 900) == WTD_ACT_BUTTON_UP);
        assert(l.state == WTD_IDLE);
        printf("ok drag-by-move\n");
    }

    /* Double-tap drag by holding the second touch still. */
    {
        struct wtd_logic l = fresh();
        assert(tap(&l, 0) == (WTD_ACT_BUTTON_DOWN | WTD_ACT_SCHED_PENDING));
        wtd_touch_down(&l, 200);
        assert(wtd_timer_expired(&l) == WTD_ACT_NONE); /* already down */
        assert(l.state == WTD_DRAGGING);
        assert(wtd_touch_up(&l, 800) == WTD_ACT_BUTTON_UP);
        printf("ok drag-by-hold\n");
    }

    /* Plain touch-and-move: no click, no pending. */
    {
        struct wtd_logic l = fresh();
        assert(wtd_touch_down(&l, 0) == WTD_ACT_NONE);
        assert(wtd_move(&l, 850) == WTD_ACT_NONE);
        assert(wtd_touch_up(&l, 272) == WTD_ACT_NONE);
        assert(l.state == WTD_IDLE);
        printf("ok plain-move\n");
    }

    /* Slow tap (350ms contact) still counts as a tap. */
    {
        struct wtd_logic l = fresh();
        wtd_touch_down(&l, 0);
        assert(wtd_touch_up(&l, 350) == (WTD_ACT_BUTTON_DOWN | WTD_ACT_SCHED_PENDING));
        assert(wtd_timer_expired(&l) == WTD_ACT_BUTTON_UP);
        printf("ok slow-tap\n");
    }

    /* Stationary long press: no drag, no click (press-and-hold off). */
    {
        struct wtd_logic l = fresh();
        wtd_touch_down(&l, 0);
        assert(wtd_touch_up(&l, 600) == WTD_ACT_NONE);
        assert(l.state == WTD_IDLE);
        printf("ok long-press-nothing\n");
    }

    /* Two-finger tap: cancel during touch -> no left click. */
    {
        struct wtd_logic l = fresh();
        wtd_touch_down(&l, 0);
        assert(wtd_cancel(&l) == WTD_ACT_CANCEL_TIMER);
        assert(wtd_touch_up(&l, 100) == WTD_ACT_NONE);
        assert(l.state == WTD_IDLE);
        printf("ok two-finger\n");
    }

    /* Two-finger tap as the second touch: withheld tap is dropped,
     * no double click. */
    {
        struct wtd_logic l = fresh();
        assert(tap(&l, 0) == (WTD_ACT_BUTTON_DOWN | WTD_ACT_SCHED_PENDING));
        wtd_touch_down(&l, 200);
        assert(wtd_cancel(&l) == (WTD_ACT_CANCEL_TIMER | WTD_ACT_BUTTON_UP));
        assert(wtd_touch_up(&l, 300) == WTD_ACT_NONE);
        assert(l.state == WTD_IDLE);
        printf("ok two-finger-second\n");
    }

    /* Scroll during touch cancels tap judging. */
    {
        struct wtd_logic l = fresh();
        wtd_touch_down(&l, 0);
        wtd_cancel(&l); /* wheel */
        assert(wtd_touch_up(&l, 120) == WTD_ACT_NONE);
        printf("ok scroll-cancel\n");
    }

    /* Slow second touch after the window: two separate singles.
     * (Timer fires first, then the next tap is a fresh first tap.) */
    {
        struct wtd_logic l = fresh();
        assert(tap(&l, 0) == (WTD_ACT_BUTTON_DOWN | WTD_ACT_SCHED_PENDING));
        assert(wtd_timer_expired(&l) == WTD_ACT_BUTTON_UP);
        assert(tap(&l, 1000) == (WTD_ACT_BUTTON_DOWN | WTD_ACT_SCHED_PENDING));
        assert(wtd_timer_expired(&l) == WTD_ACT_BUTTON_UP);
        printf("ok two-singles\n");
    }

    /* Three-finger swipe during touch cancels tap judging. */
    {
        struct wtd_logic l = fresh();
        wtd_touch_down(&l, 0);
        assert(wtd_cancel(&l) == WTD_ACT_CANCEL_TIMER); /* swipe code */
        assert(wtd_touch_up(&l, 150) == WTD_ACT_NONE);
        assert(l.state == WTD_IDLE);
        printf("ok swipe-cancel\n");
    }

    /* Pinch zoom as the second touch: withheld tap dropped. */
    {
        struct wtd_logic l = fresh();
        assert(tap(&l, 0) == (WTD_ACT_BUTTON_DOWN | WTD_ACT_SCHED_PENDING));
        wtd_touch_down(&l, 200);
        assert(wtd_cancel(&l) == (WTD_ACT_CANCEL_TIMER | WTD_ACT_BUTTON_UP));
        assert(wtd_touch_up(&l, 400) == WTD_ACT_NONE);
        printf("ok zoom-cancel\n");
    }

    /* Zoom accumulator: remainders carry, sign flips work. */
    {
        int32_t acc = 0;
        assert(wtd_zoom_steps(&acc, 10, 15) == 0 && acc == 10);
        assert(wtd_zoom_steps(&acc, 10, 15) == 1 && acc == 5);
        assert(wtd_zoom_steps(&acc, 40, 15) == 3 && acc == 0);
        assert(wtd_zoom_steps(&acc, -20, 15) == -1 && acc == -5);
        assert(wtd_zoom_steps(&acc, -10, 15) == -1 && acc == 0);
        assert(wtd_zoom_steps(&acc, 100, 0) == 0 && acc == 0);
        printf("ok zoom-steps\n");
    }

    printf("ALL PASS\n");
    return 0;
}
