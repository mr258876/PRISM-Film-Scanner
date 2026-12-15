/*
 * Copyright (c) 2026 mr258876
 * SPDX-License-Identifier: MIT
 */

#include "adc_control.h"

#include "hardware/gpio.h"
#include "pico/stdlib.h"

#include "AD9826_SPI/AD9826_SPI.h"
#include "Pinouts.h"

// Allow the supplies to settle before clocking either AD9826.
#define ANALOG_SETTLE_US 10000u

static bool g_configured;
static volatile bool g_power_lost;
static uint64_t g_ready_at;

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

static bool power_good(void)
{
    // Also check raw edges while the caller has interrupts masked.
    uint32_t edges = io_bank0_hw->intr[ANALOG_POWER_GOOD_PIN / 8u];
    return gpio_get(ANALOG_POWER_GOOD_PIN) && !g_power_lost &&
           !(edges & (GPIO_IRQ_EDGE_FALL << (4u * (ANALOG_POWER_GOOD_PIN % 8u))));
}

static void on_power_loss(uint gpio, uint32_t events)
{
    if (gpio != ANALOG_POWER_GOOD_PIN || !(events & GPIO_IRQ_EDGE_FALL))
    {
        return;
    }
    // The main loop may be waiting on UART. Disable the output drivers
    // independently of the PIO/DMA engines, then let core 0 handle teardown.
    g_power_lost = true;
    for (uint pin = CCD_CLK_SH_PIN; pin <= ADC1_CDSCLK1_PIN; ++pin)
    {
        gpio_set_oeover(pin, GPIO_OVERRIDE_LOW);
    }
}

static void release_sensor_pins(void)
{
    // GPIO0..18 are the CCD, ADC and exposure sync pins. Leave the FX2
    // interface (including its free-running IFCLK) and UART alone.
    for (uint pin = CCD_CLK_SH_PIN; pin <= ADC1_CDSCLK1_PIN; ++pin)
    {
        gpio_init(pin);
    }
}

void adc_control_init(void)
{
    release_sensor_pins();
    gpio_init(ANALOG_POWER_GOOD_PIN);
    // v1 leaves this input open. On v2, U16 overrides the pull-up until all rails are ready.
    gpio_pull_up(ANALOG_POWER_GOOD_PIN);
    gpio_set_irq_enabled_with_callback(ANALOG_POWER_GOOD_PIN, GPIO_IRQ_EDGE_FALL, true, on_power_loss);
    for (size_t i = 0; i < sizeof(g_adc_params) / sizeof(g_adc_params[0]); ++i)
    {
        g_adc_params[i].hash = prism_param_hash_key(g_adc_params[i].key);
    }
}

bool adc_control_ready(void)
{
    return g_configured && power_good();
}

static bool finish_transfer(AD9826_SPI_Handle *adc)
{
    // Restoring the pin function clears OEOVER. If the supply fell during
    // SPI, release the pins again before the next blocking operation.
    ad9826_spi_deinit_handle(adc);
    if (!power_good())
    {
        release_sensor_pins();
        return false;
    }
    return true;
}

bool adc_control_apply(const prism_params_t *params)
{
    if (!power_good())
    {
        return false;
    }
    ad9826_spi_init_handle(&g_adc1);
    ad9826_write_data_handle(&g_adc1, AD9826_REG_CONFIG, 0b001011000); // 2 V input, single channel
    ad9826_write_data_handle(&g_adc1, AD9826_REG_MUX, 0b010010000);    // B channel
    ad9826_write_data_handle(&g_adc1, AD9826_REG_GAIN_B, params->adc1_gain & AD9826_REG_DATA_MASK);
    ad9826_write_data_handle(&g_adc1, AD9826_REG_OFFSET_B, params->adc1_offset & AD9826_REG_DATA_MASK);

    if (!finish_transfer(&g_adc1))
    {
        return false;
    }
    ad9826_spi_init_handle(&g_adc2);
    ad9826_write_data_handle(&g_adc2, AD9826_REG_CONFIG, 0b001011000);
    ad9826_write_data_handle(&g_adc2, AD9826_REG_MUX, 0b010100000);    // G channel
    ad9826_write_data_handle(&g_adc2, AD9826_REG_GAIN_G, params->adc2_gain & AD9826_REG_DATA_MASK);
    ad9826_write_data_handle(&g_adc2, AD9826_REG_OFFSET_G, params->adc2_offset & AD9826_REG_DATA_MASK);

    return finish_transfer(&g_adc2);
}

bool adc_control_poll(const prism_params_t *params)
{
    if (!power_good())
    {
        bool was_configured = g_configured;
        g_configured = false;
        g_ready_at = 0;
        if (was_configured)
        {
            release_sensor_pins();
        }
        g_power_lost = false;
        return was_configured;
    }
    if (g_configured)
    {
        return false;
    }

    uint64_t now = time_us_64();
    if (!g_ready_at)
    {
        g_ready_at = now + ANALOG_SETTLE_US;
    }
    if (now < g_ready_at)
    {
        return false;
    }

    g_configured = adc_control_apply(params);
    g_ready_at = 0;
    return g_configured;
}

static const adc_param_t *find_param(uint32_t key_hash)
{
    for (size_t i = 0; i < sizeof(g_adc_params) / sizeof(g_adc_params[0]); ++i)
    {
        if (g_adc_params[i].hash == key_hash)
        {
            return &g_adc_params[i];
        }
    }
    return NULL;
}

bool adc_control_is_param(uint32_t key_hash)
{
    return find_param(key_hash) != NULL;
}

bool adc_control_read(uint32_t key_hash, uint16_t *value)
{
    const adc_param_t *param = find_param(key_hash);
    if (!param || !adc_control_ready())
    {
        return false;
    }
    ad9826_spi_init_handle(param->adc);
    *value = ad9826_read_data_handle(param->adc, param->reg) & AD9826_REG_DATA_MASK;
    return finish_transfer(param->adc);
}
