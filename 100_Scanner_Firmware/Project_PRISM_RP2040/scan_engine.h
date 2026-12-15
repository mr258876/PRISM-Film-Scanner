/*
 * Copyright (c) 2026 mr258876
 * SPDX-License-Identifier: MIT
 */

#ifndef SCAN_ENGINE_H
#define SCAN_ENGINE_H

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    bool full_now;
    bool full_seen;
} scan_fifo_status_t;

// Call before initialization or idle reconfiguration. Keeps USB and PIO clocks distinct.
bool scan_engine_set_clock_khz(uint32_t timing_khz);
void scan_engine_init(uint16_t exposure_ticks);
// Attach SM0/1 after the ADCs have been powered and configured.
void scan_engine_enable_sensor_clocks(void);
void scan_engine_reconfigure(uint16_t exposure_ticks);

bool scan_engine_is_scanning(void);
// The latched flag survives reads and STOP until the next start attempt.
scan_fifo_status_t scan_engine_fifo_status(void);
// Clear local timing buffers only when idle. The host clears image data on the FX2.
bool scan_engine_prepare_buffer_clear(void);
// Warmup stays enabled while a scan temporarily takes over the DMA channels.
bool scan_engine_warmup_enabled(void);
bool scan_engine_start_warmup(void);

// A zero line count is rejected and leaves the previous setting intact.
bool scan_engine_set_lines(uint32_t lines);
// Requires a powered sensor and a non-full FX2. Always reports the requested target.
bool scan_engine_start(uint32_t *target);
void scan_engine_stop(void);

void scan_engine_get_progress(uint32_t *target, uint32_t *completed);
// Consume completion on core 0 once the last line has left the PIO.
bool scan_engine_take_completion(uint32_t *target, uint32_t *completed, bool *fifo_full_seen);

#endif
