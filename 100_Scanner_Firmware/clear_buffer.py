"""Discard unread PRISM image data after stopping the scan and warmup."""

import argparse
from contextlib import contextmanager

try:
    import libusb_package
    import usb.core
    import usb.util
except ImportError:
    raise SystemExit("Install dependencies with python -m pip install pyusb libusb-package")


VID = 0x1D50
RP2040_PID = 0x619D
FX2_PID = 0x619C
PREPARE_BUFFER_CLEAR = 0x35
GET_FIFO_STATUS = 0x34
CLEAR_EP2_FIFO = 0x35
TIMEOUT_MS = 1000


@contextmanager
def claim(pid):
    devices = list(libusb_package.find(find_all=True, idVendor=VID, idProduct=pid))
    if len(devices) != 1:
        raise RuntimeError(f"Expected one {VID:04X}:{pid:04X} device, found {len(devices)}")
    device = devices[0]
    try:
        usb.util.claim_interface(device, 0)
        yield device
    finally:
        usb.util.dispose_resources(device)


def command(rp, opcode, response_size):
    request = bytes([0xA5, opcode, 0, 0])
    if rp.write(0x01, request, timeout=TIMEOUT_MS) != len(request):
        raise RuntimeError("Incomplete RP2040 command")
    reply = bytes(rp.read(0x81, 64, timeout=TIMEOUT_MS))
    if reply == bytes([0x5A, opcode, 0xE6, 0, 0]):
        raise RuntimeError("Scanner busy. Stop scanning and warmup before clearing the buffer.")
    if reply[:5] != bytes([0x5A, opcode, 0, response_size, 0]) or len(reply) != 5 + response_size:
        raise RuntimeError(f"Unexpected RP2040 response {reply.hex()}. Check the firmware.")
    return reply[5:]


def clear_buffer():
    # Hold both interfaces from the idle check through readback.
    with claim(RP2040_PID) as rp, claim(FX2_PID) as fx2:
        command(rp, PREPARE_BUFFER_CLEAR, 0)
        try:
            transferred = fx2.ctrl_transfer(0x40, CLEAR_EP2_FIFO, 0, 0, b"", timeout=TIMEOUT_MS)
        except usb.core.USBError as exc:
            raise RuntimeError(f"FX2 clear unconfirmed. Check the FX2 firmware and IFCLK. {exc}") from exc
        if transferred != 0:
            raise RuntimeError("Unexpected FX2 control transfer result")

        # Only the FX2 can confirm EMPTY. GPIO22 independently reports FULL.
        print("FX2 confirmed EP2 empty.")
        full_now, full_seen = command(rp, GET_FIFO_STATUS, 2)
        if full_now or full_seen > 1:
            raise RuntimeError(f"Check FLAGD on GPIO22. full_now={full_now}, full_seen={full_seen}")
        print(f"RP2040 full_now={full_now}, full_seen={full_seen} (last scan).")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.parse_args()
    try:
        clear_buffer()
    except (RuntimeError, usb.core.USBError, usb.core.NoBackendError) as error:
        parser.exit(1, f"{error}\n")
