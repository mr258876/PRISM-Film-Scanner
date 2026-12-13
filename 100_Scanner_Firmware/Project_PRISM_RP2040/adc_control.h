/*
 * Copyright (c) 2026 mr258876
 * SPDX-License-Identifier: MIT
 */

#ifndef PRISM_ADC_CONTROL_H
#define PRISM_ADC_CONTROL_H

#include "persistent_params.h"

void adc_control_init(void);
// Core 0 polls the combined power-good signal, independently of USB and flash saves.
// True indicates a transition to the configured state or a loss of power.
bool adc_control_poll(const prism_params_t *params);
bool adc_control_ready(void);
bool adc_control_apply(const prism_params_t *params);
bool adc_control_is_param(uint32_t key_hash);
bool adc_control_read(uint32_t key_hash, uint16_t *value);

#endif
