/*
 * Copyright (c) 2026 mr258876
 * SPDX-License-Identifier: MIT
 */

#ifndef RUNTIME_PARAMS_H
#define RUNTIME_PARAMS_H

#include "persistent_params.h"
#include "usb_task.h"

void runtime_params_init(void);
const prism_params_t *runtime_params_current(void);
void runtime_params_process_command(const usb_command_t *cmd, usb_response_t *rsp);

// Defer flash writes until the settings have settled and the scanner is idle.
void runtime_params_step(void);

#endif
