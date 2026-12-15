# Project PRISM Hardware

This folder contains hardware design files of Project PRISM.

## Hardware Requirements

The committed hardware files describe the current RP2040-based prototype revision. Before building, review these files first:

- `SCH_PRISM RP2040_2026-03-07.pdf` - exported schematic of the current prototype.
- `Gerber_PRISM_RP2040_260307_2026-03-07.zip` - PCB manufacturing package.
- `EadyEDA/` - source design files.

Core devices referenced by the repository and firmware documentation:

- `RP2040` - timing generator and USB control interface.
- `CY7C68013A` - synchronous USB FIFO buffer.
- `2x AD9826` - analog front-end / ADC path.
- `TCD1708D` - linear CCD sensor.
- `4x UCC27524` - MOS driver for CCD clocks.