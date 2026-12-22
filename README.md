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

(Without systemd, restart the service the way your init system does.)

Use `file:` to control the light from your own scripts. With `SHOW=file:/run/my-light`:

```bash
echo 1 | sudo tee /run/my-light
```

Under systemd, the service cannot see files in `/home`, `/tmp` or `/var/tmp`.

It only reads these states and never changes them. The service never opens
your keyboard or sees what you type. `winlock` does listen to the separate ASUS hotkey
device, and needs debugfs, which kernel lockdown (often used with Secure Boot) blocks.

## Install

It is one small C program that needs nothing but the C library and a Linux kernel with
rfkill and i2c-dev.

On Arch Linux, install `asus-linux-airplane-indicator` from the AUR, then run:

```bash
sudo systemctl enable --now airplane-led.service
```

On other distributions, you need `make`, a C compiler and the Linux headers. Build it:

```bash
make
```

Then install it for your init system and start it:

| Init system | Install | Start now and at boot |
| --- | --- | --- |
| systemd | `sudo make install-systemd` | `sudo systemctl daemon-reload && sudo systemctl enable --now airplane-led` |
| OpenRC (untested) | `sudo make install-openrc` | `sudo rc-update add airplane-led && sudo rc-service airplane-led start` |
| runit (untested) | `sudo make install-runit` | link `/etc/sv/airplane-led` into your service directory |

For anything else, use `sudo make install` and have your system run `airplane-led` as
root at boot. `make static` builds a program that does not even need the C library.

To remove it, disable the service and run `sudo make uninstall`.

## Other ASUS laptops

Only the FA617NSR is tested, so the service does nothing on other models. The light
is driven by an ITE5570 chip (`048D:8051`), which other models may also have, but the
chip's address or on/off values could differ.

To check for the chip without sending anything to it:

```bash
airplane-led find
```

If it is found, this blinks the light three times. It sends raw I2C commands to the
chip, so use it at your own risk:

```bash
sudo airplane-led test
```

If the light blinks, open an issue with the output of `airplane-led find`. To run the
service on an untested model, set `FORCE=yes` in `/etc/airplane-led.conf`.

## How it works

The chip describes itself as a HID "wireless radio control" with one light output, but
it ignores the output writes Linux makes through hidraw. It only obeys a HID-over-I2C
`SET_REPORT` command, so the service sends that through i2c-dev. The value is inverted:
0 lights the indicator and 1 turns it off.

## License

GPL-3.0-or-later
