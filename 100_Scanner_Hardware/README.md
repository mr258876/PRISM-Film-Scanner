# Project PRISM Hardware

This folder contains hardware design files of Project PRISM.

## Hardware Requirements

The committed hardware files describe the current RP2040-based prototype revision. Before building, review these files first:

- `SCH_PRISM RP2040_2026-12-13.pdf` - revision 0.2 schematic. See pages 2 and 4 for the RP2040 and power supplies.
- `Netlist_PRISM_RP2040_2026-12-13.enet` - exported netlist.
- `Gerber_PRISM_RP2040_261109_2026-12-13.zip` - PCB manufacturing package.
- `EadyEDA/` - source design files.

Core devices referenced by the repository and firmware documentation:

- `RP2040` - timing generator and USB control interface.
- `CY7C68013A` - synchronous USB FIFO buffer.
- `2x AD9826` - analog front-end / ADC path.
- `TCD1708D` - linear CCD sensor.
- `4x UCC27524` - MOS driver for CCD clocks.

This is still a development-stage design. Optical parts, illumination, autofocus, and film transport are not yet packaged here as a complete build recipe.

## Bring-up Guide

### USB connections on revision 0.2

Connect **both** USB ports for normal operation and RP2040 programming.

| Port | USB data | Power |
| --- | --- | --- |
| USB1 | RP2040 control (`1D50:619D`) or BOOTSEL | `USB_VBUS` feeds U15 and U12 for the A5V and 5V_CLK supplies. |
| USB2 | FX2 image data (`1D50:619C`) | `USB_VBUS2` feeds U4, the 3.3 V regulator for the RP2040, flash and FX2. |

USB1 alone cannot power the RP2040. Disconnecting USB1 while USB2 is powered leaves the RP2040 running with the ADC analog supply off. Avoid driving the AD9826 digital inputs in this state. Their absolute maximum voltage is AVDD + 0.3 V ([AD9826 data sheet, page 4](../Documents/AD9826.pdf#page=4)).

For a controlled startup, hold SW2 in reset, attach USB1 and then USB2, and release SW2 once the supplies have settled. Hold SW1 during reset only to enter BOOTSEL. If the FX2 started before IFCLK was available, reset the FX2 with SW3 once the RP2040 is generating IFCLK.

At H1, pin 2 is ground, pin 3 is 3V3 and pin 1 is the regulated 5V_CLK output. Do not use pin 1 as an external supply input. Check A5V at C76. U16 reports the combined 5 V supply status on GPIO27.

### Programming and checks

Use this as a minimal prototype bring-up checklist.

1. Inspect the schematic PDF and confirm your assembled board matches the committed revision.
2. Program the RP2040 using the workflow documented in `../100_Scanner_Firmware/Project_PRISM_RP2040/README.md`.
3. Program the CY7C68013A EEPROM using the workflow documented in `../100_Scanner_Firmware/Project_PRISM_CY7C68013A/README.md`.
4. Connect the board to the host PC and verify that the RP2040 USB control interface enumerates as `VID 0x1D50` and `PID 0x619D`.
5. Use the command protocol documented in `../100_Scanner_Firmware/Project_PRISM_RP2040/CONTROL_INTERFACE.md` to:
   - read back persisted parameters,
   - set scan line count,
   - start warmup or scan commands,
   - stop acquisition if needed.
6. Bring up the analog/optical path only after digital control and USB communication are confirmed working.

Known limitations for this stage:

- The repository currently focuses on electrical bring-up rather than a polished end-user scanning workflow.
- The mechanical film path and autofocus subsystems are still planned work.
- The repository documents the electrical prototype better than the final scanner assembly.
