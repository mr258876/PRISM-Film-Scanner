// SPDX-License-Identifier: MIT
// Real firmware, fake SDK and USB command transport. No RP2040 required.
// Include the command dispatcher and scan engine here for direct assertions on
// responses, timing buffers and DMA state. PIO instructions are not emulated.
#include <setjmp.h>
#include "sdk.h"

#define main firmware_main
#include "Project_PRISM_RP2040.c"
#undef main
#include "scan_engine.c"

#define POWER 27u
#define FULL 22u
#define TXSTALL2 (1u << 26)
#define CH0 (1u << 2)
#define SCAN (CH0 | (1u << 4) | (1u << 6))

uint8_t storage[PICO_FLASH_SIZE_BYTES];
bool core1;
io_hw mock_io;
pio_hw mock_pio;
dma_fake fake_dma_hw;

static uint64_t now, power_since;
static uint32_t khz, pins, outputs, pwm_active;
static gpio_function_t funcs[30];
static uint32_t driven, pullups;
static uint16_t regs[2][8], frame;
static uint nbits, transfers, writes, reads, inits;
static bool fail_between_chips;
static gpio_irq_callback_t power_irq;
static uint32_t disabled_outputs;

uint64_t time_us_64(void) { return now; }
void sleep_us(uint64_t us) { now += us; }
bool set_sys_clock_khz(uint freq, bool required)
{
    assert(freq >= 52800u);
    khz = freq;
    return true;
}

static bool stable(void) { return (pins & (1u << POWER)) && now - power_since >= 10000; }

static void drive(uint pin, bool high)
{
    uint mask = 1u << pin;
    driven |= mask;
    bool falling = (pins & mask) && !high;
    if (falling) mock_io.intr[pin / 8] |= GPIO_IRQ_EDGE_FALL << (4u * (pin % 8u));
    if (high && !(pins & mask) && pin == POWER) power_since = now;
    pins = high ? pins | mask : pins & ~mask;
    if (falling && pin == POWER && power_irq)
    {
        gpio_acknowledge_irq(pin, GPIO_IRQ_EDGE_FALL);
        power_irq(pin, GPIO_IRQ_EDGE_FALL);
        assert(disabled_outputs == (1u << 19) - 1u);
    }
}

void gpio_set_irq_enabled_with_callback(uint pin, uint32_t mask, bool enabled, gpio_irq_callback_t callback)
{
    assert(pin == POWER && mask == GPIO_IRQ_EDGE_FALL && enabled);
    gpio_acknowledge_irq(pin, mask);
    power_irq = callback;
}

void gpio_set_oeover(uint pin, uint value)
{
    assert(pin <= 18 && value == GPIO_OVERRIDE_LOW);
    disabled_outputs |= 1u << pin;
}

void gpio_acknowledge_irq(uint pin, uint32_t events)
{
    assert(pin == POWER || pin == FULL);
    mock_io.intr[pin / 8] &= ~(events << (4u * (pin % 8u)));
}

void gpio_set_function(uint pin, gpio_function_t fn)
{
    assert(pin < 30);
    if (pin <= 18 && (fn == GPIO_FUNC_PWM || fn == GPIO_FUNC_PIO0)) assert(stable());
    disabled_outputs &= ~(1u << pin);
    funcs[pin] = fn;
}
gpio_function_t gpio_get_function(uint pin) { return funcs[pin]; }
void gpio_init(uint pin)
{
    gpio_set_function(pin, GPIO_FUNC_SIO);
    outputs &= ~(1u << pin);
    if (pin != POWER && pin != FULL) pins &= ~(1u << pin);
}
void gpio_set_dir(uint pin, bool out)
{
    if (out) assert(stable() && pin != POWER && pin != FULL);
    outputs = out ? outputs | (1u << pin) : outputs & ~(1u << pin);
}
void gpio_pull_up(uint pin)
{
    assert(pin == POWER || pin == FULL);
    uint mask = 1u << pin;
    pullups |= mask;
    // Only an undriven input (v1 H2 pin 5) follows the weak bias.
    if (!(driven & mask)) pins |= mask;
}
void gpio_pull_down(uint pin)
{
    uint mask = 1u << pin;
    pullups &= ~mask;
    if (!(driven & mask)) pins &= ~mask;
}
void pwm_set_enabled(uint slice, bool on)
{
    if (on) assert(stable());
    pwm_active = on ? pwm_active | (1u << slice) : pwm_active & ~(1u << slice);
}

// Decode the real AD9826 driver, including the three dummy clocks.
void gpio_put(uint pin, bool high)
{
    if (pin < 6 || pin > 11) return;
    assert(stable());
    unsigned chip = pin < 9;
    unsigned data = chip ? 6 : 9;
    uint old = pins;
    drive(pin, high);
    if (pin == data + 2 && !high)
    {
        frame = 0;
        nbits = 0;
    }
    else if (pin == data + 1 && high && !(old & (1u << pin)))
    {
        assert(!(pins & (1u << (data + 2))));
        assert(pwm_active & (1u << pwm_gpio_to_slice_num(chip ? 12 : 16)));
        assert(++nbits <= 16);
        frame = (frame << 1) | ((pins >> data) & 1u);
    }
    else if (pin == data + 2 && high && nbits)
    {
        assert(nbits == 16);
        unsigned reg = (frame >> 12) & 7u;
        transfers++;
        if (frame & 0x8000)
        {
            reads++;
        }
        else
        {
            assert((frame & 0x0e00u) == 0u);
            regs[chip][reg] = frame & 0x1ffu;
            writes++;
            if (reg == 0 && chip == 0) inits++;
            if (fail_between_chips && chip == 0 && reg == 7)
            {
                fail_between_chips = false;
                drive(POWER, false);
            }
        }
        nbits = 0;
    }
}

bool gpio_get(uint pin)
{
    if (pin == 6 || pin == 9)
    {
        assert(stable() && !(outputs & (1u << pin)));
        assert(nbits >= 8 && nbits <= 16);
        uint prefix = frame >> (nbits - 4);
        assert(prefix & 8u);
        return (regs[pin == 6][prefix & 7u] >> (16 - nbits)) & 1u;
    }
    assert(pin == POWER || pin == FULL);
    assert(!(outputs & (1u << pin)));
    return (pins >> pin) & 1u;
}

static unsigned enabled_sms, divider[4], touched_ifclk, clear_mask;
static unsigned busy, counts[8], starts;
static const uint32_t *ptrs[8];
static void (*dma_handler)(void);
static bool irq_enabled;

uint pio_add_program(PIO pio, const struct pio_program *p)
{
    static uint offset;
    uint here = offset;
    offset += p->length;
    assert(offset <= 32);
    return here;
}
void pio_sm_init(PIO pio, uint sm, uint offset, const pio_sm_config *cfg)
{
    assert(sm < 4 && offset < 32);
    divider[sm] = 1;
    enabled_sms &= ~(1u << sm);
    if (sm == 3) touched_ifclk++;
}
void pio_sm_set_clkdiv_int_frac8(PIO pio, uint sm, uint div, uint frac)
{
    assert(sm < 4 && (div == 1 || div == 2) && !frac);
    divider[sm] = div;
}
void pio_sm_clear_fifos(PIO pio, uint sm)
{
    assert(sm < 4);
    clear_mask |= 1u << sm;
    if (sm == 3) touched_ifclk++;
}
void pio_set_sm_mask_enabled(PIO pio, uint mask, bool enabled)
{
    if (mask & 8u) touched_ifclk++;
    enabled_sms = enabled ? enabled_sms | mask : enabled_sms & ~mask;
}
void pio_enable_sm_mask_in_sync(PIO pio, uint mask)
{
    if (mask & 3u) assert(stable());
    pio_set_sm_mask_enabled(pio, mask, true);
}

int dma_claim_unused_channel(bool req)
{
    static int idx;
    return (++idx) * 2;
}
void dma_channel_set_read_addr(int ch, const void *data, bool start)
{
    assert(!start);
    ptrs[ch] = data;
}
void dma_channel_set_trans_count(int ch, uint count, bool start)
{
    counts[ch] = count;
    if (start) dma_start_channel_mask(1u << ch);
}
void dma_start_channel_mask(uint32_t mask)
{
    assert(stable() && !(mask & busy));
    assert(enabled_sms == 15 && (mask == SCAN || mask == CH0));
    if (mask == SCAN && !g_scan_completed_lines)
    {
        assert((clear_mask & 7) == 7);
        assert(!touched_ifclk);
        starts++;
    }
    busy |= mask;
    for (int ch = 0; ch < 8; ch++)
    {
        if (!(mask & (1u << ch))) continue;
        assert(counts[ch] && counts[ch] <= 64);
        for (uint i = 0; i < counts[ch]; i++)
        {
            if (ch == 2) assert(ptrs[ch][i] == g_sm0_line_word);
            if (ch == 4) assert(ptrs[ch][i] == 3800);
            if (ch == 6) assert((ptrs[ch][i] >> 16) == 7601);
        }
    }
}
void dma_channel_abort(int ch) { busy &= ~(1u << ch); }
bool dma_channel_is_busy(int ch) { return busy & (1u << ch); }
void irq_set_exclusive_handler(uint irq, void (*handler)(void))
{
    assert(irq == DMA_IRQ_1);
    dma_handler = handler;
}
void irq_set_enabled(uint irq, bool on)
{
    assert(irq == DMA_IRQ_1);
    irq_enabled = on;
}
static void complete_bank(void)
{
    assert(irq_enabled && dma_handler && busy);
    dma_hw->ints1 = busy;
    busy = 0;
    pio0->fdebug = 0x01000080u | TXSTALL2;
    dma_handler();
    if (g_scan_draining)
    {
        assert(pio0->fdebug == TXSTALL2);
        pio0->fdebug = 0x01000080u;
    }
}

static jmp_buf booted;
static usb_response_t rsp;
static unsigned replies;
void usb_task_init(void) {}
// Let main perform all startup work and the first power check. After that,
// advance core 0 deterministically using poll() and request().
bool usb_task_try_recv(usb_command_t *cmd) { longjmp(booted, 1); }
void usb_task_send_blocking(const usb_response_t *r)
{
    rsp = *r;
    replies++;
}
void pericontrol_link_init(void) {}
void pericontrol_event_step(void) {}
void pericontrol_process_command(const usb_command_t *cmd, usb_response_t *r) { assert(0); }

static void poll(uint64_t dt)
{
    now += dt;
    service_analog_power();
    send_scan_completion();
    runtime_params_step();
}

static void request(usb_command_t cmd, uint8_t status)
{
    unsigned n = replies;
    if (cmd.type == 0x30 || cmd.type == 0x35)
    {
        clear_mask = 0;
        touched_ifclk = 0;
    }
    process_usb_command(&cmd);
    if (replies != n + 1 || rsp.status != status || rsp.opcode != cmd.type)
    {
        fprintf(stderr, "op %02x expected %02x, got %02x at %lu us\n", cmd.type, status, rsp.status, now);
        abort();
    }
}

#define CMD(op, status) request((usb_command_t){.type = (op)}, status)
#define LINES(n) request((usb_command_t){.type = 0x31, .scan_lines = (n)}, 0)
static void param(const char *key, int value, uint8_t status)
{
    usb_command_t cmd = {.type = value < 0 ? 0x20 : 0x21, .key_hash = prism_param_hash_key(key)};
    assert(prism_param_meta_by_hash(cmd.key_hash, &cmd.param_type, &cmd.param_len));
    for (unsigned i = 0; i < cmd.param_len; i++)
        cmd.param_data[i] = (uint32_t)value >> (8 * i);
    request(cmd, status);
    if (status == 0 && value >= 0)
        assert(rsp.param_len == cmd.param_len && !memcmp(rsp.param_data, cmd.param_data, rsp.param_len));
}

static void off(void)
{
    assert(!scan_engine_is_scanning() && !scan_engine_warmup_enabled() && !busy);
    assert(enabled_sms == 12 && !pwm_active);
    for (uint pin = 0; pin <= 18; pin++)
    {
        assert(funcs[pin] == GPIO_FUNC_NULL || funcs[pin] == GPIO_FUNC_SIO);
        assert(!(outputs & (1u << pin)));
    }
}

static void check_config(uint gain)
{
    assert(enabled_sms == 15 && !pwm_active && !disabled_outputs);
    assert(regs[0][0] == 0x058 && regs[1][0] == 0x058);
    assert(regs[0][1] == 0x090 && regs[1][1] == 0x0a0);
    assert(regs[0][4] == gain && regs[0][7] == 278);
    assert(regs[1][3] == 11 && regs[1][6] == 37);
    for (unsigned sm = 0; sm < 4; sm++)
        assert(divider[sm] == (khz == 60000 ? 2 : 1));
    for (unsigned pin = 12; pin <= 18; pin++)
        assert(funcs[pin] == GPIO_FUNC_PIO0);
}

static void restore_power(uint gain)
{
    memset(regs, 0, sizeof(regs));
    unsigned old = inits;
    drive(POWER, true);
    poll(0);
    poll(9999);
    assert(old == inits);
    off();
    CMD(0x30, 0xee);
    poll(1);
    assert(old + 1 == inits);
    check_config(gain);
    poll(25000);
    assert(old + 1 == inits);
}

static void idle_commands(void)
{
    unsigned n = transfers;
    CMD(0x30, 0xee);
    CMD(0x33, 0xee);
    LINES(65);
    CMD(0x34, 0);
    CMD(0x35, 0);
    CMD(0x32, 0);
    param("prism.exposure_ticks", 42, 0);
    param("prism.sys_clock_khz", 30000, 0);
    assert(khz == 60000);
    param("prism.sys_clock_khz", -1, 0);
    param("prism.adc1.gain", -1, 0xee);
    param("prism.adc2.offset", -1, 0xee);
    param("prism.adc1.gain", 7, 0xee);
    assert(transfers == n && runtime_params_current()->adc1_gain == 5);
    off();
}

typedef enum { V1_OPEN, V2_LOW, V2_HIGH } boot_mode_t;

static void verify_boot(boot_mode_t mode)
{
    drive(FULL, true);
    if (mode != V1_OPEN) drive(POWER, mode == V2_HIGH);
    memset(storage, 0xff, sizeof(storage));
    prism_params_t params = {.adc1_gain = 5,
                             .adc1_offset = 278,
                             .adc2_gain = 11,
                             .adc2_offset = 37,
                             .exposure_ticks = 81,
                             .sys_clock_khz = 125000};
    assert(prism_params_save(&params));
    if (!setjmp(booted)) firmware_main();
    assert(core1 && !transfers && now == 0);
    assert(pullups == ((1u << POWER) | (1u << FULL)));
    assert(gpio_get(POWER) == (mode != V2_LOW));
    off();
    if (mode != V2_LOW)
    {
        poll(9999);
        off();
        CMD(0x30, 0xee);
        assert(!transfers);
        poll(1);
        check_config(5);
        assert(inits == 1);
        if (mode == V1_OPEN)
        {
            puts("PASS v1 open GPIO27, both ADCs configured after 10 ms");
            return;
        }
        drive(POWER, false);
        poll(1);
    }
    poll(20000);
    idle_commands();

    // A brief low between polls invalidates the entire dwell period.
    drive(POWER, true);
    poll(0);
    poll(9900);
    drive(POWER, false);
    drive(POWER, true);
    poll(100);
    off();
    drive(POWER, false);
    poll(1);
    // Loss after the first configuration batch must leave both ADCs offline.
    unsigned old_writes = writes;
    fail_between_chips = true;
    drive(POWER, true);
    poll(0);
    poll(10000);
    assert(!fail_between_chips && writes == old_writes + 4);
    off();
    CMD(0x30, 0xee);
    poll(1);
    restore_power(5);
    param("prism.adc2.gain", -1, 0);
    assert(rsp.param_data[0] == 11 && rsp.param_data[1] == 0);
    param("prism.adc1.gain", 31, 0);
    check_config(31);
    printf("PASS v2 startup %s, delayed ADC, transient, parameters\n", mode == V2_HIGH ? "powered" : "unpowered");
}

static void verify_clear(void)
{
    LINES(65);
    drive(FULL, false);
    CMD(0x30, 0xee);
    assert(!busy);
    CMD(0x34, 0);
    assert(rsp.debug_payload[0] && rsp.debug_payload[1]);
    drive(FULL, true);
    CMD(0x35, 0);
    assert(clear_mask == 7 && !touched_ifclk);

    for (int warm = 0; warm <= 1; warm++)
    {
        if (warm)
        {
            CMD(0x33, 0);
            assert(busy == CH0);
            CMD(0x35, 0xe6);
            assert(!clear_mask && !touched_ifclk);
        }
        for (int pass = 0; pass < 2; pass++)
        {
            unsigned n = starts;
            CMD(0x30, 0);
            assert(starts == n + 1 && busy == SCAN && rsp.target_scan_lines == 65 &&
                   !rsp.completed_scan_lines);
            assert((clear_mask & 7u) == 7u && !touched_ifclk);
            assert(g_scan_dma_buf_sm2[1][0] == (7601u << 16 | 255u));
            assert(g_scan_dma_buf_sm2[1][1] == 0);
            CMD(0x34, 0);
            assert(!rsp.debug_payload[0] && !rsp.debug_payload[1]);
            CMD(0x35, 0xe6);
            assert(!clear_mask && !touched_ifclk && busy == SCAN);
            complete_bank();
            assert(busy == SCAN && g_scan_completed_lines == 64);
            complete_bank();
            CMD(0x35, 0xe6);
            assert(scan_engine_is_scanning() && busy == (warm ? CH0 : 0));
            if (!pass)
            {
                drive(FULL, false);
                drive(FULL, true);
            }
            unsigned r = replies;
            poll(100);
            assert(replies == r);
            pio0->fdebug |= TXSTALL2;
            poll(100);
            assert(replies == r + 1 && rsp.opcode == 0x30 && rsp.status == (pass ? 0 : 0xee));
            assert(rsp.target_scan_lines == 65 && rsp.completed_scan_lines == 65);
            assert(!scan_engine_is_scanning() && scan_engine_warmup_enabled() == !!warm);
            // Poison an unused word so a stale DMA bank fails the next START.
            g_scan_dma_buf_sm2[1][1] = 0xdeadbeefu;
        }
        CMD(0x32, 0);
        CMD(0x35, 0);
        assert(!busy && !g_scan_dma_buf_sm2[1][1] && !touched_ifclk);
    }
    puts("PASS busy, automatic clears, repeated warm and cold scans, TXSTALL and FULL");
}

static void verify_power_loss(void)
{
    // Drop power during warmup, the first or second DMA bank, then while
    // waiting for the final TXSTALL with background warmup already resumed.
    for (int stage = 0; stage <= 3; stage++)
    {
        if (stage == 0 || stage == 3) CMD(0x33, 0);
        if (stage) CMD(0x30, 0);
        if (stage >= 2) complete_bank();
        if (stage == 3) complete_bank();
        unsigned r = replies;
        drive(POWER, false);
        poll(1);
        off();
        if (stage)
        {
            assert(r + 1 == replies && rsp.opcode == 0x30 && rsp.status == 0xee);
            assert(rsp.target_scan_lines == 65);
        }
        else
            assert(replies == r);
        unsigned stop = replies;
        pio0->fdebug |= TXSTALL2;
        poll(100);
        assert(stop == replies);
        CMD(0x33, 0xee);
        CMD(0x30, 0xee);
        restore_power(31);
    }
    drive(POWER, false);
    drive(POWER, true);
    poll(1);
    off();
    poll(0);
    poll(10001);
    check_config(31);
    // Power can fail after the main-loop poll while the last row drains.
    LINES(1);
    CMD(0x30, 0);
    complete_bank();
    unsigned old_replies = replies;
    drive(POWER, false);
    pio0->fdebug |= TXSTALL2;
    send_scan_completion();
    poll(1);
    off();
    assert(old_replies + 1 == replies && rsp.opcode == 0x30 && rsp.status == 0xee);
    puts("PASS interrupted warmup, DMA bank, FIFO drain, repeated brownout and recovery");
}

int main(int argc, char **argv)
{
    boot_mode_t mode = V2_LOW;
    if (argc > 1 && !strcmp(argv[1], "--boot-powered")) mode = V2_HIGH;
    else if (argc > 1 && !strcmp(argv[1], "--v1")) mode = V1_OPEN;
    else if (argc > 1) return 1;
    verify_boot(mode);
    verify_clear();
    if (mode != V1_OPEN) verify_power_loss();
    printf("PASS %u starts, %u USB replies, %u SPI writes + %u reads, %u initializations\n", starts,
           replies, writes, reads, inits);
    return 0;
}
