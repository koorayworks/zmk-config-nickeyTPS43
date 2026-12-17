/*
 * Copyright (c) 2026 The Nickey44 TPS43 Project Contributors
 *
 * SPDX-License-Identifier: MIT
 *
 * Custom Studio RPC (zmk.custom, field 100) for official ZMK trees.
 *
 * The official studio proto has no field 100 and rpc.c has no dispatch
 * hook, so this module intercepts at the nanopb boundary instead of
 * patching the ZMK tree:
 *
 * - __wrap_pb_decode: when rpc.c decodes a zmk.studio.Request, the
 *   whole frame is captured first. Frames carrying field 100 are
 *   dispatched to the registered custom subsystems here and the
 *   encoded response is stashed; rpc.c then produces its usual
 *   RPC_NOT_FOUND response, which __wrap_pb_encode replaces with the
 *   stashed bytes. Other frames are decoded normally from the capture.
 * - Notifications raised via zmk_studio_custom_notification are
 *   encoded here and forwarded through the official
 *   zmk_studio_rpc_notification event with a marker notification
 *   (which_subsystem == 0), which __wrap_pb_encode likewise replaces.
 */

#include <errno.h>
#include <string.h>

#include <pb_decode.h>
#include <pb_encode.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include <proto/zmk/studio.pb.h>
#include <zmk/event_manager.h>
#include <zmk/studio/core.h>
#include <zmk/studio/custom.h>
#include <zmk/studio/rpc.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

ZMK_EVENT_IMPL(zmk_studio_custom_notification);

#define CUSTOM_FIELD_NUMBER 100
#define FRAME_CAPTURE_SIZE 1024
/* Payloads are capped at 768 B by custom.options; the capture
 * buffers only need room for tag + length + payload + the
 * few wrapping fields around it. */
#define PAYLOAD_CAPTURE_SIZE 800
#define WIRE_CAPTURE_SIZE 832

bool __real_pb_decode(pb_istream_t *stream, const pb_msgdesc_t *fields, void *dest_struct);
bool __real_pb_encode(pb_ostream_t *stream, const pb_msgdesc_t *fields, const void *src_struct);

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

bool zmk_rpc_custom_subsystem_encode_response_payload(pb_ostream_t *stream,
                                                      const pb_field_t *field,
                                                      const pb_msgdesc_t *fields,
                                                      const void *message) {
    ARG_UNUSED(field);
    size_t size;
    if (!pb_get_encoded_size(&size, fields, message)) {
        return false;
    }
    /* Payload is field 2 in both CallResponse and CustomNotification. */
    if (!pb_encode_tag(stream, PB_WT_STRING, 2)) {
        return false;
    }
    if (!pb_encode_varint(stream, size)) {
        return false;
    }
    return pb_encode(stream, fields, message);
}

void *zmk_rpc_custom_subsystem_response_buffer_allocate(
    void *buffer, size_t buffer_size,
    bool (*encode)(pb_ostream_t *stream, const pb_field_t *field, void *const *arg),
    pb_callback_t *encode_response) {
    memset(buffer, 0, buffer_size);
    if (encode_response) {
        encode_response->funcs.encode = encode;
        encode_response->arg = NULL;
    }
    return buffer;
}

static bool write_all(pb_ostream_t *stream, const uint8_t *buf, size_t len) {
    /* Bypass pb_write, so maintain bytes_written ourselves: callers
     * use it as the length of the enclosing field, and without this
     * the stashed response was truncated to just its tag/length
     * prefix (listCustomSubsystems decoded as a 2-byte frame). */
    if (stream->bytes_written + len > stream->max_size) {
        return false;
    }
    if (!stream->callback(stream, buf, len)) {
        return false;
    }
    stream->bytes_written += len;
    return true;
}

/* Encode a length-delimited field: tag + varint length + bytes. */
static bool encode_bytes_field(pb_ostream_t *stream, uint32_t field_number, const uint8_t *buf,
                               size_t len) {
    return pb_encode_tag(stream, PB_WT_STRING, field_number) && pb_encode_varint(stream, len) &&
           (len == 0 || write_all(stream, buf, len));
}

/* ------------------------------------------------------------------ */
/* Pending wire bytes replaced in __wrap_pb_encode                     */
/* ------------------------------------------------------------------ */

static uint8_t pending_response_wire[WIRE_CAPTURE_SIZE];
static size_t pending_response_len;
static bool pending_response_valid;

static uint8_t pending_notification_wire[WIRE_CAPTURE_SIZE];
static size_t pending_notification_len;
static bool pending_notification_valid;
static K_MUTEX_DEFINE(pending_notification_mutex);

/* Ping-pong scratch for the encode chains below. These must be
 * static, not stack: the RPC thread stack is 4 KiB and the
 * original stack version of handle_custom_request needed a
 * 7.8 KiB frame, overflowing it on every custom request
 * (listCustomSubsystems never answered). Two buffers suffice
 * because each encode step copies the previous one. The
 * notification path runs on the event thread, so it gets its
 * own pair. */
static uint8_t rpc_scratch[2][WIRE_CAPTURE_SIZE];
static uint8_t notif_scratch[2][WIRE_CAPTURE_SIZE];

/* ------------------------------------------------------------------ */
/* Custom request dispatch                                             */
/* ------------------------------------------------------------------ */

static struct zmk_rpc_custom_subsystem *subsystem_at(uint32_t index) {
    size_t count;
    STRUCT_SECTION_COUNT(zmk_rpc_custom_subsystem, &count);
    if (index >= count) {
        return NULL;
    }
    struct zmk_rpc_custom_subsystem *subsys;
    STRUCT_SECTION_GET(zmk_rpc_custom_subsystem, index, &subsys);
    return subsys;
}

/* Build studio Response{request_response{request_id, custom{...}}} wire
 * bytes into pending_response_wire. inner/inner_len is the encoded
 * zmk.custom.Response. */
static bool stash_custom_response(uint32_t request_id, const uint8_t *inner, size_t inner_len) {
    uint8_t *rr = rpc_scratch[1];
    pb_ostream_t rr_stream = pb_ostream_from_buffer(rr, WIRE_CAPTURE_SIZE);
    bool ok = pb_encode_tag(&rr_stream, PB_WT_VARINT, 1) &&
              pb_encode_varint(&rr_stream, request_id) &&
              encode_bytes_field(&rr_stream, CUSTOM_FIELD_NUMBER, inner, inner_len);
    if (!ok) {
        return false;
    }
    pb_ostream_t out = pb_ostream_from_buffer(pending_response_wire,
                                               sizeof(pending_response_wire));
    ok = encode_bytes_field(&out, 1, rr, rr_stream.bytes_written);
    if (!ok) {
        return false;
    }
    pending_response_len = out.bytes_written;
    pending_response_valid = true;
    return true;
}

static bool stash_meta_error(uint32_t request_id, zmk_meta_ErrorConditions error) {
    static zmk_studio_Response resp;
    resp = (zmk_studio_Response)zmk_studio_Response_init_zero;
    resp.which_type = zmk_studio_Response_request_response_tag;
    resp.type.request_response.request_id = request_id;
    resp.type.request_response.which_subsystem = zmk_studio_RequestResponse_meta_tag;
    resp.type.request_response.subsystem.meta.which_response_type =
        zmk_meta_Response_simple_error_tag;
    resp.type.request_response.subsystem.meta.response_type.simple_error = error;
    pb_ostream_t out = pb_ostream_from_buffer(pending_response_wire,
                                               sizeof(pending_response_wire));
    if (!__real_pb_encode(&out, &zmk_studio_Response_msg, &resp)) {
        return false;
    }
    pending_response_len = out.bytes_written;
    pending_response_valid = true;
    return true;
}

static bool handle_list_subsystems(uint32_t request_id) {
    /* Static, not stack: see rpc_scratch. Only the RPC thread
     * runs this path. */
    static zmk_custom_Response resp;
    resp = (zmk_custom_Response)zmk_custom_Response_init_zero;
    resp.which_response_type = zmk_custom_Response_list_custom_subsystems_tag;
    size_t count;
    STRUCT_SECTION_COUNT(zmk_rpc_custom_subsystem, &count);
    if (count > ARRAY_SIZE(resp.response_type.list_custom_subsystems.subsystems)) {
        count = ARRAY_SIZE(resp.response_type.list_custom_subsystems.subsystems);
    }
    resp.response_type.list_custom_subsystems.subsystems_count = count;
    for (size_t i = 0; i < count; i++) {
        struct zmk_rpc_custom_subsystem *subsys = subsystem_at(i);
        zmk_custom_CustomSubsystemInfo *info =
            &resp.response_type.list_custom_subsystems.subsystems[i];
        info->index = i;
        strncpy(info->identifier, subsys->identifier, sizeof(info->identifier) - 1);
        if (subsys->meta) {
            size_t urls = MIN(subsys->meta->ui_url_count, ARRAY_SIZE(info->ui_url));
            info->ui_url_count = urls;
            for (size_t u = 0; u < urls; u++) {
                strncpy(info->ui_url[u], subsys->meta->ui_urls[u], sizeof(info->ui_url[u]) - 1);
            }
        }
    }
    uint8_t *inner = rpc_scratch[0];
    pb_ostream_t inner_stream = pb_ostream_from_buffer(inner, WIRE_CAPTURE_SIZE);
    if (!__real_pb_encode(&inner_stream, &zmk_custom_Response_msg, &resp)) {
        return stash_meta_error(request_id, zmk_meta_ErrorConditions_MSG_ENCODE_FAILED);
    }
    return stash_custom_response(request_id, inner, inner_stream.bytes_written);
}

static bool handle_call(uint32_t request_id, const zmk_custom_CallRequest *call) {
    struct zmk_rpc_custom_subsystem *subsys = subsystem_at(call->subsystem_index);
    if (!subsys || !subsys->handler) {
        LOG_WRN("Custom RPC call for unknown subsystem %u", call->subsystem_index);
        return stash_meta_error(request_id, zmk_meta_ErrorConditions_RPC_NOT_FOUND);
    }
    if (subsys->meta && subsys->meta->security == ZMK_STUDIO_RPC_HANDLER_SECURED &&
        zmk_studio_core_get_lock_state() != ZMK_STUDIO_CORE_LOCK_STATE_UNLOCKED) {
        return stash_meta_error(request_id, zmk_meta_ErrorConditions_UNLOCK_REQUIRED);
    }

    pb_callback_t encode_response = {0};
    if (!subsys->handler(call, &encode_response) || !encode_response.funcs.encode) {
        return stash_meta_error(request_id, zmk_meta_ErrorConditions_GENERIC);
    }

    /* The handler encoder writes the payload as a bytes field
     * (tag + length + message); capture it. */
    uint8_t *payload_field = rpc_scratch[0];
    pb_ostream_t payload_stream = pb_ostream_from_buffer(payload_field, PAYLOAD_CAPTURE_SIZE);
    /* pb_field_t is pb_field_iter_t: pb_encode_tag_for_field derives
     * the wire type from .type, so it must say BYTES or the payload
     * field goes out as varint (tag 0x10) and clients drop it. */
    pb_field_t fake_field = {.tag = 2, .type = PB_LTYPE_BYTES};
    if (!encode_response.funcs.encode(&payload_stream, &fake_field, &encode_response.arg)) {
        return stash_meta_error(request_id, zmk_meta_ErrorConditions_MSG_ENCODE_FAILED);
    }

    /* zmk.custom.Response{call{subsystem_index, payload}} */
    uint8_t *call_resp = rpc_scratch[1];
    pb_ostream_t call_stream = pb_ostream_from_buffer(call_resp, WIRE_CAPTURE_SIZE);
    bool ok = pb_encode_tag(&call_stream, PB_WT_VARINT, 1) &&
              pb_encode_varint(&call_stream, call->subsystem_index) &&
              write_all(&call_stream, payload_field, payload_stream.bytes_written);
    if (!ok) {
        return stash_meta_error(request_id, zmk_meta_ErrorConditions_MSG_ENCODE_FAILED);
    }

    uint8_t *inner = rpc_scratch[0];
    pb_ostream_t inner_stream = pb_ostream_from_buffer(inner, WIRE_CAPTURE_SIZE);
    ok = encode_bytes_field(&inner_stream, 2, call_resp, call_stream.bytes_written);
    if (!ok) {
        return stash_meta_error(request_id, zmk_meta_ErrorConditions_MSG_ENCODE_FAILED);
    }
    return stash_custom_response(request_id, inner, inner_stream.bytes_written);
}

static bool handle_custom_request(uint32_t request_id, const uint8_t *buf, size_t len) {
    static zmk_custom_Request req;
    req = (zmk_custom_Request)zmk_custom_Request_init_zero;
    pb_istream_t stream = pb_istream_from_buffer(buf, len);
    if (!__real_pb_decode(&stream, &zmk_custom_Request_msg, &req)) {
        return stash_meta_error(request_id, zmk_meta_ErrorConditions_MSG_DECODE_FAILED);
    }
    switch (req.which_request_type) {
    case zmk_custom_Request_list_custom_subsystems_tag:
        return handle_list_subsystems(request_id);
    case zmk_custom_Request_call_tag:
        return handle_call(request_id, &req.request_type.call);
    default:
        return stash_meta_error(request_id, zmk_meta_ErrorConditions_RPC_NOT_FOUND);
    }
}

/* ------------------------------------------------------------------ */
/* nanopb interception                                                 */
/* ------------------------------------------------------------------ */

/* Scan a captured studio Request frame for request_id (field 1) and a
 * custom subsystem field (100). Returns true if field 100 is present. */
static bool scan_frame(const uint8_t *buf, size_t len, uint32_t *request_id,
                       const uint8_t **custom_buf, size_t *custom_len) {
    pb_istream_t stream = pb_istream_from_buffer(buf, len);
    *request_id = 0;
    *custom_buf = NULL;
    *custom_len = 0;
    while (stream.bytes_left > 0) {
        pb_wire_type_t wire_type;
        uint32_t tag;
        bool eof;
        if (!pb_decode_tag(&stream, &wire_type, &tag, &eof)) {
            return false;
        }
        if (eof) {
            break;
        }
        if (tag == 1 && wire_type == PB_WT_VARINT) {
            if (!pb_decode_varint32(&stream, request_id)) {
                return false;
            }
        } else if (tag == CUSTOM_FIELD_NUMBER && wire_type == PB_WT_STRING) {
            uint32_t size;
            if (!pb_decode_varint32(&stream, &size) || size > stream.bytes_left) {
                return false;
            }
            /* pb_istream_from_buffer state points at the next byte. */
            *custom_buf = (const uint8_t *)stream.state;
            *custom_len = size;
            stream.state = (uint8_t *)stream.state + size;
            stream.bytes_left -= size;
        } else {
            if (!pb_skip_field(&stream, wire_type)) {
                return false;
            }
        }
    }
    return *custom_buf != NULL;
}

bool __wrap_pb_decode(pb_istream_t *stream, const pb_msgdesc_t *fields, void *dest_struct) {
    if (fields != &zmk_studio_Request_msg) {
        return __real_pb_decode(stream, fields, dest_struct);
    }

    /* Capture the whole frame. The rpc.c read callback returns false
     * at the framing EOF marker. */
    static uint8_t frame[FRAME_CAPTURE_SIZE];
    size_t frame_len = 0;
    bool overflow = false;
    for (;;) {
        uint8_t byte;
        if (!stream->callback(stream, &byte, 1)) {
            break;
        }
        if (frame_len < sizeof(frame)) {
            frame[frame_len++] = byte;
        } else {
            overflow = true;
        }
    }
    if (overflow) {
        LOG_ERR("Studio RPC frame exceeds %u bytes", (unsigned)sizeof(frame));
        return false;
    }

    pending_response_valid = false;

    uint32_t request_id;
    const uint8_t *custom_buf;
    size_t custom_len;
    if (scan_frame(frame, frame_len, &request_id, &custom_buf, &custom_len)) {
        zmk_studio_core_reschedule_lock_timeout();
        if (!handle_custom_request(request_id, custom_buf, custom_len)) {
            return false;
        }
        /* rpc.c will look up subsystem choice 0, find nothing, and
         * send an RPC_NOT_FOUND response; __wrap_pb_encode replaces
         * it with the stashed custom response. */
        zmk_studio_Request *req = dest_struct;
        memset(req, 0, sizeof(*req));
        req->request_id = request_id;
        req->which_subsystem = 0;
        return true;
    }

    pb_istream_t frame_stream = pb_istream_from_buffer(frame, frame_len);
    return __real_pb_decode(&frame_stream, fields, dest_struct);
}

bool __wrap_pb_encode(pb_ostream_t *stream, const pb_msgdesc_t *fields, const void *src_struct) {
    if (fields == &zmk_studio_Response_msg) {
        const zmk_studio_Response *resp = src_struct;
        if (pending_response_valid &&
            resp->which_type == zmk_studio_Response_request_response_tag) {
            bool ok = write_all(stream, pending_response_wire, pending_response_len);
            pending_response_valid = false;
            return ok;
        }
        if (resp->which_type == zmk_studio_Response_notification_tag &&
            resp->type.notification.which_subsystem == 0) {
            k_mutex_lock(&pending_notification_mutex, K_FOREVER);
            bool ok = pending_notification_valid &&
                      write_all(stream, pending_notification_wire, pending_notification_len);
            pending_notification_valid = false;
            k_mutex_unlock(&pending_notification_mutex);
            return ok;
        }
    }
    return __real_pb_encode(stream, fields, src_struct);
}

/* ------------------------------------------------------------------ */
/* Notifications                                                       */
/* ------------------------------------------------------------------ */

static int custom_notification_listener(const zmk_event_t *eh) {
    const struct zmk_studio_custom_notification *ev = as_zmk_studio_custom_notification(eh);
    if (!ev) {
        return ZMK_EV_EVENT_BUBBLE;
    }

    /* Capture the payload bytes field from the subsystem encoder. */
    uint8_t *payload_field = notif_scratch[0];
    pb_ostream_t payload_stream = pb_ostream_from_buffer(payload_field, PAYLOAD_CAPTURE_SIZE);
    /* pb_field_t is pb_field_iter_t: pb_encode_tag_for_field derives
     * the wire type from .type, so it must say BYTES or the payload
     * field goes out as varint (tag 0x10) and clients drop it. */
    pb_field_t fake_field = {.tag = 2, .type = PB_LTYPE_BYTES};
    pb_callback_t encode_payload = ev->encode_payload;
    if (!encode_payload.funcs.encode ||
        !encode_payload.funcs.encode(&payload_stream, &fake_field, &encode_payload.arg)) {
        LOG_WRN("Failed to encode custom notification payload");
        return ZMK_EV_EVENT_BUBBLE;
    }

    /* zmk.custom.Notification{custom_notification{subsystem_index, payload}} */
    uint8_t *notif_inner = notif_scratch[1];
    pb_ostream_t inner_stream = pb_ostream_from_buffer(notif_inner, WIRE_CAPTURE_SIZE);
    bool ok = pb_encode_tag(&inner_stream, PB_WT_VARINT, 1) &&
              pb_encode_varint(&inner_stream, ev->subsystem_index) &&
              write_all(&inner_stream, payload_field, payload_stream.bytes_written);
    if (!ok) {
        return ZMK_EV_EVENT_BUBBLE;
    }
    uint8_t *custom_notif = notif_scratch[0];
    pb_ostream_t custom_stream = pb_ostream_from_buffer(custom_notif, WIRE_CAPTURE_SIZE);
    ok = encode_bytes_field(&custom_stream, 1, notif_inner, inner_stream.bytes_written);
    if (!ok) {
        return ZMK_EV_EVENT_BUBBLE;
    }

    /* studio Response{notification{custom(100){...}}} */
    uint8_t *notif = notif_scratch[1];
    pb_ostream_t notif_stream = pb_ostream_from_buffer(notif, WIRE_CAPTURE_SIZE);
    ok = encode_bytes_field(&notif_stream, CUSTOM_FIELD_NUMBER, custom_notif,
                            custom_stream.bytes_written);
    if (!ok) {
        return ZMK_EV_EVENT_BUBBLE;
    }

    k_mutex_lock(&pending_notification_mutex, K_FOREVER);
    pb_ostream_t out = pb_ostream_from_buffer(pending_notification_wire,
                                               sizeof(pending_notification_wire));
    ok = encode_bytes_field(&out, 2, notif, notif_stream.bytes_written);
    if (ok) {
        pending_notification_len = out.bytes_written;
        pending_notification_valid = true;
    }
    k_mutex_unlock(&pending_notification_mutex);
    if (!ok) {
        return ZMK_EV_EVENT_BUBBLE;
    }

    /* Forward through the official notification path with a marker
     * (which_subsystem == 0) that __wrap_pb_encode replaces. */
    zmk_studio_Notification marker = zmk_studio_Notification_init_zero;
    marker.which_subsystem = 0;
    raise_zmk_studio_rpc_notification(
        (struct zmk_studio_rpc_notification){.notification = marker});
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(studio_custom_rpc, custom_notification_listener);
ZMK_SUBSCRIPTION(studio_custom_rpc, zmk_studio_custom_notification);
