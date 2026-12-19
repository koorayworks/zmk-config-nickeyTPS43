/*
 * SPDX-License-Identifier: MIT
 *
 * Double-tap-and-hold for the Azoteq TPS43.
 *
 * The IQS572 gesture set (single tap / press-and-hold / two-finger tap /
 * scroll / swipes) has no double-tap gesture, and the geeksville driver
 * reports a tap as an instantaneous BTN_0 press+release, while BTN_TOUCH
 * tracks raw contact. This processor sits at the head of the input
 * listener chain and:
 *
 *   - drops BTN_TOUCH (ZMK's listener would map it to the left button,
 *     which made every touch a held button; DESIGN_NOTES 75),
 *   - recognises a tap click as a short BTN_0 press+release pair,
 *   - if the next touch starts within double-tap-window-ms of that tap,
 *     turns that touch into a held BTN_0 until the finger lifts
 *     (tap, then touch-and-move = drag, like a laptop trackpad).
 *
 * Tap recognition must not depend on the touching flag: the sensor's
 * tap event can be reported while contact still reads as down, or only
 * after the finger has already touched down again for the second tap
 * (the first version required "BTN_0 while not touching" and on real
 * hardware the gesture came out as a plain double click; DESIGN_NOTES
 * 87). A tap pair is therefore identified by its short press duration
 * alone, which also separates it from press-and-hold (its BTN_0 stays
 * down for as long as the finger does). If a tap pair completes while
 * a touch is already down, that touch is converted into the hold on
 * the spot: the press has already been forwarded, so suppressing the
 * release keeps the button down until BTN_TOUCH reports the lift.
 *
 * The first tap's click is sent immediately (click-first): delaying it
 * to see whether a second tap follows would add window-length latency
 * to every click. If the second touch is itself a quick tap, the
 * driver's trailing tap click is suppressed so the sequence stays a
 * double click instead of becoming a triple click.
 *
 * Defaults (decided in code, 2026-12-19): window 500ms (the usual OS
 * double-click threshold), tap pair at most 100ms. Making these
 * adjustable from MyKeebStudio is a later step; see DESIGN_NOTES 87.
 */

#define DT_DRV_COMPAT zmk_input_processor_double_tap_hold

#include <zephyr/device.h>
#include <zephyr/dt-bindings/input/input-event-codes.h>
#include <zephyr/input/input.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include <drivers/input_processor.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

/* A driver tap click is an instantaneous press+release; anything held
 * longer than this is press-and-hold, not a tap. */
#define DTH_TAP_PAIR_MAX_MS 100
/* A hold shorter than this was really the second tap of a double
 * click; suppress the driver's trailing tap click after it. */
#define DTH_SHORT_HOLD_MS 200
#define DTH_SUPPRESS_TAP_MS 100

struct dth_config {
    uint32_t window_ms;
};

struct dth_data {
    bool touching;
    bool holding;          /* double-tap hold: BTN_0 currently forced down */
    int64_t last_tap_ms;   /* uptime of last tap click, 0 = none */
    int64_t hold_start_ms;
    int64_t btn0_press_ms; /* uptime of an unmatched BTN_0 press, 0 = none */
    bool btn0_press_while_holding;
    int64_t suppress_tap_until_ms; /* drop a trailing tap click before this */
    bool suppressing;              /* inside the suppressed press/release pair */
};

static int dth_handle_event(const struct device *dev, struct input_event *event, uint32_t param1,
                            uint32_t param2, struct zmk_input_processor_state *state) {
    ARG_UNUSED(param1);
    ARG_UNUSED(param2);
    ARG_UNUSED(state);

    if (event->type != INPUT_EV_KEY) {
        return ZMK_INPUT_PROC_CONTINUE;
    }

    const struct dth_config *cfg = dev->config;
    struct dth_data *data = dev->data;
    int64_t now = k_uptime_get();

    if (event->code == INPUT_BTN_TOUCH) {
        if (event->value > 0) {
            data->touching = true;
            if (!data->holding && data->last_tap_ms != 0 &&
                now - data->last_tap_ms <= cfg->window_ms) {
                data->holding = true;
                data->hold_start_ms = now;
                data->last_tap_ms = 0;
                event->code = INPUT_BTN_0;
                event->value = 1;
                LOG_DBG("double-tap hold start");
            } else {
                event->code = 0; /* KEY_RESERVED: listener ignores it */
            }
        } else {
            data->touching = false;
            if (data->holding) {
                data->holding = false;
                /* A quick second tap also produces the driver's tap
                 * click right after this release; suppress that pair
                 * so the gesture reads as a double click. A real drag
                 * lasts longer than the sensor tap time and produces
                 * no trailing tap, so the short window is safe. If the
                 * hold was converted from a late tap event, that tap
                 * was already consumed and no trailing click follows;
                 * suppressing a click in this window is still the
                 * double-click reading. */
                if (now - data->hold_start_ms <= DTH_SHORT_HOLD_MS) {
                    data->suppress_tap_until_ms = now + DTH_SUPPRESS_TAP_MS;
                    /* Re-arm so a deliberate tap-tap-touch still holds
                     * even if this lift was the tap's own contact
                     * ending after a late tap event. */
                    data->last_tap_ms = now;
                }
                event->code = INPUT_BTN_0;
                event->value = 0;
                LOG_DBG("double-tap hold end");
            } else {
                event->code = 0;
            }
        }
        return ZMK_INPUT_PROC_CONTINUE;
    }

    if (event->code == INPUT_BTN_0) {
        if (data->suppressing) {
            event->code = 0;
            if (event->value == 0) {
                data->suppressing = false;
            }
            return ZMK_INPUT_PROC_CONTINUE;
        }
        if (event->value > 0) {
            if (now <= data->suppress_tap_until_ms && !data->holding) {
                data->suppressing = true;
                event->code = 0;
                return ZMK_INPUT_PROC_CONTINUE;
            }
            data->btn0_press_ms = now;
            data->btn0_press_while_holding = data->holding;
            return ZMK_INPUT_PROC_CONTINUE;
        }
        /* BTN_0 release: a short pair is a tap click, a long one is
         * the end of press-and-hold. */
        bool short_pair = data->btn0_press_ms != 0 &&
                          now - data->btn0_press_ms <= DTH_TAP_PAIR_MAX_MS &&
                          !data->btn0_press_while_holding;
        data->btn0_press_ms = 0;
        data->btn0_press_while_holding = false;
        if (!short_pair || data->holding) {
            return ZMK_INPUT_PROC_CONTINUE;
        }
        if (data->touching) {
            /* The tap event arrived after the finger was already down
             * again (or contact never read as up between the taps).
             * The press was forwarded as a click; keep the button
             * down by swallowing this release and hold until lift. */
            data->holding = true;
            data->hold_start_ms = now;
            data->last_tap_ms = 0;
            event->code = 0;
            LOG_DBG("double-tap hold start (late tap event)");
        } else {
            /* Arm double-tap detection from the tap click. */
            data->last_tap_ms = now;
        }
    }

    return ZMK_INPUT_PROC_CONTINUE;
}

static struct zmk_input_processor_driver_api dth_driver_api = {
    .handle_event = dth_handle_event,
};

#define DTH_INST(n)                                                                                \
    static const struct dth_config dth_config_##n = {                                              \
        .window_ms = DT_INST_PROP_OR(n, double_tap_window_ms, 500),                                \
    };                                                                                             \
    static struct dth_data dth_data_##n;                                                           \
    DEVICE_DT_INST_DEFINE(n, NULL, NULL, &dth_data_##n, &dth_config_##n, POST_KERNEL,              \
                          CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &dth_driver_api);

DT_INST_FOREACH_STATUS_OKAY(DTH_INST)
