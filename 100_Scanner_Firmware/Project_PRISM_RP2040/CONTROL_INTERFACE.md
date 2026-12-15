# Project PRISM RP2040 Control Interface

This document describes the current USB vendor interface exposed by the RP2040 firmware.

## USB Device Identity

- Vendor ID: `0x1D50`
- Product ID: `0x619D`
- Product string: `Project PRISM Control Interface`
- Transport: TinyUSB vendor interface with one OUT endpoint and one IN endpoint
- USB 2.0 configuration: bus powered, `bMaxPower = 0xFA` (250 units of 2 mA, or 500 mA)

## Frame Format

Host-to-device command frame:

```text
+--------+--------+----------------+-------------------+
| byte 0 | byte 1 | bytes 2..3     | bytes 4..N        |
+--------+--------+----------------+-------------------+
| 0xA5   | opcode | payload_len_le | payload bytes     |
+--------+--------+----------------+-------------------+
```

Device-to-host response frame:

```text
+--------+--------+--------+----------------+-------------------+
| byte 0 | byte 1 | byte 2 | bytes 3..4     | bytes 5..N        |
+--------+--------+--------+----------------+-------------------+
| 0x5A   | opcode | status | payload_len_le | payload bytes     |
+--------+--------+--------+----------------+-------------------+
```

- Multi-byte integers are little-endian.
- The firmware currently accepts payloads up to `32` bytes for parameter writes.
- Invalid markers, unsupported opcodes, or unexpected payload sizes return an error status.

## Transport Topology

The Scanner Main Control Board is the only PC-facing control endpoint.

- **PC -> Scanner Main Control Board**: USB vendor interface, frame markers `A5/5A`
- **Scanner Main Control Board -> Peripheral Control Board**: UART0 bridge on GPIO28/GPIO29, frame markers `A6/6A`, CRC-16 on each internal frame

The host should talk only to the Scanner Main Control Board. Peripheral-board details are intentionally kept off the stable USB API surface, except for the dedicated debug passthrough command documented below.

## Commands

For command semantics in this document:

- The USB `status` byte indicates whether the board100-side transaction completed successfully.
- For setter-style commands, a successful response payload represents the value that is now stored or in effect after validation / normalization, not merely a blind echo of the request bytes.
- If a host needs an explicit post-write confirmation of current subordinate state, it should call the corresponding `Get State` command after a successful setter response.

### Analog power and ADC startup

On v1, the internal pull-up holds GPIO27 high when H2 pin 5 is open. The host cannot detect loss of A5V through this input. On v2, U16 drives GPIO27. USB enumeration and IFCLK can start before the analog supply is ready.

After GPIO27 has stayed high for 10 ms, the firmware programs both AD9826s with the current configuration, input selection, gain and offset. While waiting, ADC parameter reads and writes, warmup and scan starts return `HW_ERROR` (`0xEE`). Clock and exposure settings remain accessible when idle.

If GPIO27 drops, the firmware stops warmup and acquisition, releases the sensor pins and invalidates the ADC configuration. A scan in progress ends with a `0x30` error response. Discard that capture. When power stabilizes the ADCs are configured again. Issue a fresh start to resume scanning.

### `0x20` - Get Parameter By Hash

Request payload:

```text
+----------------+
| key_hash (u32) |
+----------------+
```

Successful response payload:

```text
+----------------+------------+-----------+----------------+
| key_hash (u32) | param_type | param_len | param_data...  |
+----------------+------------+-----------+----------------+
```

### `0x21` - Set Parameter By Hash

Request payload:

```text
+----------------+------------+-----------+----------------+
| key_hash (u32) | param_type | param_len | param_data...  |
+----------------+------------+-----------+----------------+
```

Successful response payload:

```text
+----------------+------------+-----------+----------------+
| key_hash (u32) | param_type | param_len | param_data...  |
+----------------+------------+-----------+----------------+
```

The response echoes back the stored value after validation.

### `0x30` - Start Scan

- Request payload length: `0`
- Response payload:

```text
+----------------------+-------------------------+
| target_scan_lines(u32) | completed_scan_lines(u32) |
+----------------------+-------------------------+
```

For each scan or segment, first wait for a successful `SET_SCAN_LINES` response. Send the [FX2 EP2 clear request](../Project_PRISM_CY7C68013A/README.md#clear-the-ep2-image-fifo) to the image device (`1D50:619C`, vendor OUT `40 35 00 00 00 00 00 00`), flush stale host data, arm the image read and only then send `0x30` to the control device. Abort the start if the reset fails. Warmup may stay enabled. The manual RP2040 command `0x35` is separate and is unnecessary for an automatic start.

Each accepted `0x30` clears the RP2040 DMA buffers and SM0–2 FIFOs before queuing the first bank. SM3 keeps generating IFCLK. The first response returns `OK` with zero completed lines. The second reports completion or failure. Check the status even when both line counts match.

- If the FX2 EP2 FIFO is full at start, the only response is `HW_ERROR` (`0xEE`) with zero completed lines. No scan DMA starts.
- If EP2 signals full during a scan, the RP2040 keeps the CCD clocks running and returns `HW_ERROR` in the final response. The line counts describe generated lines. Discard the image because its integrity is uncertain.
- `STOP_SCAN` cancels any pending completion, including while the PIO finishes queued lines.

### `0x31` - Set Scan Lines

Request payload:

```text
+-------------------+
| scan_lines (u32)  |
+-------------------+
```

Response payload:

```text
+----------------------+-------------------------+
| target_scan_lines(u32) | completed_scan_lines(u32) |
+----------------------+-------------------------+
```

### `0x32` - Stop Scan

- Request payload length: `0`
- Response payload:

```text
+----------------------+-------------------------+
| target_scan_lines(u32) | completed_scan_lines(u32) |
+----------------------+-------------------------+
```

### `0x33` - Start Warmup

- Request payload length: `0`
- Response payload:

```text
+----------------------+-------------------------+
| target_scan_lines(u32) | completed_scan_lines(u32) |
+----------------------+-------------------------+
```

### `0x34` - Get FIFO Status

Send `A5 34 00 00` at any time, including during warmup or scanning. A successful response has two one-byte flags, each either 0 or 1.

| Offset | Field | Meaning when set |
| --- | --- | --- |
| 0 | `full_now` | The FX2 currently asserts the active-low EP2 full flag on GPIO22. |
| 1 | `full_seen` | EP2 was full at the most recent start attempt or at least once during that scan. |

Reading the flags and stopping a scan preserve `full_seen`. The next start attempt resets it and samples the pin again. A request rejected with `BUSY` leaves it unchanged. Idle and warmup pulses alone do not set it.

For example, `5A 34 00 02 00 00 01` means the FIFO is available now and was full during the last scan attempt.

### `0x35` - Prepare Buffer Clear

Send `A5 35 00 00` with exclusive access to both USB interfaces. The RP2040 returns `5A 35 E6 00 00` (`BUSY`) during warmup, scanning or the last queued FIFO writes. It leaves the running operation intact.

An idle RP2040 clears the local DMA timing buffers and the PIO FIFOs of SM0–2, then replies `5A 35 00 00 00`. SM3 keeps IFCLK running. Scan line settings, progress and `full_seen` are preserved.

The image bytes reside on the FX2. After a successful preparation, keep the scanner idle and send the [EP2 clear request](../Project_PRISM_CY7C68013A/README.md#clear-the-ep2-image-fifo) to the FX2. Preparation does not lock out future scan commands. The [manual clear tool](../README.md#manually-clear-the-image-buffer) handles both devices and reads back `0x34`.

## Illumination Commands

These commands are part of the formal Scanner Main Control Board API. They describe scanner illumination behavior rather than raw board-102 opcodes.

### `0x40` - Get Illumination State

- Request payload length: `0`
- Response payload:

```text
+--------+--------+--------+--------+
| led1   | led2   | led3   | led4   |
| (u16)  | (u16)  | (u16)  | (u16)  |
+--------+--------+--------+--------+
| steady_mask (u8) | sync_mask (u8)   | sync_active(u8)  | reserved(u8) |
+------------------+------------------+------------------+--------------+
| led1_pulse_clk (u32)                                                 |
+-----------------------------------------------------------------------+
| led2_pulse_clk (u32)                                                 |
+-----------------------------------------------------------------------+
| led3_pulse_clk (u32)                                                 |
+-----------------------------------------------------------------------+
| led4_pulse_clk (u32)                                                 |
+-----------------------------------------------------------------------+
```

`led1..led4` are the configured steady-mode brightness levels. `steady_mask` describes which channels are currently driven continuously with those levels. `sync_mask` describes which channels are armed for `EXPOSURE_SYNC`-triggered pulses. This allows channels to remain steady-off while still participating in sync mode.

### `0x41` - Set Illumination Levels

Request payload:

```text
+--------+--------+--------+--------+
| led1   | led2   | led3   | led4   |
| (u16)  | (u16)  | (u16)  | (u16)  |
+--------+--------+--------+--------+
```

Response payload echoes the stored 8-byte payload.

These are the configured brightness levels used when a channel is steady-on, and also the brightness basis used during sync pulses.

- The returned payload reflects the currently stored illumination levels after any hardware-side normalization.

### `0x42` - Set Steady Illumination

Request payload:

```text
+------------------+--------------+
| steady_mask (u8) | reserved(u24)|
+------------------+--------------+
```

Response payload echoes the stored 4-byte payload.

- `steady_mask` only accepts LED1..LED4 bits (`bit0..bit3`).
- Reserved bytes must be zero.
- A steady-on channel cannot also be sync-armed at the same time.

### `0x43` - Configure Exposure Lighting

Request payload:

```text
+----------------+--------------+
| sync_mask(u8)  | reserved(u24)|
+----------------+--------------+
```

- `sync_mask` uses bit0..bit3 for LED1..LED4.
- `sync_mask = 0` disables sync participation for all channels.
- Sync-armed channels pulse using their configured `ledN` brightness level from `0x41`.

Response payload echoes the stored 4-byte payload.

- `sync_mask` only accepts LED1..LED4 bits (`bit0..bit3`).
- Reserved bytes must be zero.
- Sync-armed channels must not overlap with channels currently configured for steady illumination.
- Sync-armed channels must already have a pulse clock of at least `2` configured.

### `0x44` - Set Sync Pulse Clocks

Request payload:

```text
+-----------------------+-----------------------+
| led1_pulse_clk (u32)  | led2_pulse_clk (u32)  |
+-----------------------+-----------------------+
| led3_pulse_clk (u32)  | led4_pulse_clk (u32)  |
+-----------------------+-----------------------+
```

`pulse_clk` is expressed directly in board-102 PIO clock cycles. Sync-enabled channels require a pulse clock value of at least `2`.

Response payload echoes the stored 16-byte payload.

- If a channel is currently sync-armed, its requested pulse clock must be at least `2`.

## Motion Commands

These commands are also part of the formal Scanner Main Control Board API. They describe motion behavior without exposing raw board-102 command names.

### `0x50` - Get Motion State

- Request payload length: `0`
- Query response payload:

```text
+---------------------------------------------------------------+
| for each motor: motor_id(u8), enabled(u8), running(u8),       |
| direction(u8), diag(u8), reserved(u8), interval_ns(u32),      |
| remaining_steps(u32)                                           |
+---------------------------------------------------------------+
```

Finite motor completion is reported by the dedicated `0x58` motion-complete event.

Performance note: the host-facing TinyUSB vendor interface and the board-100 to board-102 UART link are control-plane transports with small frames. DMA is not expected to improve this ACK/event path materially; the high-throughput scan timing path already uses RP2040 DMA to feed PIO, while image data leaves through the separate CY7C68013A FIFO/USB path.

### `0x51` - Set Motion Enable

Request payload:

```text
+---------------+---------------+
| motor_id (u8) | enabled (u8)  |
+---------------+---------------+
```

Response payload echoes the normalized 2-byte payload.

- `motor_id` must reference an implemented motion channel.
- `enabled` must be either `0` or `1`.

### `0x52` - Move Relative Steps

Request payload:

```text
+---------------+----------------+-------------+------------------+
| motor_id (u8) | direction (u8) | steps (u32) | interval_ns (u32)|
+---------------+----------------+-------------+------------------+
```

Response payload echoes the normalized 10-byte payload.

- `motor_id` must reference an implemented motion channel.
- `direction` must be either `0` or `1`.
- `steps` must be non-zero.
- `interval_ns` must be at least `750`.
- The addressed motor must already be enabled before a move request is accepted.

### `0x53` - Stop Motion

Request payload:

```text
+---------------+
| motor_id (u8) |
+---------------+
```

Response payload echoes the normalized 1-byte payload.

- `motor_id` must reference an implemented motion channel.

### `0x54` - Apply Motion Config

Request payload:

```text
+---------------+
| motor_id (u8) |
+---------------+
```

Response payload echoes the normalized 1-byte payload.

- `motor_id` must reference an implemented motion channel.

### `0x57` - Prepare Motion On Exposure Sync

Request payload:

```text
+---------------+----------------+-------------+------------------+
| motor_id (u8) | direction (u8) | steps (u32) | interval_ns (u32)|
+---------------+----------------+-------------+------------------+
```

Response payload echoes the normalized 10-byte payload.

- `motor_id` must reference an implemented motion channel.
- `direction` must be either `0` or `1`.
- `steps` must be non-zero.
- `interval_ns` must be at least `750`.
- The addressed motor must already be enabled.
- The move is armed and starts on the next valid `EXPOSURE_SYNC` cycle (high then falling edge).

### `0x58` - Motion Complete Event

- Device-to-host event only; do not send as a request.
- Event payload length: `14`
- Payload layout: one motor entry using the same field layout as the `0x50` query response.

The completed motor reports `running = 0` and `remaining_steps = 0`.

## Debug / Service Commands

The stable PC-facing API stops at the Scanner Main Control Board boundary. Raw subordinate-board access is available only through the debug passthrough command below.

### `0xF0` - Debug Passthrough To Board-102

Request payload:

```text
+-------------+----------------------+------------------------+
| target (u8) | subordinate_opcode   | subordinate_payload... |
|             | (u8)                 |                        |
+-------------+----------------------+------------------------+
```

- `target = 0x01` selects the Peripheral Control Board.
- The subordinate payload length is inferred from the outer USB frame length minus 2 bytes.
- This command is for bring-up, service, and low-level diagnostics. It is not part of the stable production host API.
- The current implementation limits subordinate payloads carried through this command to `56` bytes so the USB response still fits in one control frame.

Successful response payload:

```text
+-------------+----------------------+---------------------+------------------------+
| target (u8) | subordinate_opcode   | subordinate_status  | subordinate_payload... |
|             | (u8)                 | (u8)                |                        |
+-------------+----------------------+---------------------+------------------------+
```

The Scanner Main Control Board terminates the internal UART link layer itself. The host does not see the subordinate CRC directly.

Current board-102 subordinate command domains behind this passthrough are:

- `0x20..0x2F`: service / parameter access
- `0x40..0x4F`: illumination domain
- `0x50..0x5F`: motion domain

This subordinate map is intentionally internal and may change faster than the stable board-100 USB API.

## Status Codes

- `0x00` - `OK`
- `0xE1` - `QUEUE_FULL`
- `0xE2` - `BAD_FRAME`
- `0xE3` - `FLASH_FAIL`
- `0xE4` - `PARAM_NOT_FOUND`
- `0xE5` - `SCAN_LINES_INVALID`
- `0xE6` - `BUSY`
- `0xE7` - `PARAM_TYPE_MISMATCH`
- `0xE8` - `PARAM_LEN_INVALID`
- `0xE9` - `PAYLOAD_INVALID`
- `0xEA` - `DEBUG_TARGET_UNSUPPORTED`
- `0xEB` - `SUBORDINATE_TIMEOUT`
- `0xEC` - `SUBORDINATE_LINK_ERROR`
- `0xED` - `RANGE_INVALID`
- `0xEE` - `HW_ERROR`

For `0xF0`, the USB status byte remains owned by the Scanner Main Control Board. On success it returns `OK` and carries the subordinate status inside the response payload. Internal UART CRC and framing errors are absorbed by board 100 and surfaced only as coarse board-100-level link failures.

## Parameter Types

- `0x01` - `U8`
- `0x02` - `U16`
- `0x03` - `U32`
- `0x04` - `I32`
- `0x05` - `F32`
- `0x80` and above - byte-array types reserved by the protocol

## Persisted Parameters

The current firmware exposes these persisted parameters through the hash-based parameter API:

- `prism.adc1.gain` - `U16`
- `prism.adc1.offset` - `U16`
- `prism.adc2.gain` - `U16`
- `prism.adc2.offset` - `U16`
- `prism.exposure_ticks` - `U16`
- `prism.sys_clock_khz` - `U32`

Default values currently compiled into firmware:

- `prism.adc1.gain = 0`
- `prism.adc1.offset = 0`
- `prism.adc2.gain = 0`
- `prism.adc2.offset = 0`
- `prism.exposure_ticks = 1404`
- `prism.sys_clock_khz = 125000`

The existing key `prism.sys_clock_khz` specifies the **scan timing rate** in kHz. Use its readback for exposure and row timing. The default is `125000`. Values outside `30000`–`200000` revert to the default.

For scan rates below `52800`, the firmware runs the system clock at twice the requested rate and divides all four PIO clocks by two. At higher rates, including `52800`, the system and PIO clocks match. This follows [RP2040-E16](https://datasheets.raspberrypi.com/rp2040/rp2040-datasheet.pdf#page=635) for 48 MHz USB. For example, a stored value of `30000` reads back as `30000`, with a 60 MHz system clock and a 5 MHz FIFO clock at R26.

The PLL must generate the required system frequency exactly. If it cannot, a live write returns `0xE9` and keeps the previous settings. On startup the firmware instead uses `125000` in RAM and leaves the stored parameters intact.

The firmware hashes parameter keys internally with 32-bit FNV-1a. A host application must calculate the same hash for the string key before calling the get/set commands.

## Notes For Host Software

- Parameter values are encoded little-endian.
- `Set Parameter By Hash` must send a `param_type` and `param_len` that exactly match the firmware metadata.
- Commands `0x30` through `0x33` return two line counts. Command `0x34` returns the two FIFO flags. Command `0x35` has an empty response payload.
- Low-level Peripheral Control Board access is intentionally isolated behind the debug passthrough command. Normal host workflows should not depend on subordinate opcodes, payloads, or link-layer details.
- This protocol description reflects the current in-repo firmware and may change while the project is under active development.
