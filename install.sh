#!/bin/sh
# sudo ./install.sh            build and install the driver and the magicmouse command
# sudo ./install.sh --remove   go back to the driver your distribution ships
set -eu
cd "$(dirname "$0")"
name=magicmouse; version=1.0; src=/usr/src/$name-$version

[ "$(id -u)" = 0 ] || { echo "run it with sudo" >&2; exit 1; }
command -v dkms >/dev/null || { echo "install dkms and your kernel's headers first, see README.md" >&2; exit 1; }

if [ -n "$(dkms status "$name/$version")" ]; then dkms remove "$name/$version" --all; fi

if [ "${1:-}" = --remove ]; then
	rm -rf "$src"
	rm -f /usr/local/bin/magicmouse /etc/modprobe.d/magicmouse.conf
else
	mkdir -p "$src"
	cp hid-magicmouse.c compat.h Makefile dkms.conf "$src/"
	# Stops here when it does not build. The old driver then stays in use.
	dkms install "$name/$version"
	install -m 755 magicmouse /usr/local/bin/magicmouse
fi

modprobe -r hid_magicmouse || { echo "installed, reboot to use it"; exit 0; }
modprobe hid_magicmouse
echo "done"
