#!/bin/sh
# DKMS POST_INSTALL hook: keep snd-usb-audio away from the GV-USB2.
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)

install -D -m 0644 "$script_dir/gvusb2-modprobe.conf" /etc/modprobe.d/gvusb2.conf
