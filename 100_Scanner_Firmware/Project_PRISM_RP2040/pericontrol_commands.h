/*
 * Copyright (c) 2026 mr258876
 * SPDX-License-Identifier: MIT
 */

#ifndef PERICONTROL_COMMANDS_H
#define PERICONTROL_COMMANDS_H

#include "usb_task.h"

// Fill the caller's response for illumination, motion and debug commands.
void pericontrol_process_command(const usb_command_t *cmd, usb_response_t *rsp);

// Forward queued motion events and poll for missed completions on core 0.
void pericontrol_event_step(void);

#endif
