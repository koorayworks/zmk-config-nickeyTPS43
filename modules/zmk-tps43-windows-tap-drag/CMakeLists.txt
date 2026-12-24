# SPDX-License-Identifier: MIT

if(CONFIG_ZMK_TPS43_WINDOWS_TAP_DRAG)
    target_sources(app PRIVATE src/input_processor_windows_tap_drag.c)
endif()
