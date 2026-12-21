#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail
cd "$(dirname "$0")"
if [[ $EUID != 0 ]]; then
    echo 'Run once with sudo: sudo ./install-udev.sh' >&2
    exit 1
fi
command -v udevadm >/dev/null
install -m 0644 udev/70-diskos-maskrom.rules /etc/udev/rules.d/70-diskos-maskrom.rules
udevadm control --reload-rules
udevadm trigger --subsystem-match=usb --attr-match=idVendor=a108 --attr-match=idProduct=eaef
echo 'diskOS udev rule installed. Reconnect the Disc in mask-ROM mode.'
