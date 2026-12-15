# Project PRISM Hardware

Both boards use the [same firmware](../100_Scanner_Firmware/README.md). Choose the matching schematic, Gerbers and power-up instructions before assembly.

- [v1](v1/README.md) uses a shared 5 V supply. Leave H2 pin 5 (GPIO27) open.
- [v2](v2/README.md) uses separate digital and analog supply paths. U16 reports power status on GPIO27.

Core devices referenced by the repository and firmware documentation:

- `RP2040` - timing generator and USB control interface.
- `CY7C68013A` - synchronous USB FIFO buffer.
- `2x AD9826` - analog front-end / ADC path.
- `TCD1708D` - linear CCD sensor.
- `4x UCC27524` - MOS driver for CCD clocks.