/*
 * Copyright (c) 2026 The Nickey44 TPS43 Project Contributors
 *
 * SPDX-License-Identifier: MIT
 *
 * Diagnostic / direct-boot RPC for the web firmware updater bring-up.
 *
 * Why this exists: writing the updater module's "bootloader_request"
 * custom setting from MyKeebStudio produced no RPC response, no new
 * serial port and no UF2 drive on the right half (XELBO, nRF52833),
 * and the port list afterwards was identical to before. That is
 * consistent with both "the write never reached the firmware" and
 * "the half rebooted straight back into the app because the
 * bootloader ignored the GPREGRET magic", and the two cannot be told
 * apart from the host side alone.
 *
 * This module separates them:
 *
 * - Diagnostic custom settings (namespace "nickey_boot", readable via
 *   the usual custom-settings list): diag_req_count counts how often
 *   the updater's bootloader_request changed event fired since boot,
 *   diag_last_kind / diag_last_value record the last one. If the
 *   count stays 0 after a write attempt, the write path is broken
 *   before the updater module. If it increments, the write arrived
 *   and the reboot / bootloader side is the problem.
 *
 * - A "nickey_boot" custom RPC subsystem that reboots without going
 *   through the custom-settings write path at all. Request payload
 *   is one byte:
 *     0  status only (no reboot)
 *     1  bootmode_set(BOOT_MODE_TYPE_BOOTLOADER) + warm reboot
 *        (the same path as ZMK's &bootloader behavior: retention
 *        mapper writes the Adafruit magic 0x57 to GPREGRET)
 *     2  plain warm reboot (proves the reboot itself is visible)
 *     3  GPREGRET = 0x57 written directly + warm reboot
 *        (what the updater module does, minus the setting write)
 *     4  erase the whole storage partition (keymap, custom settings,
 *        Bluetooth bonds, split pairing -- same as the updater's
 *        wipe request, value 2), then op 1. The wipe checkbox in
 *        MyKeebStudio used to stay on the setting-write path, which
 *        never reached this firmware, so the bootloader never
 *        started; this op keeps wipe on the direct RPC path too.
 *   Response payload is 8 bytes: op, diag_req_count, diag_last_kind,
 *   diag_last_value, uptime seconds (little endian u32). The reboot
 *   is delayed 500 ms so the response gets out first; unlike the
 *   setting write, a missing response here means the RPC itself
 *   never arrived.
 */

#include <string.h>

#include <pb_encode.h>
#include <zephyr/kernel.h>
#if IS_ENABLED(CONFIG_FLASH_MAP)
#include <zephyr/storage/flash_map.h>
#endif
#include <zephyr/logging/log.h>
#include <zephyr/sys/reboot.h>
#include <zephyr/sys/util.h>
#if IS_ENABLED(CONFIG_RETENTION_BOOT_MODE)
#include <zephyr/retention/bootmode.h>
#endif
#if IS_ENABLED(CONFIG_SOC_FAMILY_NORDIC_NRF)
#include <hal/nrf_power.h>
#endif

#include <cormoran/zmk/custom_settings.h>
#include <zmk/event_manager.h>
#include <zmk/studio/custom.h>

LOG_MODULE_REGISTER(nickey_boot, CONFIG_ZMK_LOG_LEVEL);

#define NICKEY_BOOT_SUBSYSTEM_ID "nickey_boot"
#define UPDATER_SUBSYSTEM_ID "simplelab__web_fw_updater"
#define REBOOT_DELAY_MS 500

static int32_t diag_req_count;
static int32_t diag_last_kind = -1;
static int32_t diag_last_value = -1;

ZMK_CUSTOM_SETTING_DEFINE(nickey_boot_diag_req_count, NICKEY_BOOT_SUBSYSTEM_ID, "diag_req_count",
                          ZMK_CUSTOM_SETTING_VALUE_TYPE_INT32, ZMK_CUSTOM_SETTING_VALUE_INT32(0),
                          ZMK_CUSTOM_SETTING_CONFIDENTIALITY_RPC_PUBLIC,
                          ZMK_CUSTOM_SETTING_PERMISSION_UNSECURE,
                          ZMK_CUSTOM_SETTING_PERMISSION_SECURE,
                          ZMK_CUSTOM_SETTING_RANGE_INT32(0, INT32_MAX));
ZMK_CUSTOM_SETTING_DEFINE(nickey_boot_diag_last_kind, NICKEY_BOOT_SUBSYSTEM_ID, "diag_last_kind",
                          ZMK_CUSTOM_SETTING_VALUE_TYPE_INT32, ZMK_CUSTOM_SETTING_VALUE_INT32(-1),
                          ZMK_CUSTOM_SETTING_CONFIDENTIALITY_RPC_PUBLIC,
                          ZMK_CUSTOM_SETTING_PERMISSION_UNSECURE,
                          ZMK_CUSTOM_SETTING_PERMISSION_SECURE,
                          ZMK_CUSTOM_SETTING_RANGE_INT32(-1, INT32_MAX));
ZMK_CUSTOM_SETTING_DEFINE(nickey_boot_diag_last_value, NICKEY_BOOT_SUBSYSTEM_ID, "diag_last_value",
                          ZMK_CUSTOM_SETTING_VALUE_TYPE_INT32, ZMK_CUSTOM_SETTING_VALUE_INT32(-1),
                          ZMK_CUSTOM_SETTING_CONFIDENTIALITY_RPC_PUBLIC,
                          ZMK_CUSTOM_SETTING_PERMISSION_UNSECURE,
                          ZMK_CUSTOM_SETTING_PERMISSION_SECURE,
                          ZMK_CUSTOM_SETTING_RANGE_INT32(-1, INT32_MAX));

static void publish_diag(void) {
    zmk_custom_setting_write(&nickey_boot_diag_req_count,
                             &ZMK_CUSTOM_SETTING_VALUE_INT32(diag_req_count),
                             ZMK_CUSTOM_SETTING_WRITE_MODE_MEMORY);
    zmk_custom_setting_write(&nickey_boot_diag_last_kind,
                             &ZMK_CUSTOM_SETTING_VALUE_INT32(diag_last_kind),
                             ZMK_CUSTOM_SETTING_WRITE_MODE_MEMORY);
    zmk_custom_setting_write(&nickey_boot_diag_last_value,
                             &ZMK_CUSTOM_SETTING_VALUE_INT32(diag_last_value),
                             ZMK_CUSTOM_SETTING_WRITE_MODE_MEMORY);
}

static int nickey_boot_listener(const zmk_event_t *eh) {
    const struct zmk_custom_setting_changed *changed = as_zmk_custom_setting_changed(eh);
    if (!changed || !changed->setting || !changed->setting->custom_subsystem_id ||
        !changed->setting->key) {
        return ZMK_EV_EVENT_BUBBLE;
    }
    if (strcmp(changed->setting->custom_subsystem_id, UPDATER_SUBSYSTEM_ID) != 0 ||
        strcmp(changed->setting->key, "bootloader_request") != 0) {
        return ZMK_EV_EVENT_BUBBLE;
    }
    int32_t value = -1;
    zmk_custom_setting_get_int32(changed->setting, &value);
    diag_req_count++;
    diag_last_kind = (int32_t)changed->kind;
    diag_last_value = value;
    LOG_INF("bootloader_request changed: count=%d kind=%d value=%d", diag_req_count,
            diag_last_kind, diag_last_value);
    publish_diag();
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(nickey_boot, nickey_boot_listener);
ZMK_SUBSCRIPTION(nickey_boot, zmk_custom_setting_changed);

/* ------------------------------------------------------------------ */
/* Direct boot RPC                                                     */
/* ------------------------------------------------------------------ */

enum nickey_boot_op {
    OP_STATUS = 0,
    OP_BOOTMODE_REBOOT = 1,
    OP_PLAIN_REBOOT = 2,
    OP_GPREGRET_REBOOT = 3,
    OP_WIPE_BOOTMODE_REBOOT = 4,
};

static uint8_t pending_op;

/* Same as the updater module's wipe: erase the whole storage
 * partition. Nothing may be saved after this, so the reboot follows
 * at once in the same work item. */
static void wipe_settings(void) {
#if IS_ENABLED(CONFIG_FLASH_MAP) && FIXED_PARTITION_EXISTS(storage_partition)
    const struct flash_area *fa;
    int err = flash_area_open(FIXED_PARTITION_ID(storage_partition), &fa);
    if (err) {
        LOG_ERR("Cannot open the settings storage (%d)", err);
        return;
    }
    err = flash_area_erase(fa, 0, fa->fa_size);
    flash_area_close(fa);
    if (err) {
        LOG_ERR("Cannot erase the settings storage (%d)", err);
    } else {
        LOG_INF("Erased the settings storage");
    }
#else
    LOG_ERR("No storage_partition to erase");
#endif
}

static void reboot_work_handler(struct k_work *work) {
    ARG_UNUSED(work);
    LOG_INF("nickey_boot reboot op=%u", pending_op);
    if (pending_op == OP_WIPE_BOOTMODE_REBOOT) {
        wipe_settings();
        pending_op = OP_BOOTMODE_REBOOT;
    }
    switch (pending_op) {
    case OP_BOOTMODE_REBOOT:
#if IS_ENABLED(CONFIG_RETENTION_BOOT_MODE)
        int ret = bootmode_set(BOOT_MODE_TYPE_BOOTLOADER);
        LOG_INF("bootmode_set(BOOTLOADER) ret=%d", ret);
#else
        LOG_WRN("RETENTION_BOOT_MODE off: plain reboot");
#endif
        break;
    case OP_GPREGRET_REBOOT:
#if IS_ENABLED(CONFIG_SOC_FAMILY_NORDIC_NRF)
        nrf_power_gpregret_set(NRF_POWER, 0, 0x57);
#endif
        break;
    default:
        break;
    }
    sys_reboot(SYS_REBOOT_WARM);
}

static K_WORK_DELAYABLE_DEFINE(reboot_work, reboot_work_handler);

static uint8_t rpc_response[8];

static bool encode_rpc_response(pb_ostream_t *stream, const pb_field_t *field, void *const *arg) {
    ARG_UNUSED(arg);
    return pb_encode_tag_for_field(stream, field) &&
           pb_encode_string(stream, rpc_response, sizeof(rpc_response));
}

static bool nickey_boot_rpc_handle_request(const zmk_custom_CallRequest *request,
                                           pb_callback_t *encode_response) {
    uint8_t op = request->payload.size > 0 ? request->payload.bytes[0] : OP_STATUS;
    if (op > OP_WIPE_BOOTMODE_REBOOT) {
        op = OP_STATUS;
    }
    uint32_t uptime_s = (uint32_t)(k_uptime_get() / 1000);
    rpc_response[0] = op;
    rpc_response[1] = (uint8_t)MIN(diag_req_count, 255);
    rpc_response[2] = (uint8_t)diag_last_kind;
    rpc_response[3] = (uint8_t)diag_last_value;
    rpc_response[4] = (uint8_t)(uptime_s & 0xff);
    rpc_response[5] = (uint8_t)((uptime_s >> 8) & 0xff);
    rpc_response[6] = (uint8_t)((uptime_s >> 16) & 0xff);
    rpc_response[7] = (uint8_t)((uptime_s >> 24) & 0xff);
    encode_response->funcs.encode = encode_rpc_response;
    encode_response->arg = NULL;

    LOG_INF("nickey_boot RPC op=%u count=%d uptime=%us", op, diag_req_count, uptime_s);
    if (op != OP_STATUS) {
        pending_op = op;
        k_work_reschedule(&reboot_work, K_MSEC(REBOOT_DELAY_MS));
    }
    return true;
}

static struct zmk_rpc_custom_subsystem_meta nickey_boot_subsystem_meta = {
    .security = ZMK_STUDIO_RPC_HANDLER_UNSECURED,
};

ZMK_RPC_CUSTOM_SUBSYSTEM(nickey_boot, &nickey_boot_subsystem_meta,
                         nickey_boot_rpc_handle_request);
