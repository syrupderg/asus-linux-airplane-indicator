#!/usr/bin/python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Drive the ASUS airplane-mode light (ITE5570 HID controller).

What it shows is set by SHOW in /etc/airplane-led.conf (passed in by systemd):

  airplane            Wi-Fi (and mobile data) blocked and Bluetooth off
  numlock, capslock, scrolllock
  winlock             Windows key locked with Fn+Win
  led:NAME            follow /sys/class/leds/NAME (wildcards allowed)
  file:/PATH          lit unless the file is missing, empty, 0 or off
  on, off             fixed

INVERT=yes swaps lit and unlit. --dry-run prints instead of sending.

Radio and lock states are only read, never changed. Num/Caps/Scroll Lock come from
sysfs and the Windows key lock from the ASUS firmware, so the keyboard itself is never
opened. winlock does open the separate "Asus WMI hotkeys" device, to know when to
check. Its key code alone is not enough: pressing Win while locked sends the same one.
KDE's airplane mode powers
Bluetooth down without rfkill-blocking it, so Bluetooth is judged by whether the
adapter is up.

The chip ignores the output writes hidraw makes and only obeys a HID-over-I2C
SET_REPORT command, so that is sent through i2c-dev. 0 = lit, 1 = off.
"""
import ctypes, errno, fcntl, glob, os, re, select, signal, socket, struct, sys, time

HID_ID = "0018:0000048D:00008051"
DESCRIPTOR = bytes.fromhex(
    "0501090ca10185041500250109c69501750181067507810309c77501910275079103c0")
# The I2C address and inverted value are only confirmed on these boards.
TESTED_BOARDS = {"FA617NSR"}
I2C_RDWR = 0x0707
I2C_ADDR = 0x3A
RFKILL_EVENT = struct.Struct("=IBBBB")  # idx, type, op, soft, hard
RFKILL_DEL = 1
RADIO_TYPES = {1, 5}  # WLAN, WWAN
HCIGETDEVINFO = 0x800448D3
HCI_UP = 1


class Msg(ctypes.Structure):
    _fields_ = [("addr", ctypes.c_uint16), ("flags", ctypes.c_uint16),
                ("len", ctypes.c_uint16), ("buf", ctypes.c_char_p)]


class Rdwr(ctypes.Structure):
    _fields_ = [("msgs", ctypes.POINTER(Msg)), ("nmsgs", ctypes.c_uint32)]


def board_name():
    try:
        with open("/sys/class/dmi/id/board_name") as f:
            return f.read().strip()
    except OSError:
        return "unknown"


def find_bus():
    """Return the /dev/i2c-N holding exactly the expected chip, or None."""
    for path in glob.glob("/sys/class/hidraw/hidraw*/device"):
        try:
            with open(path + "/uevent") as f:
                if "HID_ID=" + HID_ID not in f.read():
                    continue
            with open(path + "/report_descriptor", "rb") as f:
                if f.read() != DESCRIPTOR:
                    continue
        except OSError:
            continue
        m = re.search(r"/i2c-(\d+)/i2c-ITE5570:00/", os.path.realpath(path))
        if m and os.path.exists("/dev/i2c-" + m[1]):
            return "/dev/i2c-" + m[1]
    return None


def packet(lit):
    # command register 5; output report 4, opcode SET_REPORT; data register 6;
    # length 4 (including itself); report id 4; value
    return bytes([5, 0, 0x24, 3, 6, 0, 4, 0, 4, 0 if lit else 1])


def send(bus, lit):
    data = packet(lit)
    msg = Msg(I2C_ADDR, 0, len(data), data)
    fd = os.open(bus, os.O_RDWR | os.O_CLOEXEC)
    try:
        for attempt in range(3):
            try:
                fcntl.ioctl(fd, I2C_RDWR, Rdwr(ctypes.pointer(msg), 1))
                return
            except OSError:
                if attempt == 2:
                    raise
                time.sleep(0.2)
    finally:
        os.close(fd)


def read_events(fd, radios):
    """Apply every queued rfkill event to radios ({idx: blocked})."""
    while True:
        try:
            data = os.read(fd, RFKILL_EVENT.size)
        except BlockingIOError:
            return
        if len(data) < RFKILL_EVENT.size:
            raise OSError("rfkill closed")
        idx, kind, op, soft, hard = RFKILL_EVENT.unpack(data)
        if kind not in RADIO_TYPES:
            continue
        if op == RFKILL_DEL:
            radios.pop(idx, None)
        else:
            radios[idx] = bool(soft or hard)


def bluetooth_on():
    ids = [int(m[1]) for m in (re.fullmatch(r"hci(\d+)", n) for n in
           (os.listdir("/sys/class/bluetooth") if os.path.isdir("/sys/class/bluetooth") else []))
           if m]
    if not ids:
        return False
    with socket.socket(socket.AF_BLUETOOTH, socket.SOCK_RAW, socket.BTPROTO_HCI) as s:
        for i in ids:
            info = bytearray(128)  # struct hci_dev_info: flags is the u32 at offset 16
            struct.pack_into("=H", info, 0, i)
            try:
                fcntl.ioctl(s, HCIGETDEVINFO, info)
            except OSError as e:
                if e.errno == errno.ENODEV:
                    continue
                raise
            if struct.unpack_from("=I", info, 16)[0] & HCI_UP:
                return True
    return False


def resume_timer():
    """A timer that never expires but wakes us when the clock jumps, as on resume."""
    fd = os.timerfd_create(time.CLOCK_REALTIME, flags=os.TFD_NONBLOCK | os.TFD_CLOEXEC)
    arm(fd)
    return fd


def arm(fd):
    os.timerfd_settime(fd, flags=os.TFD_TIMER_ABSTIME | os.TFD_TIMER_CANCEL_ON_SET,
                       initial=2**33)


class Airplane:
    def __init__(self):
        self.fd = os.open("/dev/rfkill", os.O_RDONLY | os.O_NONBLOCK | os.O_CLOEXEC)
        self.radios = {}
        self.timeout = None

    def lit(self):
        read_events(self.fd, self.radios)
        blocked = bool(self.radios) and all(self.radios.values())
        # Bluetooth power changes send no rfkill event, so check it each second,
        # but only while Wi-Fi is blocked. Otherwise sleep until something happens.
        self.timeout = 1000 if blocked else None
        return blocked and not bluetooth_on()


def read_text(path):
    try:
        with open(path) as f:
            return f.read(64).strip()
    except (OSError, UnicodeDecodeError):
        return ""


class Leds:
    """Lit when any matching LED is. sysfs sends no change events, so poll it."""
    fd, timeout = None, 100

    def __init__(self, pattern):
        self.pattern, self.paths, self.rescan_at = pattern, [], 0

    def lit(self):
        now = time.monotonic()
        if now >= self.rescan_at:  # keyboards come and go
            self.paths = glob.glob(f"/sys/class/leds/{self.pattern}/brightness")
            self.rescan_at = now + 2
        return any(read_text(p) not in ("", "0") for p in self.paths)


class WinLock:
    """Asks the firmware (WMI DSTS) whether the Windows key is locked."""
    DEBUGFS = "/sys/kernel/debug/asus-nb-wmi/"
    DEVICE = "0x130024"

    def __init__(self):
        self.fd, self.recheck_at = None, 0
        self.timeout = 5000  # in case something changes it without a key press
        self.query()
        for p in glob.glob("/sys/class/input/event*"):
            if read_text(p + "/device/name") == "Asus WMI hotkeys":
                self.fd = os.open("/dev/input/" + os.path.basename(p),
                                  os.O_RDONLY | os.O_NONBLOCK | os.O_CLOEXEC)
                break

    def query(self):
        with open(self.DEBUGFS + "dev_id", "w") as f:
            f.write(self.DEVICE)
        with open(self.DEBUGFS + "dsts") as f:
            value = int(f.read().rsplit("=", 1)[1], 16)
        if not value & 0x10000:
            raise OSError(errno.ENODEV, "Windows key lock not supported by this firmware")
        return not value & 1  # 1 = Windows key enabled

    def lit(self):
        now = time.monotonic()
        try:
            while self.fd is not None and os.read(self.fd, 24 * 64):
                self.recheck_at = now + 0.3  # the state may lag behind the key press
        except BlockingIOError:
            pass
        self.timeout = 300 if now < self.recheck_at else 5000
        return self.query()


class File:
    fd, timeout = None, 250

    def __init__(self, path):
        self.path = path

    def lit(self):
        return read_text(self.path).lower() not in ("", "0", "off")


class Fixed:
    fd = timeout = None

    def __init__(self, value):
        self.value = value

    def lit(self):
        return self.value


def make_source(show):
    kind, _, arg = show.partition(":")
    if show == "airplane":
        return Airplane()
    if show in ("numlock", "capslock", "scrolllock"):
        return Leds("*::" + show)
    if show == "winlock":
        return WinLock()
    if show in ("on", "off"):
        return Fixed(show == "on")
    if kind == "led" and arg and "/" not in arg:
        return Leds(arg)
    if kind == "file" and arg.startswith("/"):
        return File(arg)
    return None


def yes(name):
    return os.environ.get(name, "").strip().lower() in ("1", "yes", "true", "on")


def run(source, timer, set_light, invert=False):
    lit = resend_at = None
    poll = select.poll()
    poll.register(timer, select.POLLIN)
    if source.fd is not None:
        poll.register(source.fd, select.POLLIN)
    while True:
        want = source.lit() != invert
        if want != lit:
            set_light(want)
            lit = want
        timeout = source.timeout
        if resend_at is not None:
            left = max(0, resend_at - time.monotonic()) * 1000
            timeout = left if timeout is None else min(timeout, left)
        ready = {fd for fd, _ in poll.poll(timeout)}
        if timer in ready:
            try:
                os.read(timer, 8)
            except OSError as e:
                if e.errno not in (errno.ECANCELED, errno.EAGAIN):
                    raise
            arm(timer)
            # The chip may forget its state in sleep: resend now and once it has settled.
            lit, resend_at = None, time.monotonic() + 3
        elif resend_at is not None and time.monotonic() >= resend_at:
            lit, resend_at = None, None


def main():
    dry = sys.argv[1:] == ["--dry-run"]
    if sys.argv[1:] and not dry:
        sys.exit(__doc__)
    if board_name() not in TESTED_BOARDS and not yes("FORCE"):
        # Exit cleanly so systemd does not retry.
        print(f"Untested laptop ({board_name()}); nothing was sent. "
              "Set FORCE=yes in /etc/airplane-led.conf to try anyway.")
        return
    show = os.environ.get("SHOW", "").strip() or "airplane"
    try:
        source = make_source(show)
    except OSError as e:
        print(f"SHOW={show} is not available: {e}", file=sys.stderr)
        sys.exit(2)
    if source is None:
        print(f"Unknown SHOW={show!r} in /etc/airplane-led.conf", file=sys.stderr)
        sys.exit(2)
    for _ in range(30):
        bus = find_bus()
        if bus:
            break
        time.sleep(1)
    else:
        sys.exit("Airplane light controller not found; nothing was sent.")
    print(f"Controller on {bus}, showing {show}", flush=True)

    def set_light(lit):
        if not dry:
            send(bus, lit)
        print("light", "on" if lit else "off", flush=True)

    signal.signal(signal.SIGTERM, lambda *_: sys.exit(0))
    try:
        run(source, resume_timer(), set_light, yes("INVERT"))
    except KeyboardInterrupt:
        pass
    finally:
        set_light(False)


if __name__ == "__main__":
    main()
