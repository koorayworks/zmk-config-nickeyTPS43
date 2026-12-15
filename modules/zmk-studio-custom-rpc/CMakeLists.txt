# SPDX-License-Identifier: MIT
#
# Custom Studio RPC (zmk.custom, field 100) module. See
# include/zmk/studio/custom.h and src/custom_rpc.c.

zephyr_include_directories(include)

if(CONFIG_ZMK_STUDIO_CUSTOM_RPC)
    zephyr_linker_sources(DATA_SECTIONS include/linker/zmk-rpc-custom-subsystems.ld)
    target_sources(app PRIVATE src/custom_rpc.c)

    # Intercept nanopb encode/decode of the studio Request/Response
    # messages; see src/custom_rpc.c for why.
    zephyr_link_libraries(-Wl,--wrap=pb_decode -Wl,--wrap=pb_encode)

    list(APPEND CMAKE_MODULE_PATH ${ZEPHYR_BASE}/modules/nanopb)
    include(nanopb)
    set(NANOPB_GENERATE_CPP_APPEND_PATH TRUE)
    set(NANOPB_GENERATE_CPP_STANDALONE OFF)

    zephyr_library()
    nanopb_generate_cpp(proto_srcs proto_hdrs RELPATH ${CMAKE_CURRENT_SOURCE_DIR}
                        ${CMAKE_CURRENT_SOURCE_DIR}/proto/zmk/custom.proto)
    target_include_directories(${ZEPHYR_CURRENT_LIBRARY} PUBLIC ${CMAKE_CURRENT_BINARY_DIR}
                                                                ${CMAKE_CURRENT_BINARY_DIR}/proto)
    target_sources(${ZEPHYR_CURRENT_LIBRARY} PRIVATE ${proto_srcs} ${proto_hdrs})

    target_include_directories(app PUBLIC ${CMAKE_CURRENT_BINARY_DIR}/proto)
    add_dependencies(app ${ZEPHYR_CURRENT_LIBRARY})
endif()
