/*
 * Copyright (c) 2026 mr258876
 * SPDX-License-Identifier: MIT
 */

#include "runtime_params.h"

#include <string.h>

#include "pico/stdlib.h"

#include "AD9826_SPI/AD9826_SPI.h"
#include "Pinouts.h"
#include "prism_defaults.h"
#include "scan_engine.h"
#include "wire_format.h"

#define PRISM_MIN_SYS_CLOCK_KHZ 30000u
#define PRISM_MAX_SYS_CLOCK_KHZ 200000u
#define PRISM_PARAMS_SAVE_DEBOUNCE_MS 1000u

static prism_params_t g_params;
static bool g_params_dirty = false;
static uint64_t g_params_save_deadline_us = 0;

static AD9826_SPI_Handle g_adc1 = {
    .adcclk_pin = ADC1_ADCCLK_PIN,
    .clk_pin = ADC1_SPI_SCLK_PIN,
    .data_pin = ADC1_SPI_DATA_PIN,
    .load_pin = ADC1_SPI_LOAD_PIN,
};

static AD9826_SPI_Handle g_adc2 = {
    .adcclk_pin = ADC2_ADCCLK_PIN,
    .clk_pin = ADC2_SPI_SCLK_PIN,
    .data_pin = ADC2_SPI_DATA_PIN,
    .load_pin = ADC2_SPI_LOAD_PIN,
};

// Read these parameters directly from the ADC to report the live register values.
typedef struct {
    const char *key;
    AD9826_SPI_Handle *adc;
    uint8_t reg;
    uint32_t hash;
} adc_param_t;

static adc_param_t g_adc_params[] = {
    {"prism.adc1.gain",   &g_adc1, AD9826_REG_GAIN_B,   0},
    {"prism.adc1.offset", &g_adc1, AD9826_REG_OFFSET_B, 0},
    {"prism.adc2.gain",   &g_adc2, AD9826_REG_GAIN_G,   0},
    {"prism.adc2.offset", &g_adc2, AD9826_REG_OFFSET_G, 0},
};

static void normalize_params(prism_params_t *params)
{
    if (params->sys_clock_khz < PRISM_MIN_SYS_CLOCK_KHZ ||
        params->sys_clock_khz > PRISM_MAX_SYS_CLOCK_KHZ)
    {
        params->sys_clock_khz = PRISM_DEFAULT_SYS_CLOCK_KHZ;
    }
}

static void apply_ad9826_params(const prism_params_t *params)
{
    ad9826_spi_init_handle(&g_adc1);
    ad9826_write_data_handle(&g_adc1, AD9826_REG_CONFIG, 0b001011000); // 2 V input, single channel
    ad9826_write_data_handle(&g_adc1, AD9826_REG_MUX, 0b010010000);    // B channel
    ad9826_write_data_handle(&g_adc1, AD9826_REG_GAIN_B, params->adc1_gain & AD9826_REG_DATA_MASK);
    ad9826_write_data_handle(&g_adc1, AD9826_REG_OFFSET_B, params->adc1_offset & AD9826_REG_DATA_MASK);

    ad9826_spi_init_handle(&g_adc2);
    ad9826_write_data_handle(&g_adc2, AD9826_REG_CONFIG, 0b001011000);
    ad9826_write_data_handle(&g_adc2, AD9826_REG_MUX, 0b010100000);    // G channel
    ad9826_write_data_handle(&g_adc2, AD9826_REG_GAIN_G, params->adc2_gain & AD9826_REG_DATA_MASK);
    ad9826_write_data_handle(&g_adc2, AD9826_REG_OFFSET_G, params->adc2_offset & AD9826_REG_DATA_MASK);

    ad9826_spi_deinit_handle(&g_adc1);
    ad9826_spi_deinit_handle(&g_adc2);
}

static bool read_param(usb_response_t *rsp)
{
    for (size_t i = 0; i < sizeof(g_adc_params) / sizeof(g_adc_params[0]); i++)
    {
        const adc_param_t *param = &g_adc_params[i];
        if (param->hash == rsp->key_hash)
        {
            ad9826_spi_init_handle(param->adc);
            uint16_t value = ad9826_read_data_handle(param->adc, param->reg) & AD9826_REG_DATA_MASK;
            ad9826_spi_deinit_handle(param->adc);

            rsp->param_type = USB_PARAM_TYPE_U16;
            rsp->param_len = 2u;
            encode_u16_le(rsp->param_data, value);
            return true;
        }
    }

    return prism_param_get_by_hash(&g_params, rsp->key_hash, &rsp->param_type,
                                   &rsp->param_len, rsp->param_data);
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

    g_params = next;
    apply_ad9826_params(&g_params);
    scan_engine_reconfigure(g_params.exposure_ticks);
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
    apply_ad9826_params(&g_params);

    for (size_t i = 0; i < sizeof(g_adc_params) / sizeof(g_adc_params[0]); i++)
    {
        g_adc_params[i].hash = prism_param_hash_key(g_adc_params[i].key);
    }
}

const prism_params_t *runtime_params_current(void)
{
    return &g_params;
}

void runtime_params_process_command(const usb_command_t *cmd, usb_response_t *rsp)
{
    rsp->key_hash = cmd->key_hash;
    if (cmd->type == USB_CMD_SET_PARAM_BY_HASH)
    {
        rsp->status = set_param(cmd);
        if (rsp->status != USB_STATUS_OK)
        {
            return;
        }
    }

    if (!read_param(rsp))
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
