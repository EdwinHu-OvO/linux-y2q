#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Emergency-only USB CDC ACM gadget bring-up for Samsung y2q initramfs diagnostics.

check() {
    return 0
}

depends() {
    echo base
    return 0
}

install() {
    inst_simple "$moddir/y2q-emergency-acm.sh" /usr/sbin/y2q-emergency-acm
    inst_hook emergency 10 "$moddir/y2q-emergency-acm.sh"
    if dracut_module_included "systemd"; then
        mkdir -p "${initdir}/etc/systemd/system/emergency.service.d"
        cat > "${initdir}/etc/systemd/system/emergency.service.d/y2q-acm.conf" <<'EOF'
[Service]
ExecStartPre=-/usr/sbin/y2q-emergency-acm
EOF
    fi
}
