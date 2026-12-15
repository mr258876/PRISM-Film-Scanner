// SPDX-License-Identifier: MIT
// Host doubles for SDK interfaces used by the RP2040 firmware.
#pragma once
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PICO_OK 0
#define PICO_FLASH_SIZE_BYTES 8192
#define FLASH_SECTOR_SIZE 4096
#define FLASH_PAGE_SIZE 256
extern uint8_t storage[PICO_FLASH_SIZE_BYTES];
#define XIP_BASE ((uintptr_t)storage)
static inline void flash_range_erase(uint32_t off, uint32_t n) { memset(storage + off, 0xff, n); }
static inline void flash_range_program(uint32_t off, const uint8_t *ptr, uint32_t n)
{
    memcpy(storage + off, ptr, n);
}
static inline int flash_safe_execute(void (*fn)(void *), void *data, uint32_t timeout)
{
    fn(data);
    return 0;
}
#define flash_safe_execute_core_init() ((void)0)
extern bool core1;
#define multicore_launch_core1(f) (core1 = true)
uint64_t time_us_64(void);
void sleep_us(uint64_t us);
bool set_sys_clock_khz(uint khz, bool required);
static inline uint32_t save_and_disable_interrupts(void) { return 42u; }
static inline void restore_interrupts(uint32_t prev) { assert(prev == 42u); }

typedef int gpio_function_t;
enum
{
    GPIO_FUNC_NULL,
    GPIO_FUNC_SIO,
    GPIO_FUNC_PIO0,
    GPIO_FUNC_PWM
};
enum
{
    GPIO_IN,
    GPIO_OUT
};
enum
{
    GPIO_IRQ_EDGE_FALL = 4,
    GPIO_IRQ_EDGE_RISE = 8
};
typedef struct
{
    volatile uint32_t intr[4];
} io_hw;
extern io_hw mock_io;
#define io_bank0_hw (&mock_io)
void gpio_init(uint pin);
void gpio_set_dir(uint pin, bool out);
void gpio_pull_up(uint pin);
void gpio_pull_down(uint pin);
void gpio_acknowledge_irq(uint pin, uint32_t mask);
typedef void (*gpio_irq_callback_t)(uint, uint32_t);
void gpio_set_irq_enabled_with_callback(uint pin, uint32_t mask, bool enabled, gpio_irq_callback_t callback);
enum { GPIO_OVERRIDE_LOW = 2 };
void gpio_set_oeover(uint pin, uint value);
bool gpio_get(uint pin);
void gpio_put(uint pin, bool high);
void gpio_set_function(uint pin, gpio_function_t fn);
gpio_function_t gpio_get_function(uint pin);
#define pwm_gpio_to_slice_num(pin) (((pin) / 2) % 8)
#define pwm_set_wrap(pwm, top) assert((top) == 3)
#define pwm_set_chan_level(pwm, chan, level) assert((chan) == 0 && (level) == 2)
#define pwm_set_clkdiv(pwm, div) assert((div) == 5)
void pwm_set_enabled(uint pwm, bool on);

struct pio_program
{
    const uint16_t *instructions;
    int length, origin, pio_version;
};
typedef struct
{
    uint32_t txf[4];
    volatile uint32_t fdebug;
} pio_hw;
typedef pio_hw *PIO;
typedef uint32_t pio_sm_config;
extern pio_hw mock_pio;
#define pio0 (&mock_pio)
#define PIO_FDEBUG_TXSTALL_LSB 24u
#define pio_get_default_sm_config() 0
#define sm_config_set_wrap(c, start, end) assert((start) <= (end))
#define sm_config_set_sideset(...) ((void)0)
#define sm_config_set_set_pins(...) ((void)0)
#define sm_config_set_sideset_pins(...) ((void)0)
#define sm_config_set_fifo_join(...) ((void)0)
#define sm_config_set_out_shift(...) ((void)0)
#define pio_gpio_init(pio, pin) gpio_set_function(pin, GPIO_FUNC_PIO0)
#define pio_sm_set_consecutive_pindirs(...) ((void)0)
void pio_sm_init(PIO pio, uint sm, uint offset, const pio_sm_config *cfg);
#define pio_sm_claim(pio, sm) assert((sm) < 4)
#define pio_interrupt_clear(pio, n) assert((n) == 4 || (n) == 5)
void pio_sm_set_clkdiv_int_frac8(PIO pio, uint sm, uint div, uint frac);
uint pio_add_program(PIO pio, const struct pio_program *prog);
void pio_sm_clear_fifos(PIO pio, uint sm);
void pio_set_sm_mask_enabled(PIO pio, uint mask, bool enabled);
void pio_enable_sm_mask_in_sync(PIO pio, uint mask);

typedef struct
{
    uint32_t ints1;
} dma_fake;
extern dma_fake fake_dma_hw;
#define dma_hw (&fake_dma_hw)
typedef int dma_channel_config;
#define DMA_IRQ_1 1
#define channel_config_set_transfer_data_size(...) ((void)0)
#define channel_config_set_read_increment(...) ((void)0)
#define channel_config_set_write_increment(...) ((void)0)
#define channel_config_set_dreq(...) ((void)0)
#define dma_channel_get_default_config(ch) 0
#define dma_channel_configure(ch, cfg, addr, ...) assert((ch) < 8 && *(cfg) == 0)
#define dma_channel_set_irq1_enabled(ch, on) assert(on)
int dma_claim_unused_channel(bool req);
void dma_channel_set_read_addr(int ch, const void *data, bool start);
void dma_channel_set_trans_count(int ch, uint count, bool start);
void dma_start_channel_mask(uint32_t mask);
void dma_channel_abort(int ch);
bool dma_channel_is_busy(int ch);
void irq_set_exclusive_handler(uint irq, void (*handler)(void));
void irq_set_enabled(uint irq, bool on);
