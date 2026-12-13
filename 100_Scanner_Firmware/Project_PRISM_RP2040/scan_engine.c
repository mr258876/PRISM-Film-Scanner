/*
 * Copyright (c) 2026 mr258876
 * SPDX-License-Identifier: MIT
 */

#include "scan_engine.h"

#include <string.h>

#include "hardware/clocks.h"
#include "hardware/dma.h"
#include "hardware/gpio.h"
#include "hardware/irq.h"
#include "hardware/pio.h"
#include "hardware/sync.h"
#include "pico/stdlib.h"

#include "Pinouts.h"
#include "adc_control.h"
#include "prism.pio.h"

#define PRISM_SH_TICKS_PER_LINE 11UL
#define PRISM_PIXEL_CYCLES_PER_LINE 3800UL
#define PRISM_CDS_CYCLES_PER_LINE 3800UL
#define PRISM_FIFO_CYCLES_PER_LINE 7601UL
#define PRISM_BYTES_PER_LINE (15204UL + 2UL)  // Extra 2 bytes when judging manual flush

#define SCAN_DMA_SM_COUNT 3u
#define SCAN_DMA_BANKS 2u
#define SCAN_DMA_CHUNK_LINES 64u
#define WARMUP_DMA_CHUNK_LINES 64u
#define FIFO_WRITE_SM 2u
#define FIFO_TXSTALL (1u << (PIO_FDEBUG_TXSTALL_LSB + FIFO_WRITE_SM))

// RP2040-E16 requires clk_sys >= 1.1 * clk_usb (48 MHz) for reliable USB events.
#define USB_MIN_SYS_CLOCK_KHZ 52800u

static uint32_t g_pio_divider = 1;
static uint32_t g_sm0_line_word;
static uint32_t g_scan_lines = 1;
static volatile bool g_scan_dma_active = false;
static volatile bool g_scan_draining = false;
static bool g_fifo_full_seen = false;
static volatile uint32_t g_scan_target_lines = 0;
static volatile uint32_t g_scan_completed_lines = 0;

static int g_scan_dma_chan[SCAN_DMA_SM_COUNT] = {-1, -1, -1};
static uint32_t g_scan_dma_irq_mask = 0;
static uint32_t g_scan_dma_active_mask = 0;
static volatile uint8_t g_scan_dma_running_bank = 0;
static volatile uint8_t g_scan_dma_pending_bank = 1;
static volatile uint32_t g_scan_prepared_lines = 0;
static volatile uint32_t g_scan_bank_lines[SCAN_DMA_BANKS] = {0, 0};
static volatile bool g_warmup_active = false;
static uint32_t g_warmup_dma_buf[WARMUP_DMA_CHUNK_LINES];
static uint g_line_sig_offset = 0;
static uint g_cds_line_offset = 0;
static uint g_fifo_line_offset = 0;
static uint g_ifclk_offset = 0;
static uint32_t g_scan_dma_buf_sm0[SCAN_DMA_BANKS][SCAN_DMA_CHUNK_LINES];
static uint32_t g_scan_dma_buf_sm1[SCAN_DMA_BANKS][SCAN_DMA_CHUNK_LINES];
static uint32_t g_scan_dma_buf_sm2[SCAN_DMA_BANKS][SCAN_DMA_CHUNK_LINES];

static inline uint32_t sm0_dma_irq_mask(void)
{
    return (1u << g_scan_dma_chan[0]);
}

bool scan_engine_set_clock_khz(uint32_t timing_khz)
{
    // The host uses the requested rate for exposure and line timing. Keep
    // integer PIO cycles even for the slowest supported rate (30 MHz).
    uint32_t divider = timing_khz < USB_MIN_SYS_CLOCK_KHZ ? 2u : 1u;
    uint32_t sys_khz = timing_khz * divider;
    if (sys_khz < USB_MIN_SYS_CLOCK_KHZ || !set_sys_clock_khz(sys_khz, false))
    {
        return false;
    }
    g_pio_divider = divider;
    return true;
}

static void configure_sensor_sms(void)
{
    line_sig_generate_program_init(pio0, 0, g_line_sig_offset, CCD_CLK_SH_PIN);
    cds_line_generate_program_init(pio0, 1, g_cds_line_offset, ADC2_ADCCLK_PIN);
}

static void timing_gen_configure_sms(void)
{
    PIO pio = pio0;

    // Only the FIFO interface runs on the digital supply. Leave the CCD and
    // ADC pins as inputs until both supplies are stable and SPI setup is done.
    bool powered = adc_control_ready();
    if (powered)
    {
        configure_sensor_sms();
    }
    pio_sm_clear_fifos(pio, 0);
    pio_sm_clear_fifos(pio, 1);

    fifo_line_generate_sync_program_init(pio, FIFO_WRITE_SM, g_fifo_line_offset, FIFO_SLWR_PIN);
    pio_sm_clear_fifos(pio, FIFO_WRITE_SM);

    ifclk_generate_program_init(pio, 3, g_ifclk_offset, FIFO_IFCLK_PIN);

    // pio_sm_init resets CLKDIV. Apply the same divider on every restart
    // before pio_enable_sm_mask_in_sync resets all four divider phases.
    for (uint sm = 0; sm < 4; ++sm)
    {
        pio_sm_set_clkdiv_int_frac8(pio, sm, g_pio_divider, 0);
    }
    pio_enable_sm_mask_in_sync(pio, powered ? 0b1111 : 0b1100);
}

static void timing_gen_init(void)
{
    PIO pio = pio0;

    g_line_sig_offset = pio_add_program(pio, &line_sig_generate_program);
    g_cds_line_offset = pio_add_program(pio, &cds_line_generate_program);
    g_fifo_line_offset = pio_add_program(pio, &fifo_line_generate_sync_program);
    g_ifclk_offset = pio_add_program(pio, &ifclk_generate_program);

    pio_sm_claim(pio, 0);
    pio_sm_claim(pio, 1);
    pio_sm_claim(pio, 2);
    pio_sm_claim(pio, 3);

    timing_gen_configure_sms();
}

static void timing_gen_reinit(void)
{
    PIO pio = pio0;

    pio_set_sm_mask_enabled(pio, 0b1111, false);
    pio_interrupt_clear(pio, 4);
    pio_interrupt_clear(pio, 5);

    timing_gen_configure_sms();
}

static void warmup_dma_fill_buffer(void)
{
    for (uint32_t i = 0; i < WARMUP_DMA_CHUNK_LINES; i++)
    {
        g_warmup_dma_buf[i] = g_sm0_line_word;
    }
}

static inline uint32_t scan_last_flag_for_line(uint32_t line_1_based)
{
    uint32_t rem = (uint32_t)(((uint64_t)g_scan_target_lines * PRISM_BYTES_PER_LINE) % 512u);
    return (line_1_based < g_scan_target_lines) ? 0x00u : (rem ? 0xFFu : 0x00u);
}

static void scan_dma_prepare_bank(uint8_t bank)
{
    uint32_t remaining = g_scan_target_lines - g_scan_prepared_lines;
    uint32_t count = (remaining > SCAN_DMA_CHUNK_LINES) ? SCAN_DMA_CHUNK_LINES : remaining;
    g_scan_bank_lines[bank] = count;

    for (uint32_t i = 0; i < count; i++)
    {
        uint32_t line_1_based = g_scan_prepared_lines + i + 1u;
        uint32_t last_flag = scan_last_flag_for_line(line_1_based);
        g_scan_dma_buf_sm0[bank][i] = g_sm0_line_word;
        g_scan_dma_buf_sm1[bank][i] = PRISM_CDS_CYCLES_PER_LINE;
        g_scan_dma_buf_sm2[bank][i] = last_flag | (PRISM_FIFO_CYCLES_PER_LINE << 16);
    }

    g_scan_prepared_lines += count;
}

static void scan_dma_update_active_mask(void)
{
    g_scan_dma_active_mask = sm0_dma_irq_mask() | (1u << g_scan_dma_chan[1]) | (1u << g_scan_dma_chan[2]);
}

static void scan_dma_start_bank(uint8_t bank)
{
    uint32_t count = g_scan_bank_lines[bank];
    if (count == 0)
    {
        return;
    }

    dma_channel_set_read_addr(g_scan_dma_chan[0], g_scan_dma_buf_sm0[bank], false);
    dma_channel_set_trans_count(g_scan_dma_chan[0], count, false);

    dma_channel_set_read_addr(g_scan_dma_chan[1], g_scan_dma_buf_sm1[bank], false);
    dma_channel_set_trans_count(g_scan_dma_chan[1], count, false);

    dma_channel_set_read_addr(g_scan_dma_chan[2], g_scan_dma_buf_sm2[bank], false);
    dma_channel_set_trans_count(g_scan_dma_chan[2], count, false);

    dma_start_channel_mask(g_scan_dma_active_mask);
}

static bool scan_dma_all_channels_idle(void)
{
    if (dma_channel_is_busy(g_scan_dma_chan[0]))
    {
        return false;
    }

    return !dma_channel_is_busy(g_scan_dma_chan[1]) &&
           !dma_channel_is_busy(g_scan_dma_chan[2]);
}

static void warmup_dma_start_chunk(void)
{
    if (!g_warmup_active)
    {
        return;
    }

    dma_channel_set_read_addr(g_scan_dma_chan[0], g_warmup_dma_buf, false);
    dma_channel_set_trans_count(g_scan_dma_chan[0], WARMUP_DMA_CHUNK_LINES, true);
}

static void dma_clear_runtime_buffers(void)
{
    memset((void *)g_scan_bank_lines, 0, sizeof(g_scan_bank_lines));
    memset(g_scan_dma_buf_sm0, 0, sizeof(g_scan_dma_buf_sm0));
    memset(g_scan_dma_buf_sm1, 0, sizeof(g_scan_dma_buf_sm1));
    memset(g_scan_dma_buf_sm2, 0, sizeof(g_scan_dma_buf_sm2));
    memset(g_warmup_dma_buf, 0, sizeof(g_warmup_dma_buf));
}

static void scan_dma_stop_internal(void)
{
    g_scan_dma_active = false;
    g_scan_draining = false;
    g_warmup_active = false;
    dma_channel_abort(g_scan_dma_chan[0]);
    dma_channel_abort(g_scan_dma_chan[1]);
    dma_channel_abort(g_scan_dma_chan[2]);
    irq_set_enabled(DMA_IRQ_1, false);
    dma_hw->ints1 = g_scan_dma_irq_mask;

    g_scan_target_lines = 0;
    g_scan_completed_lines = 0;
    g_scan_prepared_lines = 0;
    g_scan_dma_active_mask = 0;
    g_scan_dma_running_bank = 0;
    g_scan_dma_pending_bank = 1;
    dma_clear_runtime_buffers();
    timing_gen_reinit();
}

static void scan_dma_irq_handler(void)
{
    uint32_t ints = dma_hw->ints1 & g_scan_dma_irq_mask;
    if (!ints)
    {
        return;
    }

    dma_hw->ints1 = ints;

    if (!g_scan_dma_active)
    {
        if ((ints & sm0_dma_irq_mask()) && g_warmup_active)
        {
            warmup_dma_start_chunk();
        }
        return;
    }

    if (!(ints & g_scan_dma_active_mask) || !scan_dma_all_channels_idle())
    {
        return;
    }

    uint8_t finished_bank = g_scan_dma_running_bank;
    g_scan_completed_lines += g_scan_bank_lines[finished_bank];

    if (g_scan_completed_lines >= g_scan_target_lines)
    {
        // DMA has queued the last word. Wait for SM2 to stall on the next
        // line's OUT after all pending SLWR and PKTEND cycles have run.
        pio0->fdebug = FIFO_TXSTALL;
        g_scan_dma_active = false;
        g_scan_draining = true;
        if (g_warmup_active)
        {
            warmup_dma_start_chunk();
        }
        return;
    }

    uint8_t next_bank = g_scan_dma_pending_bank;
    scan_dma_start_bank(next_bank);
    g_scan_dma_running_bank = next_bank;
    g_scan_dma_pending_bank = finished_bank;

    if (g_scan_prepared_lines < g_scan_target_lines)
    {
        scan_dma_prepare_bank(finished_bank);
    }
    else
    {
        g_scan_bank_lines[finished_bank] = 0;
    }
}

static void scan_dma_init(void)
{
    g_scan_dma_irq_mask = 0;
    g_scan_dma_chan[0] = dma_claim_unused_channel(true);
    g_scan_dma_chan[1] = dma_claim_unused_channel(true);
    g_scan_dma_chan[2] = dma_claim_unused_channel(true);

    for (int sm = (int)SCAN_DMA_SM_COUNT - 1; sm >= 0; sm--)    // Load SM2 and SM1 first
    {
        dma_channel_config cfg = dma_channel_get_default_config(g_scan_dma_chan[sm]);
        channel_config_set_transfer_data_size(&cfg, DMA_SIZE_32);
        channel_config_set_read_increment(&cfg, true);
        channel_config_set_write_increment(&cfg, false);
        channel_config_set_dreq(&cfg, pio_get_dreq(pio0, sm, true));
        dma_channel_configure(g_scan_dma_chan[sm], &cfg, &pio0->txf[sm], NULL, 0, false);
        dma_channel_set_irq1_enabled(g_scan_dma_chan[sm], true);
        g_scan_dma_irq_mask |= (1u << g_scan_dma_chan[sm]);
    }

    irq_set_exclusive_handler(DMA_IRQ_1, scan_dma_irq_handler);
    irq_set_enabled(DMA_IRQ_1, false);
}

static uint32_t sm0_line_word(uint16_t exposure_ticks)
{
    // SM0 consumes 16 exposure bits, 4 SH bits and 12 pixel counter bits.
    return exposure_ticks | (PRISM_SH_TICKS_PER_LINE << 16) | (PRISM_PIXEL_CYCLES_PER_LINE << 20);
}

void scan_engine_init(uint16_t exposure_ticks)
{
    gpio_init(FIFO_FULL_PIN);
    gpio_set_dir(FIFO_FULL_PIN, GPIO_IN);
    gpio_pull_up(FIFO_FULL_PIN);

    g_sm0_line_word = sm0_line_word(exposure_ticks);
    timing_gen_init();
    scan_dma_init();
}

void scan_engine_enable_sensor_clocks(void)
{
    // SM2/3 already run from the digital supply. Starting the sensor must
    // not stop the external IFCLK or toggle the FX2 write strobes.
    configure_sensor_sms();
    for (uint sm = 0; sm < 2; ++sm)
    {
        pio_sm_set_clkdiv_int_frac8(pio0, sm, g_pio_divider, 0);
    }
    pio_enable_sm_mask_in_sync(pio0, 0b1111);
}

void scan_engine_reconfigure(uint16_t exposure_ticks)
{
    g_sm0_line_word = sm0_line_word(exposure_ticks);
    timing_gen_reinit();
    if (g_warmup_active)
    {
        warmup_dma_fill_buffer();
    }
}

bool scan_engine_is_scanning(void)
{
    return g_scan_dma_active || g_scan_draining;
}

scan_fifo_status_t scan_engine_fifo_status(void)
{
    bool full = !gpio_get(FIFO_FULL_PIN);
    if (scan_engine_is_scanning())
    {
        // IO_BANK0 latches falling edges even with the CPU IRQ masked. Leave
        // this pin's IRQ disabled so no callback acknowledges short pulses.
        uint32_t events = io_bank0_hw->intr[FIFO_FULL_PIN / 8u] >> (4u * (FIFO_FULL_PIN % 8u));
        if (full || (events & GPIO_IRQ_EDGE_FALL))
        {
            g_fifo_full_seen = true;
        }
    }
    return (scan_fifo_status_t){.full_now = full, .full_seen = g_fifo_full_seen};
}

bool scan_engine_warmup_enabled(void)
{
    return g_warmup_active;
}

static void clear_idle_scan_buffers(void)
{
    // No DMA writer may be active here. Keep IFCLK running and the idle
    // SLWR/PKTEND levels unchanged. The host resets the FX2 image FIFO.
    dma_clear_runtime_buffers();
    for (uint sm = 0; sm < SCAN_DMA_SM_COUNT; ++sm)
    {
        pio_sm_clear_fifos(pio0, sm);
    }
}

bool scan_engine_prepare_buffer_clear(void)
{
    if (scan_engine_is_scanning() || g_warmup_active)
    {
        return false;
    }
    clear_idle_scan_buffers();
    return true;
}

bool scan_engine_set_lines(uint32_t lines)
{
    if (lines == 0)
    {
        return false;
    }

    g_scan_lines = lines;
    return true;
}

bool scan_engine_start_warmup(void)
{
    if (!adc_control_ready())
    {
        return false;
    }
    uint32_t irq_state = save_and_disable_interrupts();

    if (g_warmup_active)
    {
        restore_interrupts(irq_state);
        return true;
    }

    timing_gen_reinit();
    warmup_dma_fill_buffer();
    dma_hw->ints1 = g_scan_dma_irq_mask;
    g_warmup_active = true;
    irq_set_enabled(DMA_IRQ_1, true);
    warmup_dma_start_chunk();

    restore_interrupts(irq_state);
    return true;
}

bool scan_engine_start(uint32_t *target)
{
    uint32_t irq_state = save_and_disable_interrupts();

    *target = g_scan_lines;
    g_scan_target_lines = g_scan_lines;
    g_scan_completed_lines = 0;
    gpio_acknowledge_irq(FIFO_FULL_PIN, GPIO_IRQ_EDGE_FALL);
    g_fifo_full_seen = !gpio_get(FIFO_FULL_PIN);
    if (g_fifo_full_seen || !adc_control_ready())
    {
        restore_interrupts(irq_state);
        return false;
    }

    if (g_warmup_active)
    {
        dma_channel_abort(g_scan_dma_chan[0]);
    }
    clear_idle_scan_buffers();
    if (g_warmup_active)
    {
        // The IRQ handler resumes warmup after queuing the last scan bank.
        warmup_dma_fill_buffer();
    }

    g_scan_prepared_lines = 0;

    g_scan_dma_running_bank = 0;
    g_scan_dma_pending_bank = 1;

    scan_dma_update_active_mask();
    scan_dma_prepare_bank(g_scan_dma_running_bank);
    scan_dma_prepare_bank(g_scan_dma_pending_bank);

    dma_hw->ints1 = g_scan_dma_irq_mask;
    irq_set_enabled(DMA_IRQ_1, true);

    g_scan_dma_active = true;
    scan_dma_start_bank(g_scan_dma_running_bank);

    restore_interrupts(irq_state);
    return true;
}

void scan_engine_stop(void)
{
    uint32_t irq_state = save_and_disable_interrupts();
    (void)scan_engine_fifo_status();
    scan_dma_stop_internal();
    restore_interrupts(irq_state);
}

void scan_engine_get_progress(uint32_t *target, uint32_t *completed)
{
    *target = g_scan_target_lines;
    *completed = g_scan_completed_lines;
}

bool scan_engine_take_completion(uint32_t *target, uint32_t *completed, bool *fifo_full_seen)
{
    if (!g_scan_draining || !(pio0->fdebug & FIFO_TXSTALL))
    {
        return false;
    }

    uint32_t irq_state = save_and_disable_interrupts();
    *fifo_full_seen = scan_engine_fifo_status().full_seen;
    g_scan_draining = false;
    scan_engine_get_progress(target, completed);
    restore_interrupts(irq_state);
    return true;
}
