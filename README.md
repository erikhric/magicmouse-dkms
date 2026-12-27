# magicmouse-dkms

The Linux driver for the Apple Magic Mouse, with

- **momentum**: flick, and the page glides on and slows down. A touch or a click stops it.
- **desktop swipe**: slide two fingers left or right to switch desktops, like on macOS. The desktops follow your fingers.
- **faster scrolling**: twice the distance of the stock default, adjustable.
- **a narrower middle button**: the stock driver makes the centre 30 % of the mouse a middle click, which on Linux
  pastes. Here it is 13 %, adjustable, or off.
- **live touch data** as JSON, to build your own gestures.

It is the `hid-magicmouse` driver from the kernel with these additions, so it needs no background program and works the
same in X11, Wayland and every application. DKMS builds it again for each new kernel.

## Install

You need a kernel from 6.6 on, `dkms` and the kernel's headers:

    sudo apt install dkms linux-headers-amd64      # Debian
    sudo apt install dkms linux-headers-generic    # Ubuntu
    sudo dnf install dkms kernel-devel             # Fedora
    sudo pacman -S dkms linux-headers              # Arch

    git clone https://github.com/erikhric/magicmouse-dkms
    cd magicmouse-dkms
    sudo ./install.sh

`sudo ./install.sh --remove` brings your distribution's driver back. With Secure Boot on, DKMS has to sign the module
with a key you have enrolled, see your distribution's DKMS documentation.

## Settings

    magicmouse                                              # show them
    sudo magicmouse set scroll_speed=52 momentum_ms=500     # change them, now and after a reboot

| Setting | Default | |
|---|---|---|
| `scroll_speed` | 48 | 0 to 63. The stock driver has 32. The steps get bigger towards 63: 56 is twice as fast as 48. |
| `momentum_ms` | 325 | How long a flick keeps scrolling. 0 turns it off. |
| `swipe_speed` | 100 | Two-finger swipe between desktops, in percent. 200 needs half the distance, 0 turns it off. |
| `middle_button_start`, `middle_button_stop` | -150, 150 | Edges of the middle button. The surface goes from -1100 to 1258. |
| `emulate_3button` | 1 | 0 means no middle button at all. |
| `scroll_acceleration` | 0 | 1 makes repeated flicks scroll faster. |
| `emulate_scroll_wheel` | 1 | 0 turns scrolling off, for example when your own program does it. Reconnect the mouse after changing it. |

## Desktop swipe

The driver adds a small virtual touchpad, "Magic Mouse desktop swipe", and turns two fingers that slide sideways into a
three-finger swipe on it. KDE Plasma 6 and GNOME on Wayland switch desktops with that and need no setup, only a second
desktop. Other compositors and X11 have to be told what a three-finger swipe does. Not a swipe: one finger resting, a
button held down, or the mouse itself moving.

## What the mouse can tell you

The top of the mouse is a multitouch surface. `sudo magicmouse touches` prints one line per report:

    {"t": 1767.123, "fingers": [{"id": 7, "size": 80, "angle": 0, "x": 123, "y": -456}], "buttons": ["left"], "dx": 3}

| | |
|---|---|
| Fingers | up to 15 in one report, each with its own id from touch to lift |
| `x`, `y` | -1100 (left) to 1258, and -1589 (front) to 2047 |
| `size`, `angle` | how large the contact is and which way the finger points |
| `buttons`, `dx`, `dy` | there is one physical switch. Left, middle and right come from where the finger is. |
| `wheel`, `hwheel` | what the driver made of it, 120 is one step of a normal wheel |
| Battery | `/sys/class/power_supply/hid-*-battery/capacity` |

It has no force sensor, haptics, light or speaker.

Programs can read the same data without this tool: it is a standard Linux multitouch event device
(`ABS_MT_POSITION_X` and so on).

## Limits

- The page under the pointer scrolls. If you move the pointer to another window during the glide, that one goes on.
- Pressing Ctrl during the glide zooms in most applications, as the driver cannot see the keyboard.
- If your desktop is set to turn touchpads off while a mouse is connected, the desktop swipe is off too.
- Tested with a simulated Magic Mouse 2 on every change (`test_driver.py`). The first Magic Mouse and the USB-C model use
  the same code but have not been tried.
- The module replaces the kernel's driver for the Magic Trackpads too. Nothing was changed for them.

[magic-mouse-linux](https://github.com/andersonleite/magic-mouse-linux) does momentum in a background program instead,
with a dead zone and rest detection, and no kernel module.

## Licence

GPL-2.0-or-later, like the kernel driver by Michael Poole, Chase Douglas and others. See `COPYING`.
