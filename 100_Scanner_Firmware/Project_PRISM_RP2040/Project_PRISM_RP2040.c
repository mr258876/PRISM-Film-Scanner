/*
 * Copyright (c) 2026 mr258876
 * SPDX-License-Identifier: MIT
 */

#include "pico/flash.h"
#include "pico/multicore.h"
#include "pico/stdlib.h"

#include "adc_control.h"
#include "pericontrol_commands.h"
#include "pericontrol_link.h"
#include "runtime_params.h"
#include "scan_engine.h"
#include "usb_task.h"

static void process_scan_command(const usb_command_t *cmd, usb_response_t *rsp)
{
    switch (cmd->type)
    {
    case USB_CMD_SET_SCAN_LINES:
        rsp->target_scan_lines = cmd->scan_lines;
        if (!scan_engine_set_lines(cmd->scan_lines))
        {
            rsp->status = USB_STATUS_SCAN_LINES_INVALID;
        }
        return;

    case USB_CMD_START_SCAN:
        if (!scan_engine_start(&rsp->target_scan_lines))
        {
            rsp->status = USB_STATUS_HW_ERROR;
        }
        // A short scan can finish DMA before this acceptance ACK is sent.
        rsp->completed_scan_lines = 0;
        return;

    case USB_CMD_GET_FIFO_STATUS: {
        scan_fifo_status_t fifo = scan_engine_fifo_status();
        rsp->debug_payload[0] = fifo.full_now;
        rsp->debug_payload[1] = fifo.full_seen;
        rsp->debug_payload_len = 2;
        return;
    }

    case USB_CMD_PREPARE_BUFFER_CLEAR:
        if (!scan_engine_prepare_buffer_clear())
        {
            rsp->status = USB_STATUS_BUSY;
        }
        return;

    case USB_CMD_START_WARMUP:
        if (!scan_engine_start_warmup())
        {
            rsp->status = USB_STATUS_HW_ERROR;
        }
        break;

    case USB_CMD_STOP_SCAN:
        scan_engine_stop();
        break;

    default:
        rsp->status = USB_STATUS_BAD_FRAME;
        return;
    }

    scan_engine_get_progress(&rsp->target_scan_lines, &rsp->completed_scan_lines);
}

static void process_usb_command(const usb_command_t *cmd)
{
    usb_response_t rsp = {
        .status = USB_STATUS_OK,
        .opcode = cmd->type,
        .params = *runtime_params_current(),
    };

    bool scan_command = cmd->type >= 0x30u && cmd->type <= 0x3Fu;
    bool allowed_during_scan = cmd->type == USB_CMD_STOP_SCAN || cmd->type == USB_CMD_GET_FIFO_STATUS;
    if ((scan_engine_is_scanning() && !allowed_during_scan) ||
        (scan_engine_warmup_enabled() && !scan_command))
    {
        rsp.status = USB_STATUS_BUSY;
        scan_engine_get_progress(&rsp.target_scan_lines, &rsp.completed_scan_lines);
    }
    else if (scan_command)
    {
        process_scan_command(cmd, &rsp);
    }
    else if (cmd->type == USB_CMD_GET_PARAM_BY_HASH || cmd->type == USB_CMD_SET_PARAM_BY_HASH)
    {
        runtime_params_process_command(cmd, &rsp);
    }
    else
    {
        pericontrol_process_command(cmd, &rsp);
    }

    usb_task_send_blocking(&rsp);
}

static void service_analog_power(void)
{
    if (!adc_control_poll(runtime_params_current()))
    {
        return;
    }
    if (adc_control_ready())
    {
        scan_engine_enable_sensor_clocks();
        return;
    }

    // A power interruption invalidates the whole capture. Save progress before
    // STOP clears the counters and do not resume a partial scan on power return.
    bool interrupted = scan_engine_is_scanning();
    usb_response_t error = {.opcode = USB_CMD_START_SCAN, .status = USB_STATUS_HW_ERROR};
    scan_engine_get_progress(&error.target_scan_lines, &error.completed_scan_lines);
    scan_engine_stop();
    if (interrupted)
    {
        usb_task_send_blocking(&error);
    }
}

static void send_scan_completion(void)
{
    uint32_t target, completed;
    bool fifo_full_seen;
    if (!scan_engine_take_completion(&target, &completed, &fifo_full_seen))
    {
        return;
    }

    usb_response_t done = {
        .status = (fifo_full_seen || !adc_control_ready()) ? USB_STATUS_HW_ERROR : USB_STATUS_OK,
        .opcode = USB_CMD_START_SCAN,
        .target_scan_lines = target,
        .completed_scan_lines = completed,
    };
    usb_task_send_blocking(&done);
}

int main(void)
{
    flash_safe_execute_core_init();
    usb_task_init();

    runtime_params_init();
    scan_engine_init(runtime_params_current()->exposure_ticks);
    pericontrol_link_init();

    multicore_launch_core1(usb_task_core1_main);

    service_analog_power();
    while (true)
    {
        pericontrol_event_step();
        service_analog_power();

        usb_command_t cmd;
        if (usb_task_try_recv(&cmd))
        {
            process_usb_command(&cmd);
        }

        send_scan_completion();
        runtime_params_step();
    }
}
