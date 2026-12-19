/*
 * SPDX-License-Identifier: MIT
 *
 * Tap / double-tap-and-hold / press-and-hold for the Azoteq TPS43,
 * judged in firmware from raw contact (BTN_TOUCH) and movement.
 *
 * Why not the sensor gestures: two attempts (d4e67c9, 4eddc63) built
 * double-tap-hold on top of the IQS572 single-tap gesture, which the
 * geeksville driver reports as an instantaneous BTN_0 press+release.
 * On real hardware both came out as a plain double click: the second
 * tap's click was sent before any hold conversion could happen, and
 * the exact ordering of the tap gesture vs. BTN_TOUCH edges could not
 * be confirmed from code alone (DESIGN_NOTES 87). So the single-tap
 * and press-and-hold gestures are disabled in the overlay and this
 * processor judges everything itself:
 *
 *   - touch down/up edges come from BTN_TOUCH (num_fingers > 0 in the
 *     driver, reported before gesture handling in the same report),
 *   - a tap is a short touch with little movement; its click (BTN_0
 *     press) is emitted on lift, release injected shortly after,
 *   - a touch that starts within double-tap-window-ms of a tap lift
 *     becomes a held BTN_0 immediately at touch-down -- no click is
 *     sent first, so tap -> touch-and-move drags like a laptop
 *     trackpad, and a quick second tap still reads as double click
 *     (press at down, release at up),
 *   - a touch held still for press-hold-ms also becomes a held BTN_0
 *     (the old press-and-hold drag, judged here),
 *   - BTN_TOUCH itself is never forwarded (ZMK's listener maps it to
 *     the left button; DESIGN_NOTES 75).
 *
 * Two-finger tap (BTN_1) and scroll (wheel) still come from the
 * sensor gestures; seeing either during a touch cancels tap judging
 * for that touch so a two-finger tap does not also click BTN_0.
 *
 * Every state transition is logged at INF with a "dth:" prefix so a
 * USB-logging build shows exactly what was judged on hardware.
 *
 * Defaults (decided in code, 2026-12-19): window 500ms, tap at most
 * 250ms and 40 rel units of movement, press-hold 300ms. Making these
 * adjustable from MyKeebStudio is a later step; see DESIGN_NOTES 87.
 */

#define DT_DRV_COMPAT zmk_input_processor_double_tap_hold

#include <zephyr/device.h>
#include <zephyr/dt-bindings/input/input-event-codes.h>
#include <zephyr/input/input.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <stdlib.h>

#include <drivers/input_processor.h>
#include <zmk/endpoints.h>
#include <zmk/hid.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#define DTH_TAP_MAX_MS 250
#define DTH_TAP_MAX_MOVE 40
#define DTH_PRESS_HOLD_MS 300
#define DTH_CLICK_RELEASE_MS 20

struct dth_config {
    uint32_t window_ms;
};

struct dth_data {
    bool touching;
    bool holding; /* BTN_0 currently forced down (drag) */
    bool tap_cancelled;
    int64_t touch_start_ms;
    int64_t last_tap_lift_ms; /* 0 = none */
    int32_t moved;
    struct k_work_delayable press_hold_work;
    struct k_work_delayable click_release_work;
};

static void dth_button(bool press) {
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

static void dth_press_hold_work(struct k_work *work) {
    struct dth_data *data = CONTAINER_OF(work, struct dth_data, press_hold_work.work);
    if (data->touching && !data->holding && !data->tap_cancelled &&
        data->moved <= DTH_TAP_MAX_MOVE) {
        data->holding = true;
        LOG_INF("dth: press-hold start moved=%d", data->moved);
        dth_button(true);
    }
}

static void dth_click_release_work(struct k_work *work) {
    struct dth_data *data = CONTAINER_OF(work, struct dth_data, click_release_work.work);
    /* If the click merged into a double-tap hold, the button must
     * stay down; the eventual lift releases it. */
    if (!data->holding) {
        LOG_INF("dth: tap click release");
        dth_button(false);
    }
}

static int dth_handle_event(const struct device *dev, struct input_event *event, uint32_t param1,
                            uint32_t param2, struct zmk_input_processor_state *state) {
    ARG_UNUSED(param1);
    ARG_UNUSED(param2);
    ARG_UNUSED(state);

    struct dth_data *data = dev->data;
    const struct dth_config *cfg = dev->config;
    int64_t now = k_uptime_get();

    if (event->type == INPUT_EV_REL) {
        if (data->touching &&
            (event->code == INPUT_REL_X || event->code == INPUT_REL_Y)) {
            data->moved += abs(event->value);
        }
        if (event->code == INPUT_REL_WHEEL || event->code == INPUT_REL_HWHEEL) {
            data->tap_cancelled = true;
        }
        return ZMK_INPUT_PROC_CONTINUE;
    }

    if (event->type != INPUT_EV_KEY) {
        return ZMK_INPUT_PROC_CONTINUE;
    }

    if (event->code == INPUT_BTN_1 || event->code == INPUT_BTN_2) {
        LOG_INF("dth: other button code=%u value=%d (tap cancelled)", event->code, event->value);
        data->tap_cancelled = true;
        return ZMK_INPUT_PROC_CONTINUE;
    }

    if (event->code != INPUT_BTN_TOUCH) {
        /* BTN_0 from the sensor should not occur (gestures disabled);
         * pass anything else through untouched, but log it so a
         * logging build shows if clicks arrive via another path. */
        LOG_INF("dth: unexpected key code=%u value=%d touching=%d holding=%d", event->code,
                event->value, data->touching, data->holding);
        return ZMK_INPUT_PROC_CONTINUE;
    }

    if (event->value > 0) {
        data->touching = true;
        data->touch_start_ms = now;
        data->moved = 0;
        data->tap_cancelled = false;
        int64_t gap = data->last_tap_lift_ms ? now - data->last_tap_lift_ms : -1;
        LOG_INF("dth: touch down gap_since_tap=%lld", gap);
        if (!data->holding && gap >= 0 && gap <= cfg->window_ms) {
            data->holding = true;
            data->last_tap_lift_ms = 0;
            k_work_cancel_delayable(&data->click_release_work);
            event->code = INPUT_BTN_0;
            event->value = 1;
            LOG_INF("dth: double-tap hold start");
        } else {
            event->code = 0; /* KEY_RESERVED: listener ignores it */
            k_work_schedule(&data->press_hold_work, K_MSEC(DTH_PRESS_HOLD_MS));
        }
        return ZMK_INPUT_PROC_CONTINUE;
    }

    /* Touch up. */
    data->touching = false;
    k_work_cancel_delayable(&data->press_hold_work);
    int64_t dur = now - data->touch_start_ms;
    LOG_INF("dth: touch up dur=%lld moved=%d holding=%d cancelled=%d", dur, data->moved,
            data->holding, data->tap_cancelled);
    if (data->holding) {
        data->holding = false;
        event->code = INPUT_BTN_0;
        event->value = 0;
        LOG_INF("dth: hold end (drop)");
    } else if (!data->tap_cancelled && dur <= DTH_TAP_MAX_MS &&
               data->moved <= DTH_TAP_MAX_MOVE) {
        data->last_tap_lift_ms = now;
        event->code = INPUT_BTN_0;
        event->value = 1;
        k_work_schedule(&data->click_release_work, K_MSEC(DTH_CLICK_RELEASE_MS));
        LOG_INF("dth: tap click press");
    } else {
        event->code = 0;
    }
    return ZMK_INPUT_PROC_CONTINUE;
}

static int dth_init(const struct device *dev) {
    struct dth_data *data = dev->data;
    k_work_init_delayable(&data->press_hold_work, dth_press_hold_work);
    k_work_init_delayable(&data->click_release_work, dth_click_release_work);
    return 0;
}

static struct zmk_input_processor_driver_api dth_driver_api = {
    .handle_event = dth_handle_event,
};

#define DTH_INST(n)                                                                                \
    static const struct dth_config dth_config_##n = {                                              \
        .window_ms = DT_INST_PROP_OR(n, double_tap_window_ms, 500),                                \
    };                                                                                             \
    static struct dth_data dth_data_##n;                                                           \
    DEVICE_DT_INST_DEFINE(n, dth_init, NULL, &dth_data_##n, &dth_config_##n, POST_KERNEL,          \
                          CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &dth_driver_api);

DT_INST_FOREACH_STATUS_OKAY(DTH_INST)
