/*
 * Copyright (c) 2026 mr258876
 * SPDX-License-Identifier: MIT
 */

#include "runtime_params.h"

#include <string.h>

#include "pico/stdlib.h"

#include "adc_control.h"
#include "prism_defaults.h"
#include "scan_engine.h"
#include "wire_format.h"

#define PRISM_MIN_SYS_CLOCK_KHZ 30000u
#define PRISM_MAX_SYS_CLOCK_KHZ 200000u
#define PRISM_PARAMS_SAVE_DEBOUNCE_MS 1000u

static prism_params_t g_params;
static bool g_params_dirty = false;
static uint64_t g_params_save_deadline_us = 0;

static void normalize_params(prism_params_t *params)
{
    if (params->sys_clock_khz < PRISM_MIN_SYS_CLOCK_KHZ ||
        params->sys_clock_khz > PRISM_MAX_SYS_CLOCK_KHZ)
    {
        params->sys_clock_khz = PRISM_DEFAULT_SYS_CLOCK_KHZ;
    }
}

static uint8_t set_param(const usb_command_t *cmd)
{
#ifdef PRISM_USB_DIAGNOSTICS
    // Never persist the diagnostic clock override, even if the host syncs settings.
    (void)cmd;
    return USB_STATUS_BUSY;
#else
    uint8_t type, len;
    uint8_t data[USB_PARAM_MAX_DATA_LEN];
    if (!prism_param_get_by_hash(&g_params, cmd->key_hash, &type, &len, data))
    {
        return USB_STATUS_PARAM_NOT_FOUND;
    }
    if (cmd->param_type != type)
    {
        return USB_STATUS_PARAM_TYPE_MISMATCH;
    }
    if (cmd->param_len != len)
    {
        return USB_STATUS_PARAM_LEN_INVALID;
    }
    if (memcmp(data, cmd->param_data, len) == 0)
    {
        return USB_STATUS_OK;
    }

    // Keep the old settings intact if the requested clock cannot be applied.
    prism_params_t next = g_params;
    if (!prism_param_set_by_hash(&next, cmd->key_hash, type, len, cmd->param_data))
    {
        return USB_STATUS_PAYLOAD_INVALID;
    }

    normalize_params(&next);
    if (next.sys_clock_khz != g_params.sys_clock_khz &&
        !scan_engine_set_clock_khz(next.sys_clock_khz))
    {
        return USB_STATUS_PAYLOAD_INVALID;
    }

    if (adc_control_is_param(cmd->key_hash))
    {
        if (!adc_control_apply(&next))
        {
            return USB_STATUS_HW_ERROR;
        }
    }
    else
    {
        scan_engine_reconfigure(next.exposure_ticks);
    }
    g_params = next;
    g_params_dirty = true;
    g_params_save_deadline_us = time_us_64() + ((uint64_t)PRISM_PARAMS_SAVE_DEBOUNCE_MS * 1000u);
    return USB_STATUS_OK;
#endif
}

void runtime_params_init(void)
{
    prism_params_set_defaults(&g_params);
    (void)prism_params_load(&g_params);
    normalize_params(&g_params);
#ifdef PRISM_USB_DIAGNOSTICS
    g_params.sys_clock_khz = PRISM_DEFAULT_SYS_CLOCK_KHZ;
#endif
    if (!scan_engine_set_clock_khz(g_params.sys_clock_khz))
    {
        // A saved rate may not have an exact PLL setting after doubling.
        // Recover in RAM without overwriting any flash parameters at boot.
        g_params.sys_clock_khz = PRISM_DEFAULT_SYS_CLOCK_KHZ;
        (void)scan_engine_set_clock_khz(g_params.sys_clock_khz);
    }
    adc_control_init();
}

const prism_params_t *runtime_params_current(void)
{
    return &g_params;
}

void runtime_params_process_command(const usb_command_t *cmd, usb_response_t *rsp)
{
    rsp->key_hash = cmd->key_hash;
    bool adc_param = adc_control_is_param(cmd->key_hash);
    if (adc_param && !adc_control_ready())
    {
        rsp->status = USB_STATUS_HW_ERROR;
        return;
    }
    if (cmd->type == USB_CMD_SET_PARAM_BY_HASH)
    {
        rsp->status = set_param(cmd);
        if (rsp->status != USB_STATUS_OK)
        {
            return;
        }
    }

    if (adc_param)
    {
        uint16_t value;
        if (!adc_control_read(cmd->key_hash, &value))
        {
            rsp->status = USB_STATUS_HW_ERROR;
            return;
        }
        rsp->param_type = USB_PARAM_TYPE_U16;
        rsp->param_len = 2u;
        encode_u16_le(rsp->param_data, value);
    }
    else if (!prism_param_get_by_hash(&g_params, rsp->key_hash, &rsp->param_type,
                                      &rsp->param_len, rsp->param_data))
    {
        rsp->status = USB_STATUS_PARAM_NOT_FOUND;
    }
}

void runtime_params_step(void)
{
    if (!g_params_dirty || scan_engine_is_scanning() || scan_engine_warmup_enabled())
    {
        return;
    }

    uint64_t now = time_us_64();
    if ((int64_t)(now - g_params_save_deadline_us) < 0)
    {
        return;
    }

    if (prism_params_save(&g_params))
    {
        g_params_dirty = false;
        g_params_save_deadline_us = 0;
        return;
    }

    g_params_save_deadline_us = now + ((uint64_t)PRISM_PARAMS_SAVE_DEBOUNCE_MS * 1000u);
}
