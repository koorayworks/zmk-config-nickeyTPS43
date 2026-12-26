/*
 * SPDX-License-Identifier: MIT
 *
 * Windows-style tap / double-tap / drag for the Azoteq TPS43.
 * The state machine itself lives in tap_logic.h (host-tested);
 * this file only translates Zephyr input events and timers.
 *
 * The sensor's single-tap and press-and-hold gestures are disabled
 * in the shield overlays: judging is done here from BTN_TOUCH edges
 * and movement, because the first tap must be withheld until the
 * double-tap window passes (DESIGN_NOTES 87/120). BTN_TOUCH is
 * consumed and never forwarded (ZMK's listener maps it to the left
 * button; DESIGN_NOTES 75). Two-finger tap (BTN_1), scroll (wheel)
 * and three-finger swipe (BTN_NORTH/SOUTH/EAST/WEST) still come
 * from the sensor and pass through (swipes are mapped to back /
 * forward by a behaviors processor later in the chain); seeing any
 * of them cancels tap judging for the current touch. Pinch zoom
 * arrives as REL_MISC, which no host understands, so it is
 * converted here to Ctrl+wheel steps and stopped. Doing it in this
 * module avoids another external dependency (beekeeb's
 * zmk-input-zoom converts to key presses, not Ctrl+wheel).
 *
 * Click sequences are emitted as direct HID reports spaced 20ms
 * apart so a double click (down/up/down/up) is not coalesced into
 * one report by the 10ms BLE connection interval.
 */

#define DT_DRV_COMPAT zmk_input_processor_windows_tap_drag

#include <zephyr/device.h>
#include <zephyr/dt-bindings/input/input-event-codes.h>
#include <zephyr/input/input.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <stdlib.h>

#include <drivers/input_processor.h>
#include <dt-bindings/zmk/hid_usage_pages.h>
#include <dt-bindings/zmk/modifiers.h>
#include <zmk/endpoints.h>
#include <zmk/hid.h>

#include "tap_logic.h"

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#define WTD_CLICK_STEP_MS 20

struct wtd_dev_config {
    struct wtd_config logic;
    int32_t zoom_step; /* REL_MISC units per Ctrl+wheel step */
};

struct wtd_dev_data {
    struct wtd_logic logic;
    struct k_work_delayable timer_work;
    struct k_work_delayable seq_work;
    uint8_t seq_steps; /* remaining click-sequence edges */
    bool seq_press;    /* next edge is a press */
    int32_t zoom_acc;  /* accumulated REL_MISC remainder */
};

static void wtd_button(bool press) {
#if IS_ENABLED(CONFIG_ZMK_POINTING)
    if (press) {
        zmk_hid_mouse_button_press(0);
    } else {
        zmk_hid_mouse_button_release(0);
    }
    zmk_endpoint_send_mouse_report();
#else
    ARG_UNUSED(press);
#endif
}

static void wtd_seq_work(struct k_work *work) {
    struct wtd_dev_data *data = CONTAINER_OF(work, struct wtd_dev_data, seq_work.work);

    if (data->seq_steps == 0) {
        return;
    }
    wtd_button(data->seq_press);
    data->seq_press = !data->seq_press;
    if (--data->seq_steps > 0) {
        k_work_schedule(&data->seq_work, K_MSEC(WTD_CLICK_STEP_MS));
    }
}

static void wtd_start_click_seq(struct wtd_dev_data *data, uint8_t edges, bool first_press) {
    k_work_cancel_delayable(&data->seq_work);
    data->seq_steps = edges;
    data->seq_press = first_press;
    wtd_seq_work(&data->seq_work.work);
}

static void wtd_apply(struct wtd_dev_data *data, const struct wtd_dev_config *cfg,
                      uint32_t actions) {
    if (actions & WTD_ACT_CANCEL_TIMER) {
        k_work_cancel_delayable(&data->timer_work);
    }
    if (cfg != NULL && (actions & WTD_ACT_SCHED_PENDING)) {
        k_work_schedule(&data->timer_work, K_MSEC(cfg->logic.pending_window_ms));
    }
    if (cfg != NULL && (actions & WTD_ACT_SCHED_HOLD)) {
        k_work_schedule(&data->timer_work, K_MSEC(cfg->logic.second_hold_ms));
    }
    if (actions & WTD_ACT_CLICK) {
        LOG_INF("wtd: single click");
        wtd_start_click_seq(data, 2, true);
    }
    if (actions & WTD_ACT_DOUBLE_CLICK) {
        LOG_INF("wtd: double click");
        /* Button already down from the first tap: up/down/up. */
        wtd_start_click_seq(data, 3, false);
    }
    if (actions & WTD_ACT_BUTTON_DOWN) {
        /* A click sequence still running would fight the drag. */
        k_work_cancel_delayable(&data->seq_work);
        data->seq_steps = 0;
        LOG_INF("wtd: drag start");
        wtd_button(true);
    }
    if (actions & WTD_ACT_BUTTON_UP) {
        k_work_cancel_delayable(&data->seq_work);
        data->seq_steps = 0;
        LOG_INF("wtd: drag end (drop)");
        wtd_button(false);
    }
}

static void wtd_timer_work(struct k_work *work) {
    struct wtd_dev_data *data = CONTAINER_OF(work, struct wtd_dev_data, timer_work.work);
    /* cfg is only needed for scheduling, which timer expiry never does. */
    wtd_apply(data, NULL, wtd_timer_expired(&data->logic));
}

/* Emit |steps| Ctrl+wheel steps (sign = wheel direction). Ctrl is
 * registered only around the wheel report so a physically held Ctrl
 * (reference-counted in ZMK's HID layer) is not disturbed. */
static void wtd_zoom_emit(int32_t steps) {
#if IS_ENABLED(CONFIG_ZMK_POINTING)
    if (steps == 0) {
        return;
    }
    if (steps > 5) {
        steps = 5;
    } else if (steps < -5) {
        steps = -5;
    }
    int16_t dir = steps > 0 ? 1 : -1;
    zmk_hid_register_mods(MOD_LCTL);
    zmk_endpoint_send_report(HID_USAGE_KEY);
    for (int32_t i = 0; i < (steps > 0 ? steps : -steps); i++) {
        zmk_hid_mouse_scroll_set(0, dir);
        zmk_endpoint_send_mouse_report();
    }
    zmk_hid_mouse_scroll_set(0, 0);
    zmk_hid_unregister_mods(MOD_LCTL);
    zmk_endpoint_send_report(HID_USAGE_KEY);
#else
    ARG_UNUSED(steps);
#endif
}

static int wtd_handle_event(const struct device *dev, struct input_event *event, uint32_t param1,
                            uint32_t param2, struct zmk_input_processor_state *state) {
    ARG_UNUSED(param1);
    ARG_UNUSED(param2);
    ARG_UNUSED(state);

    struct wtd_dev_data *data = dev->data;
    const struct wtd_dev_config *cfg = dev->config;
    int64_t now = k_uptime_get();

    if (event->type == INPUT_EV_REL) {
        if (event->code == INPUT_REL_X || event->code == INPUT_REL_Y) {
            /* Button-down (drag start) is emitted before the movement
             * event continues to the listener, so this movement is
             * already part of the drag. */
            wtd_apply(data, cfg, wtd_move(&data->logic, abs(event->value)));
        } else if (event->code == INPUT_REL_WHEEL || event->code == INPUT_REL_HWHEEL) {
            wtd_apply(data, cfg, wtd_cancel(&data->logic));
        } else if (event->code == INPUT_REL_MISC) {
            /* Pinch zoom: cancel tap judging, convert to Ctrl+wheel,
             * and stop the event (REL_MISC means nothing to hosts,
             * and code 0 would alias REL_X). */
            wtd_apply(data, cfg, wtd_cancel(&data->logic));
            wtd_zoom_emit(wtd_zoom_steps(&data->zoom_acc, event->value, cfg->zoom_step));
            return ZMK_INPUT_PROC_STOP;
        }
        return ZMK_INPUT_PROC_CONTINUE;
    }

    if (event->type != INPUT_EV_KEY) {
        return ZMK_INPUT_PROC_CONTINUE;
    }

    if (event->code == INPUT_BTN_1 || event->code == INPUT_BTN_2 ||
        event->code == INPUT_BTN_NORTH || event->code == INPUT_BTN_SOUTH ||
        event->code == INPUT_BTN_EAST || event->code == INPUT_BTN_WEST) {
        /* Two-finger tap / three-finger swipe: cancel tap judging
         * and pass through (swipes are mapped by the behaviors
         * processor later in the chain). */
        wtd_apply(data, cfg, wtd_cancel(&data->logic));
        return ZMK_INPUT_PROC_CONTINUE;
    }

    if (event->code == INPUT_BTN_TOUCH) {
        if (event->value > 0) {
            wtd_apply(data, cfg, wtd_touch_down(&data->logic, now));
        } else {
            wtd_apply(data, cfg, wtd_touch_up(&data->logic, now));
        }
        event->code = 0; /* KEY_RESERVED: listener ignores it */
        return ZMK_INPUT_PROC_CONTINUE;
    }

    if (event->code == INPUT_BTN_0) {
        /* Sensor single-tap/press-and-hold are disabled, so BTN_0
         * should not arrive; swallow it rather than double-click. */
        LOG_INF("wtd: unexpected BTN_0 value=%d swallowed", event->value);
        event->code = 0;
        return ZMK_INPUT_PROC_CONTINUE;
    }

    return ZMK_INPUT_PROC_CONTINUE;
}

static int wtd_dev_init(const struct device *dev) {
    struct wtd_dev_data *data = dev->data;
    const struct wtd_dev_config *cfg = dev->config;

    wtd_init(&data->logic, &cfg->logic);
    k_work_init_delayable(&data->timer_work, wtd_timer_work);
    k_work_init_delayable(&data->seq_work, wtd_seq_work);
    return 0;
}

static struct zmk_input_processor_driver_api wtd_driver_api = {
    .handle_event = wtd_handle_event,
};

#define WTD_INST(n)                                                                                \
    static const struct wtd_dev_config wtd_config_##n = {                                          \
        .logic =                                                                                   \
            {                                                                                      \
                .pending_window_ms = DT_INST_PROP_OR(n, pending_window_ms, 225),                   \
                .tap_max_ms = DT_INST_PROP_OR(n, tap_max_ms, 400),                                 \
                .tap_max_move = DT_INST_PROP_OR(n, tap_max_move, 200),                             \
                .drag_move = DT_INST_PROP_OR(n, drag_move, 160),                                   \
                .second_hold_ms = DT_INST_PROP_OR(n, second_hold_ms, 200),                         \
            },                                                                                     \
        .zoom_step = DT_INST_PROP_OR(n, zoom_step, 15),                                            \
    };                                                                                             \
    static struct wtd_dev_data wtd_data_##n;                                                       \
    DEVICE_DT_INST_DEFINE(n, wtd_dev_init, NULL, &wtd_data_##n, &wtd_config_##n, POST_KERNEL,           \
                          CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &wtd_driver_api);

DT_INST_FOREACH_STATUS_OKAY(WTD_INST)
