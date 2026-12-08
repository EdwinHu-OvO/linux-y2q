#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Bring up USB CDC ACM only in dracut emergency mode for diagnostics.
mkdir -p /sys/kernel/config
mount -t configfs none /sys/kernel/config 2>/dev/null || true
G=/sys/kernel/config/usb_gadget/y2q
[ -d /sys/kernel/config/usb_gadget ] || exit 0
if [ ! -d "$G/functions/acm.usb0" ]; then
    mkdir -p "$G/strings/0x409" "$G/configs/c.1/strings/0x409" "$G/functions/acm.usb0"
    echo 0x1d6b > "$G/idVendor"
    echo 0x0104 > "$G/idProduct"
    echo y2q-rescue > "$G/strings/0x409/serialnumber"
    echo Samsung > "$G/strings/0x409/manufacturer"
    echo "y2q initrd emergency ACM" > "$G/strings/0x409/product"
    echo "Emergency ACM" > "$G/configs/c.1/strings/0x409/configuration"
    [ -L "$G/configs/c.1/acm.usb0" ] || ln -s "$G/functions/acm.usb0" "$G/configs/c.1/acm.usb0"
fi
for u in /sys/class/udc/*; do
    [ -e "$u" ] || continue
    if [ -z "$(cat "$G/UDC" 2>/dev/null)" ]; then
        basename "$u" > "$G/UDC" 2>/dev/null || true
    fi
    break
done
exit 0
