/*
 * Copyright (c) 2026 The Nickey44 TPS43 Project Contributors
 *
 * SPDX-License-Identifier: MIT
 *
 * Custom ZMK Studio RPC subsystems: the unofficial "zmk.custom"
 * extension (field 100) used by MyKeebStudio and cormoran's modules,
 * implemented as a standalone module for official ZMK v0.4-series
 * trees. The API surface matches what
 * zmk-module-runtime-input-processor and zmk-feature-custom-settings
 * expect from <zmk/studio/custom.h>.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <pb.h>
#include <zephyr/sys/iterable_sections.h>
#include <zephyr/sys/util.h>

#include <zmk/event_manager.h>
#include <zmk/studio/rpc.h>
#include <zmk/custom.pb.h>

struct zmk_rpc_custom_subsystem_meta {
    const char *const *ui_urls;
    uint8_t ui_url_count;
    enum zmk_studio_rpc_handler_security security;
};

/**
 * @brief Fill the ui_urls/ui_url_count fields of a subsystem meta.
 * Usage: static struct zmk_rpc_custom_subsystem_meta meta = {
 *            ZMK_RPC_CUSTOM_SUBSYSTEM_UI_URLS("https://..."),
 *            .security = ZMK_STUDIO_RPC_HANDLER_UNSECURED,
 *        };
 */
#define ZMK_RPC_CUSTOM_SUBSYSTEM_UI_URLS(...)                                                      \
    .ui_urls = (const char *const[]){__VA_ARGS__, NULL},                                           \
    .ui_url_count = (uint8_t)(sizeof((const char *const[]){__VA_ARGS__, NULL}) / sizeof(const char *) - 1)

typedef bool (*zmk_rpc_custom_subsystem_handler_t)(const zmk_custom_CallRequest *request,
                                                   pb_callback_t *encode_response);

struct zmk_rpc_custom_subsystem {
    const char *identifier;
    const struct zmk_rpc_custom_subsystem_meta *meta;
    zmk_rpc_custom_subsystem_handler_t handler;
};

/**
 * @brief Register a custom RPC subsystem. The subsystem identifier is
 * the stringified @p _name; its index is its position in the
 * zmk_rpc_custom_subsystem iterable section.
 */
#define ZMK_RPC_CUSTOM_SUBSYSTEM(_name, _meta, _handler)                                          \
    static bool _handler(const zmk_custom_CallRequest *request, pb_callback_t *encode_response);  \
    STRUCT_SECTION_ITERABLE(zmk_rpc_custom_subsystem, _name##_custom_subsystem) = {                \
        .identifier = #_name,                                                                      \
        .meta = (_meta),                                                                          \
        .handler = (_handler),                                                                     \
    }

/**
 * @brief Encode @p message (descriptor @p fields) as a protobuf bytes
 * field (field number 2, the payload field of CallResponse /
 * CustomNotification) into @p stream.
 */
bool zmk_rpc_custom_subsystem_encode_response_payload(pb_ostream_t *stream,
                                                      const pb_field_t *field,
                                                      const pb_msgdesc_t *fields,
                                                      const void *message);

void *zmk_rpc_custom_subsystem_response_buffer_allocate(
    void *buffer, size_t buffer_size,
    bool (*encode)(pb_ostream_t *stream, const pb_field_t *field, void *const *arg),
    pb_callback_t *encode_response);

/**
 * @brief Declare the static response buffer for a subsystem. Pair with
 * ZMK_RPC_CUSTOM_SUBSYSTEM_RESPONSE_BUFFER_ALLOCATE in the handler.
 */
#define ZMK_RPC_CUSTOM_SUBSYSTEM_RESPONSE_BUFFER(_name, _type)                                     \
    static _type _name##_custom_response_buffer;                                                   \
    static bool _name##_custom_encode_response(pb_ostream_t *stream, const pb_field_t *field,      \
                                               void *const *arg) {                                 \
        ARG_UNUSED(arg);                                                                           \
        return zmk_rpc_custom_subsystem_encode_response_payload(                                   \
            stream, field, _type##_fields, &_name##_custom_response_buffer);                       \
    }

/**
 * @brief Zero the subsystem response buffer, point @p _encode_response
 * at its encoder, and return the buffer for the handler to fill in.
 */
#define ZMK_RPC_CUSTOM_SUBSYSTEM_RESPONSE_BUFFER_ALLOCATE(_name, _encode_response)                 \
    zmk_rpc_custom_subsystem_response_buffer_allocate(                                             \
        &_name##_custom_response_buffer, sizeof(_name##_custom_response_buffer),                   \
        _name##_custom_encode_response,                                                            \
                                                      (_encode_response))

struct zmk_studio_custom_notification {
    uint8_t subsystem_index;
    pb_callback_t encode_payload;
};

ZMK_EVENT_DECLARE(zmk_studio_custom_notification);
