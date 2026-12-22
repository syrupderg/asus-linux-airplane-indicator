#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Drive the airplane-mode light on the ITE5570 HID controller. Never touches rfkill.

  sudo python3 led-test.py          blink 3 times (3s on, 1s off), finish off
  sudo python3 led-test.py on|off   set the light and leave it

The chip only obeys a real HID-over-I2C SET_REPORT command. hidraw cannot send one
here (the kernel turns it into a plain output write, which the chip ignores), so it
goes via i2c-dev. The value is inverted: 0 lights the LED, 1 turns it off.
"""
import ctypes, fcntl, glob, os, re, subprocess, sys, time

I2C_RDWR = 0x0707
I2C_ADDR = 0x3A  # from the firmware's _CRS, confirmed in the I2C trace
HID_ID = "0018:0000048D:00008051"
# Wireless Radio Controls collection, report 4, with an LED output (usage 0xC7)
DESCRIPTOR = bytes.fromhex(
    "0501090ca1018504150025010 9c6950175018106750781 0309c7750191027507 9103c0".replace(" ", ""))


def find():
    for path in glob.glob("/sys/class/hidraw/hidraw*"):
        with open(path + "/device/uevent") as f:
            if "HID_ID=" + HID_ID not in f.read():
                continue
        with open(path + "/device/report_descriptor", "rb") as f:
            if f.read() == DESCRIPTOR:
                return "/dev/" + os.path.basename(path)
    sys.exit("Airplane light controller not found; nothing was sent.")


class Msg(ctypes.Structure):
    _fields_ = [("addr", ctypes.c_uint16), ("flags", ctypes.c_uint16),
                ("len", ctypes.c_uint16), ("buf", ctypes.c_char_p)]


class Rdwr(ctypes.Structure):
    _fields_ = [("msgs", ctypes.POINTER(Msg)), ("nmsgs", ctypes.c_uint32)]


def set_report_packet(on):
    # command register 5; output report (2) id 4, opcode SET_REPORT (3);
    # data register 6; length 4 (including itself); report id 4; value (0 = lit)
    return bytes([5, 0, 0x24, 3, 6, 0, 4, 0, 4, int(not on)])


def open_bus(dev):
    path = os.path.realpath(f"/sys/class/hidraw/{os.path.basename(dev)}/device")
    m = re.search(r"/i2c-(\d+)/i2c-ITE5570:00/", path)
    if not m:
        sys.exit("Unexpected device path; nothing was sent.")
    bus = "/dev/i2c-" + m[1]
    if not os.path.exists(bus):
        subprocess.run(["modprobe", "i2c-dev"], check=True)
        time.sleep(0.5)
    print("Bus:", bus)
    return os.open(bus, os.O_RDWR)


def i2c_write(fd, data):
    msg = Msg(I2C_ADDR, 0, len(data), data)
    fcntl.ioctl(fd, I2C_RDWR, Rdwr(ctypes.pointer(msg), 1))


def radios():
    state = {}
    for p in sorted(glob.glob("/sys/class/rfkill/rfkill*")):
        vals = [open(f"{p}/{n}").read().strip() for n in ("type", "name", "soft", "hard")]
        state[" ".join(vals[:2])] = f"soft={vals[2]} hard={vals[3]}"
    return state


def main():
    args = sys.argv[1:]
    args = [a for a in args if a != "--set-report"]  # now always used
    mode = args[0] if args else "blink"
    if mode not in ("blink", "on", "off", "find"):
        sys.exit(__doc__)
    dev = find()
    print("Controller:", dev)
    if mode == "find":
        return
    before = radios()
    fd = open_bus(dev)

    def light(on):
        i2c_write(fd, set_report_packet(on))
        print("light", "ON" if on else "OFF", flush=True)

    try:
        if mode == "blink":
            try:
                for _ in range(3):
                    light(True)
                    time.sleep(3)
                    light(False)
                    time.sleep(1)
            finally:
                light(False)
        else:
            light(mode == "on")
    finally:
        os.close(fd)
    after = radios()
    print("Radios:", after)
    print("Radios unchanged" if before == after else f"WARNING: radios changed, were {before}")


main()
