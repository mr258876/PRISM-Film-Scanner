# Project PRISM Hardware (v1)

## Hardware Requirements

- `SCH_PRISM RP2040_2026-03-07.pdf` - v1 schematic.
- `Netlist_PRISM_RP2040_2026-04-14.enet` - exported netlist.
- `Gerber_PRISM_RP2040_260307_2026-03-07.zip` - PCB manufacturing package.
- `EasyEDA/` - source design files.

Core devices referenced by the repository and firmware documentation:

- `RP2040` - timing generator and USB control interface.
- `CY7C68013A` - synchronous USB FIFO buffer.
- `2x AD9826` - analog front-end / ADC path.
- `TCD1708D` - linear CCD sensor.
- `4x UCC27524` - MOS driver for CCD clocks.

This is still a development-stage design. Optical parts, illumination, autofocus, and film transport are not yet packaged here as a complete build recipe.

## Bring-up Guide

Leave **H2 pin 5 (GPIO27) open**. The internal pull-up allows ADC setup after 10 ms. This board cannot detect loss of A5V, so check A5V before running the firmware.

If R36 (0 Ω) is fitted, it connects the two USB VBUS pins. Avoid connecting two independent 5 V sources to these ports.

1. Inspect the schematic PDF and confirm your assembled board matches the committed revision.
2. [Flash the RP2040 firmware](../../100_Scanner_Firmware/README.md#flashing-firmware-for-rp2040).
3. [Program the CY7C68013A EEPROM](../../100_Scanner_Firmware/README.md#flashing-firmware-for-cy7c68013a).
4. Connect the board to the host PC and verify that the RP2040 USB control interface enumerates as `VID 0x1D50` and `PID 0x619D`.
5. Use the [control interface](../../100_Scanner_Firmware/Project_PRISM_RP2040/CONTROL_INTERFACE.md) to read saved parameters, set the line count and test warmup, scan and stop commands.
6. Bring up the analog/optical path only after digital control and USB communication are confirmed working.

Known limitations for this stage:

- The repository currently focuses on electrical bring-up rather than a polished end-user scanning workflow.
- The mechanical film path and autofocus subsystems are still planned work.
- The repository documents the electrical prototype better than the final scanner assembly.
