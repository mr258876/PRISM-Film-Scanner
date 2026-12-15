# RP2040 USB enumeration tests

Use these two RP2040 images if Windows reports a failed device descriptor request. They use the scanner's USB identity and descriptors. Each replaces the running RP2040 application and leaves the saved parameter sectors intact. Keep PRISM Utility closed and do not scan with either image.

## Revision 0.2 test procedure

1. Confirm the [board revision and USB power connections](../../100_Scanner_Hardware/v2/README.md#usb-connections-on-revision-02). USB2 powers the RP2040 through U4. USB1 carries its USB data and powers the analog and clock supply chain. Keep both attached during testing, including when running the serial example.
2. If both ports are already connected and the supplies are stable, press SW2 once without holding SW1. Check the live hardware ID in Windows Device Manager. Look for `USB\VID_1D50&PID_619D` (control). The FX2 image interface uses `PID_619C`.
3. For a controlled cold start, disconnect both cables and any other power. Hold SW2, connect USB1 first and then USB2. Release SW2 once 3V3, A5V and 5V_CLK are stable. Record whether control now enumerates. Avoid running scanner firmware with USB2 alone. The ADC digital inputs are rated only up to AVDD + 0.3 V, and AVDD comes from A5V.
4. If enumeration fails, hold SW1 while resetting with SW2 to load [PRISM_USB_Only.uf2](PRISM_USB_Only.uf2) via BOOTSEL. This image runs only the TinyUSB device on core 0 at the SDK default clock. It skips saved parameters, ADC setup, PIO, DMA and UART. It does not generate IFCLK or handle scanner commands. Evaluate only the control port during this test.
5. Repeat with [PRISM_USB_125MHz.uf2](PRISM_USB_125MHz.uf2). This image runs the scanner's dual-core startup and restores the other saved parameters. It overrides the saved system clock with 125 MHz and rejects parameter writes with `BUSY`.
6. Compare each image under the same power and reset conditions. Restore [the normal RP2040 image](../Project_PRISM_RP2040.uf2) before scanning. After a delayed RP2040 start or USB-only test, reset the FX2 with SW3 once IFCLK is running again. No FX2 reflash or full-chip erase is required.

## Interpreting the results

In normal firmware, check IFCLK at R26 against the stored scan rate divided by six. A 30 MHz setting should give 5 MHz with about 100 ns high and 100 ns low. Older firmware also ran the CPU at 30 MHz with that setting, below the [RP2040-E16](https://datasheets.raspberrypi.com/rp2040/rp2040-datasheet.pdf#page=635) recommendation for USB. The updated firmware uses 60 MHz for the CPU while retaining the 30 MHz scan rate. The fixed 125 MHz test image should give about 20.83 MHz at R26.

| Observation | Next check |
| --- | --- |
| Control appears only after SW2 or delayed startup | Check the 3.3 V startup waveform at C31, 5V_CLK at H1 pin 1 and A5V at C76. USB enumeration can proceed while the firmware waits for GPIO27. |
| Control appears but ADC commands or warmup return `0xEE` | Check U16 output at GPIO27. It must stay high for 10 ms before both ADCs are configured. A falling edge restarts the wait. |
| Both probes work, normal firmware fails | Check the saved system clock and stability at that frequency. Normal UF2 updates can leave an old clock setting in flash. |
| USB-only works, 125 MHz fails | Check the supply during peripheral startup and probe GPIO20 at R26 for continuous IFCLK near 20.83 MHz. This clock shows that PIO startup was reached. |
| USB-only fails and a serial example works under the same conditions | Compare USB reset and the first GET_DESCRIPTOR transfers, try a second host and check 3.3 V and the USB signals. The failure precedes WinUSB driver binding if the host never reads the VID/PID. |

## Build

With Pico SDK 2.2.0 and its TinyUSB submodule available, run these commands from this directory. Use a separate build directory so the diagnostic option stays out of normal builds.

```sh
cmake -S ../Project_PRISM_RP2040 -B ../Project_PRISM_RP2040/build/usb-diagnostics -DPRISM_USB_DIAGNOSTICS=ON -DCMAKE_BUILD_TYPE=Release
cmake --build ../Project_PRISM_RP2040/build/usb-diagnostics
```
