# Project PRISM Firmwares

This folder contains firmware for the RP2040 timing generator and the CY7C68013A USB FIFO buffer used in Project PRISM. The same images support both board versions.

Prebuilt firmware files:

- `Project_PRISM_RP2040.uf2` - RP2040 firmware image
- `Project_PRISM_CY7C68103A.iic` - CY7C68013A EEPROM image

Install the RP2040 image first, then the FX2 EEPROM image. The RP2040 must release GPIO22 before the FX2 drives PA7/FLAGD on the same wire. Use both images together for [EP2 FIFO full detection](Project_PRISM_RP2040/CONTROL_INTERFACE.md#0x34---get-fifo-status).

- On [v1](../100_Scanner_Hardware/v1/README.md#bring-up-guide), leave H2 pin 5 (GPIO27) open and check A5V before startup.
- On [v2](../100_Scanner_Hardware/v2/README.md#usb-connections-on-revision-02), connect both USB ports for programming. USB1 carries RP2040 data and feeds the analog supplies. USB2 powers the RP2040 through U4 and carries FX2 data.

## Automatic clearing before scans

Use the updated PRISM Utility with the FX2 firmware that supports [vendor request 0x35](Project_PRISM_CY7C68013A/README.md#clear-the-ep2-image-fifo). The utility clears the EP2 image FIFO before arming each scan or segment and stops if clearing fails. The RP2040 clears its own timing buffers on every accepted start. Other clients must issue the FX2 request themselves because GPIO22 only indicates a full FIFO.

## Manually clear the image buffer

Use this after an interrupted scan or a FIFO full error when you want to **discard all unread image data**, including a partial USB packet. Data already transferred to the PC is unaffected.

1. Flash both current firmware images in the order above. Connect one scanner, with both USB interfaces available to the host.
2. Stop scanning and warmup, then close PRISM Utility and any other application using the scanner.
3. From this folder, install the Python dependencies once and run the tool whenever you need to clear the buffer.

```sh
python -m pip install pyusb libusb-package
python clear_buffer.py
```

The tool [prepares the RP2040](Project_PRISM_RP2040/CONTROL_INTERFACE.md#0x35---prepare-buffer-clear), asks the [FX2 to empty EP2](Project_PRISM_CY7C68013A/README.md#clear-the-ep2-image-fifo), then checks GPIO22. It exits with an error if either device is missing or ambiguous, the scanner is busy, or verification fails. A successful clear reports `full_now=0`. The previous scan's `full_seen` can remain 1 until the next scan attempt.

## Flashing Firmware for RP2040

1. Get `Project_PRISM_RP2040.uf2`.
2. Connect the board (RP2040) to your computer, hold `BOOTSEL` button, and press `RESET`.
3. You will find a small USB drive called `RPI-RP2` pop up, drag the file in.
4. Done! RP2040 will restart automatically.

## Flashing Firmware for CY7C68013A

1. Get `Project_PRISM_CY7C68103A.iic` and `CyUSB Driver And Control Center.zip`.
2. Connect the board (CY7C68013A) to your computer, hold `BOOTSEL` button, and press `RESET`.
3. (If you haven't installed CyUsb driver) A unknown device will pop up in device manager. Right click on it, install driver from the zip file.
4. Open `CyControl.exe`, you should find a `FX2LP No EEPROM Device`. Click `Program` button on the menu bar, choose `FX2` -> `64K`. Select the iic file.
5. Wait for a while, manually reset after flash completed.
