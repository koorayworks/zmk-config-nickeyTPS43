# SPDX-License-Identifier: MIT

if(CONFIG_ZMK_NICKEY_BOOT)
    target_sources(app PRIVATE src/nickey_boot.c)
endif()
