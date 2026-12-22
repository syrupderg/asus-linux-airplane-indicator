# asus-linux-airplane-indicator

Makes the airplane mode light work on Linux on the ASUS TUF Gaming A16 (FA617NSR),
and lets you use it for something else, such as Num Lock.

## Choose what the light shows

Edit `/etc/airplane-led.conf`:

```sh
SHOW=numlock
```

| `SHOW=` | The light is on when |
| --- | --- |
| `airplane` (default) | Wi-Fi and mobile data are blocked and Bluetooth is off |
| `numlock`, `capslock`, `scrolllock` | that lock is on |
| `winlock` | the Windows key is locked with Fn+Win |
| `led:NAME` | the light `/sys/class/leds/NAME` is on (wildcards allowed) |
| `file:/PATH` | the file contains anything except `0` or `off` |
| `on`, `off` | always, never |

`INVERT=yes` swaps on and off. Then apply it:

```bash
sudo systemctl restart airplane-led
```

Use `file:` to control the light from your own scripts. With `SHOW=file:/run/my-light`:

```bash
echo 1 | sudo tee /run/my-light
```

The service cannot see files in `/home`, `/tmp` or `/var/tmp`.

It only reads these states and never changes them. The service never opens
your keyboard or sees what you type. `winlock` does listen to the separate ASUS hotkey
device, and needs debugfs, which kernel lockdown (often used with Secure Boot) blocks.

## Install

On Arch Linux, install `asus-linux-airplane-indicator` from the AUR, then run:

```bash
sudo systemctl enable --now airplane-led.service
```

On other distributions (needs systemd and Python 3.13 or newer):

```bash
sudo bash install.sh
```

`sudo bash uninstall.sh` removes a manual install.

## Other ASUS laptops

Only the FA617NSR is tested, so the service does nothing on other models. The light
is driven by an ITE5570 chip (`048D:8051`), which other models may also have, but the
chip's address or on/off values could differ.

To check for the chip without sending anything to it:

```bash
python3 led-test.py find
```

If it is found, `sudo python3 led-test.py` blinks the light three times. This sends
raw I2C commands to the chip, so use it at your own risk. If the light blinks, open an
issue with the output of `cat /sys/class/dmi/id/board_name`.

To run the service on an untested model, set `FORCE=yes` in `/etc/airplane-led.conf`.

## How it works

The chip describes itself as a HID "wireless radio control" with one light output, but
it ignores the output writes Linux makes through hidraw. It only obeys a HID-over-I2C
`SET_REPORT` command, so the service sends that through i2c-dev. The value is inverted:
0 lights the indicator and 1 turns it off.

## License

GPL-3.0-or-later
