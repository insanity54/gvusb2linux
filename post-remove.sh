#!/bin/sh
# DKMS POST_REMOVE hook.
set -eu

rm -f /etc/modprobe.d/gvusb2.conf
