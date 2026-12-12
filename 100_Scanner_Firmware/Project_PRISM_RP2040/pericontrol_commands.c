/*
 * Copyright (c) 2026 mr258876
 * SPDX-License-Identifier: MIT
 */

#include "pericontrol_commands.h"

#include <string.h>

#include "pico/stdlib.h"

#include "pericontrol_link.h"
#include "wire_format.h"

#define BOARD102_LED_CHANNEL_COUNT 4u
#define BOARD102_VALID_LED_MASK ((1u << BOARD102_LED_CHANNEL_COUNT) - 1u)
#define BOARD102_MIN_SYNC_PULSE_CLK 2u
#define BOARD102_ILLUMINATION_STATUS_LEN 28u
#define BOARD102_STEADY_MASK_OFFSET 8u
#define BOARD102_SYNC_MASK_OFFSET 9u
#define BOARD102_SYNC_PULSES_OFFSET 12u

#define BOARD102_MOTOR_COUNT 3u
#define BOARD102_MIN_STEP_INTERVAL_NS 750u
#define BOARD102_STATUS_MOTOR_ENTRY_LEN 14u
#define BOARD102_STATUS_MOTION_LEN (BOARD102_STATUS_MOTOR_ENTRY_LEN * BOARD102_MOTOR_COUNT)
#define BOARD102_MOTION_EVENT_POLL_INTERVAL_US 20000u
#define BOARD102_ASYNC_EVENT_DRAIN_LIMIT 4u

static bool g_board102_motion_seen = false;
static bool g_board102_motion_running[BOARD102_MOTOR_COUNT] = {false};
static uint64_t g_board102_motion_poll_deadline_us = 0u;

static uint8_t map_pericontrol_link_result_to_usb_status(pericontrol_link_result_t result)
{
    switch (result)
    {
    case PERICONTROL_LINK_TIMEOUT:
        return USB_STATUS_SUBORDINATE_TIMEOUT;
    case PERICONTROL_LINK_BAD_RESPONSE:
    case PERICONTROL_LINK_CRC_MISMATCH:
        return USB_STATUS_SUBORDINATE_LINK_ERROR;
    case PERICONTROL_LINK_INVALID_ARGUMENT:
        return USB_STATUS_PAYLOAD_INVALID;
    default:
        return USB_STATUS_BAD_FRAME;
    }
}

static uint8_t map_pericontrol_status_to_usb_status(uint8_t pericontrol_status)
{
    switch (pericontrol_status)
    {
    case 0x00:
        return USB_STATUS_OK;
    case 0xE6:
    case 0xEA:
        return USB_STATUS_BUSY;
    case 0xE8:
    case 0xE9:
        return USB_STATUS_PAYLOAD_INVALID;
    case 0xEB:
        return USB_STATUS_RANGE_INVALID;
    case 0xEC:
        return USB_STATUS_HW_ERROR;
    default:
        return USB_STATUS_BAD_FRAME;
    }
}

// Check the board status before enforcing the success payload length.
static uint8_t pericontrol_request(uint8_t opcode, const uint8_t *payload, uint16_t payload_len,
                                   uint8_t reply[PERICONTROL_MAX_PAYLOAD], uint16_t expected_len)
{
    uint8_t status = 0u;
    uint16_t reply_len = 0u;
    pericontrol_link_result_t result = pericontrol_link_transceive(
        opcode, payload, payload_len, &status, &reply_len, reply, PERICONTROL_MAX_PAYLOAD);
    if (result != PERICONTROL_LINK_OK)
    {
        return map_pericontrol_link_result_to_usb_status(result);
    }
    uint8_t usb_status = map_pericontrol_status_to_usb_status(status);
    if (usb_status != USB_STATUS_OK)
    {
        return usb_status;
    }
    return reply_len == expected_len ? USB_STATUS_OK : USB_STATUS_SUBORDINATE_LINK_ERROR;
}

static void forward_command(uint8_t opcode, const uint8_t *payload, uint16_t payload_len,
                            uint16_t expected_len, usb_response_t *rsp)
{
    uint8_t reply[PERICONTROL_MAX_PAYLOAD] = {0};
    rsp->status = pericontrol_request(opcode, payload, payload_len, reply, expected_len);
    if (rsp->status != USB_STATUS_OK)
    {
        return;
    }
    if (expected_len > sizeof(rsp->debug_payload))
    {
        rsp->status = USB_STATUS_SUBORDINATE_LINK_ERROR;
        return;
    }

    memcpy(rsp->debug_payload, reply, expected_len);
    rsp->debug_payload_len = expected_len;
}

static uint8_t fetch_illumination_state(uint8_t *state)
{
    return pericontrol_request(PERICONTROL_CMD_GET_ILLUMINATION_STATUS, NULL, 0u,
                               state, BOARD102_ILLUMINATION_STATUS_LEN);
}

static void process_illumination_set_levels(const uint8_t *payload, usb_response_t *rsp)
{
    uint8_t state[PERICONTROL_MAX_PAYLOAD] = {0};
    rsp->status = pericontrol_request(PERICONTROL_CMD_SET_LED_LEVELS, payload, 8u, state, 8u);
    if (rsp->status != USB_STATUS_OK)
    {
        return;
    }

    // Return the actual levels read back from the board.
    rsp->status = fetch_illumination_state(state);
    if (rsp->status == USB_STATUS_OK)
    {
        memcpy(rsp->debug_payload, state, 8u);
        rsp->debug_payload_len = 8u;
    }
}

static bool sync_pulses_valid(uint8_t sync_mask, const uint8_t *pulses)
{
    for (uint32_t i = 0; i < BOARD102_LED_CHANNEL_COUNT; i++)
    {
        uint32_t pulse_clk = decode_u32_le(&pulses[i * 4u]);
        if ((sync_mask & (1u << i)) != 0u && pulse_clk < BOARD102_MIN_SYNC_PULSE_CLK)
        {
            return false;
        }
    }
    return true;
}

static void process_illumination_mask(uint8_t opcode, const uint8_t *payload, usb_response_t *rsp)
{
    uint8_t mask = payload[0];
    if (payload[1] != 0u || payload[2] != 0u || payload[3] != 0u)
    {
        rsp->status = USB_STATUS_PAYLOAD_INVALID;
        return;
    }
    if ((mask & ~BOARD102_VALID_LED_MASK) != 0u)
    {
        rsp->status = USB_STATUS_RANGE_INVALID;
        return;
    }

    uint8_t state[PERICONTROL_MAX_PAYLOAD] = {0};
    rsp->status = fetch_illumination_state(state);
    if (rsp->status != USB_STATUS_OK)
    {
        return;
    }

    // A channel cannot be both steady and synchronized.
    bool sync = opcode == PERICONTROL_CMD_CONFIG_LED_SYNC;
    uint8_t other_mask = state[sync ? BOARD102_STEADY_MASK_OFFSET : BOARD102_SYNC_MASK_OFFSET];
    if ((mask & other_mask) != 0u ||
        (sync && !sync_pulses_valid(mask, &state[BOARD102_SYNC_PULSES_OFFSET])))
    {
        rsp->status = USB_STATUS_RANGE_INVALID;
        return;
    }

    rsp->status = pericontrol_request(opcode, payload, 4u, state, 4u);
    if (rsp->status == USB_STATUS_OK)
    {
        memcpy(rsp->debug_payload, payload, 4u);
        rsp->debug_payload_len = 4u;
    }
}

static void process_illumination_set_sync_pulse(const uint8_t *payload, usb_response_t *rsp)
{
    uint8_t state[PERICONTROL_MAX_PAYLOAD] = {0};
    rsp->status = fetch_illumination_state(state);
    if (rsp->status != USB_STATUS_OK)
    {
        return;
    }
    if (!sync_pulses_valid(state[BOARD102_SYNC_MASK_OFFSET], payload))
    {
        rsp->status = USB_STATUS_RANGE_INVALID;
        return;
    }

    forward_command(PERICONTROL_CMD_SET_SYNC_PULSE_CLK, payload, 16u, 16u, rsp);
}

static uint8_t fetch_motion_state(uint8_t *state)
{
    return pericontrol_request(PERICONTROL_CMD_GET_MOTION_STATUS, NULL, 0u,
                               state, BOARD102_STATUS_MOTION_LEN);
}

static void process_motion_move(uint8_t opcode, const usb_command_t *cmd, usb_response_t *rsp)
{
    const uint8_t *payload = cmd->debug_payload;
    uint8_t motor_id = payload[0];
    uint8_t direction = payload[1];
    uint32_t steps = decode_u32_le(&payload[2]);
    uint32_t interval_ns = decode_u32_le(&payload[6]);

    if (motor_id >= BOARD102_MOTOR_COUNT)
    {
        rsp->status = USB_STATUS_RANGE_INVALID;
        return;
    }
    if (direction > 1u)
    {
        rsp->status = USB_STATUS_PAYLOAD_INVALID;
        return;
    }
    if (steps == 0u || interval_ns < BOARD102_MIN_STEP_INTERVAL_NS)
    {
        rsp->status = USB_STATUS_RANGE_INVALID;
        return;
    }

    uint8_t state[PERICONTROL_MAX_PAYLOAD] = {0};
    rsp->status = fetch_motion_state(state);
    if (rsp->status != USB_STATUS_OK)
    {
        return;
    }
    const uint8_t *entry = &state[motor_id * BOARD102_STATUS_MOTOR_ENTRY_LEN];
    if (entry[1] == 0u)
    {
        rsp->status = USB_STATUS_RANGE_INVALID;
        return;
    }

    forward_command(opcode, payload, cmd->debug_payload_len, 10u, rsp);
    if (rsp->status == USB_STATUS_OK)
    {
        g_board102_motion_running[motor_id] = true;
        g_board102_motion_seen = true;
        g_board102_motion_poll_deadline_us = time_us_64() + BOARD102_MOTION_EVENT_POLL_INTERVAL_US;
    }
}

static void process_debug_passthrough_command(const usb_command_t *cmd, usb_response_t *rsp)
{
    if (cmd->debug_payload_len < 2u)
    {
        rsp->status = USB_STATUS_BAD_FRAME;
        return;
    }

    uint8_t target = cmd->debug_payload[0];
    uint8_t opcode = cmd->debug_payload[1];
    if (target != USB_DEBUG_TARGET_BOARD102)
    {
        rsp->status = USB_STATUS_DEBUG_TARGET_UNSUPPORTED;
        return;
    }

    uint16_t payload_len = (uint16_t)(cmd->debug_payload_len - 2u);
    if (payload_len > USB_DEBUG_PASSTHROUGH_MAX_SUBPAYLOAD)
    {
        rsp->status = USB_STATUS_PAYLOAD_INVALID;
        return;
    }

    // Debug replies carry the raw board status in the USB payload.
    uint8_t status = 0u;
    uint16_t reply_len = 0u;
    uint8_t reply[PERICONTROL_MAX_PAYLOAD] = {0};
    pericontrol_link_result_t result = pericontrol_link_transceive(
        opcode, &cmd->debug_payload[2], payload_len, &status, &reply_len, reply, sizeof(reply));
    if (result != PERICONTROL_LINK_OK)
    {
        rsp->status = map_pericontrol_link_result_to_usb_status(result);
        return;
    }
    if (reply_len + 3u > sizeof(rsp->debug_payload))
    {
        rsp->status = USB_STATUS_SUBORDINATE_LINK_ERROR;
        return;
    }

    rsp->status = USB_STATUS_OK;
    rsp->debug_payload[0] = target;
    rsp->debug_payload[1] = opcode;
    rsp->debug_payload[2] = status;
    memcpy(&rsp->debug_payload[3], reply, reply_len);
    rsp->debug_payload_len = (uint16_t)(reply_len + 3u);
}

void pericontrol_process_command(const usb_command_t *cmd, usb_response_t *rsp)
{
    const uint8_t *payload = cmd->debug_payload;
    rsp->debug_payload_len = 0u;

    switch (cmd->type)
    {
    case USB_CMD_ILLUMINATION_GET_STATE:
        forward_command(PERICONTROL_CMD_GET_ILLUMINATION_STATUS, NULL, 0u,
                        BOARD102_ILLUMINATION_STATUS_LEN, rsp);
        break;
    case USB_CMD_ILLUMINATION_SET_LEVELS:
        process_illumination_set_levels(payload, rsp);
        break;
    case USB_CMD_ILLUMINATION_SET_STEADY:
        process_illumination_mask(PERICONTROL_CMD_SET_STEADY_ILLUMINATION, payload, rsp);
        break;
    case USB_CMD_ILLUMINATION_CONFIG_SYNC:
        process_illumination_mask(PERICONTROL_CMD_CONFIG_LED_SYNC, payload, rsp);
        break;
    case USB_CMD_ILLUMINATION_SET_SYNC_PULSE:
        process_illumination_set_sync_pulse(payload, rsp);
        break;

    case USB_CMD_MOTION_GET_STATE:
        forward_command(PERICONTROL_CMD_GET_MOTION_STATUS, NULL, 0u, BOARD102_STATUS_MOTION_LEN, rsp);
        break;
    case USB_CMD_MOTION_SET_ENABLE:
        if (payload[0] >= BOARD102_MOTOR_COUNT)
        {
            rsp->status = USB_STATUS_RANGE_INVALID;
            break;
        }
        if (payload[1] > 1u)
        {
            rsp->status = USB_STATUS_PAYLOAD_INVALID;
            break;
        }
        forward_command(PERICONTROL_CMD_SET_MOTOR_ENABLE, payload, cmd->debug_payload_len, 2u, rsp);
        break;
    case USB_CMD_MOTION_MOVE_STEPS:
        process_motion_move(PERICONTROL_CMD_MOVE_MOTOR_STEPS, cmd, rsp);
        break;
    case USB_CMD_MOTION_PREPARE_ON_SYNC:
        process_motion_move(PERICONTROL_CMD_PREPARE_MOTOR_ON_SYNC, cmd, rsp);
        break;
    case USB_CMD_MOTION_STOP:
    case USB_CMD_MOTION_APPLY_CONFIG: {
        if (payload[0] >= BOARD102_MOTOR_COUNT)
        {
            rsp->status = USB_STATUS_RANGE_INVALID;
            break;
        }
        uint8_t opcode = cmd->type == USB_CMD_MOTION_STOP
                             ? PERICONTROL_CMD_STOP_MOTOR
                             : PERICONTROL_CMD_APPLY_MOTOR_CONFIG;
        forward_command(opcode, payload, cmd->debug_payload_len, 1u, rsp);
        break;
    }

    case USB_CMD_DEBUG_PASSTHROUGH:
        process_debug_passthrough_command(cmd, rsp);
        break;
    default:
        rsp->status = USB_STATUS_BAD_FRAME;
        break;
    }
}

static bool send_motion_complete_event(const uint8_t *entry)
{
    usb_response_t event = {
        .status = USB_STATUS_OK,
        .opcode = USB_EVT_MOTION_COMPLETE,
        .debug_payload_len = BOARD102_STATUS_MOTOR_ENTRY_LEN,
    };
    memcpy(event.debug_payload, entry, BOARD102_STATUS_MOTOR_ENTRY_LEN);
    return usb_task_try_send(&event);
}

static void drain_pericontrol_async_events(void)
{
    for (uint8_t i = 0; i < BOARD102_ASYNC_EVENT_DRAIN_LIMIT; i++)
    {
        uint8_t opcode = 0u;
        uint8_t status = 0u;
        uint16_t payload_len = 0u;
        uint8_t payload[PERICONTROL_MAX_PAYLOAD] = {0};
        if (!pericontrol_link_try_recv_async(&opcode, &status, &payload_len, payload, sizeof(payload)))
        {
            return;
        }
        if (opcode != PERICONTROL_EVT_MOTION_COMPLETE || status != 0u ||
            payload_len != BOARD102_STATUS_MOTOR_ENTRY_LEN)
        {
            continue;
        }

        uint8_t motor_id = payload[0];
        if (send_motion_complete_event(payload) && motor_id < BOARD102_MOTOR_COUNT)
        {
            g_board102_motion_running[motor_id] = false;
            g_board102_motion_seen = true;
        }
    }
}

void pericontrol_event_step(void)
{
    drain_pericontrol_async_events();

    uint64_t now = time_us_64();
    if ((int64_t)(now - g_board102_motion_poll_deadline_us) < 0)
    {
        return;
    }
    g_board102_motion_poll_deadline_us = now + BOARD102_MOTION_EVENT_POLL_INTERVAL_US;

    uint8_t state[PERICONTROL_MAX_PAYLOAD] = {0};
    if (fetch_motion_state(state) != USB_STATUS_OK)
    {
        return;
    }

    for (uint8_t i = 0; i < BOARD102_MOTOR_COUNT; i++)
    {
        const uint8_t *entry = &state[i * BOARD102_STATUS_MOTOR_ENTRY_LEN];
        uint8_t motor_id = entry[0];
        if (motor_id >= BOARD102_MOTOR_COUNT)
        {
            continue;
        }

        bool running = entry[2] != 0u;
        uint32_t remaining = decode_u32_le(&entry[8]);
        if (g_board102_motion_seen && g_board102_motion_running[motor_id] && !running && remaining == 0u)
        {
            (void)send_motion_complete_event(entry);
        }

        g_board102_motion_running[motor_id] = running;
    }
    g_board102_motion_seen = true;
}
