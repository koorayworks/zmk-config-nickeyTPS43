# SPDX-License-Identifier: MIT

if(CONFIG_ZMK_TPS43_DOUBLE_TAP_HOLD)
    target_sources(app PRIVATE src/input_processor_double_tap_hold.c)
endif()
