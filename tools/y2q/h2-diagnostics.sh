#!/bin/busybox sh
# SPDX-License-Identifier: GPL-2.0-only
# Finite, read-only Linux diagnostics. Run through the H2 ACM collector.
export PATH=/bin:/sbin:/usr/bin:/usr/sbin
file() {
    [ -r "$1" ] || return 0
    echo "FILE:$1"
    cat "$1"
    echo "READ_STATUS:$?"
    echo
}
case "$1" in
identity)
    uname -a
    date -u
    for f in /proc/sys/kernel/random/boot_id /proc/uptime /proc/cmdline \
             /proc/mounts /proc/meminfo /proc/fb /proc/driver/rtc; do file "$f"; done
    sha256sum /sys/firmware/fdt
    ;;
bindings)
    file /sys/kernel/debug/devices_deferred
    for bus in platform spmi amba; do
        for d in /sys/bus/$bus/devices/*; do
            [ -e "$d" ] || continue
            echo "DEVICE:$bus:${d##*/}"
            echo "OF:$(readlink "$d/of_node")"
            echo "DRIVER:$(readlink "$d/driver")"
            file "$d/waiting_for_supplier"
            for link in "$d"/supplier:*; do
                [ -L "$link" ] || continue
                echo "SUPPLIER:$(readlink "$link")"
            done
        done
    done
    ;;
cpu)
    for f in /proc/cpuinfo /proc/interrupts /proc/softirqs \
             /sys/devices/system/cpu/online /sys/devices/system/cpu/possible \
             /sys/devices/system/cpu/present \
             /sys/devices/system/cpu/cpuidle/current_driver \
             /sys/devices/system/cpu/cpuidle/current_governor_ro \
             /sys/devices/system/clocksource/clocksource0/current_clocksource; do file "$f"; done
    for f in /sys/devices/system/cpu/cpu*/cpuidle/state*/*; do
        [ -f "$f" ] && file "$f"
    done
    ;;
power)
    for f in /sys/kernel/debug/pm_genpd/pm_genpd_summary \
             /sys/kernel/debug/regulator/regulator_summary \
             /sys/kernel/debug/clk/clk_summary \
             /sys/kernel/debug/interconnect/interconnect_summary; do file "$f"; done
    for d in /sys/bus/platform/devices/1d84000.ufshc \
             /sys/bus/platform/devices/1d87000.phy \
             /sys/bus/platform/devices/a6f8800.usb \
             /sys/bus/platform/devices/a600000.usb \
             /sys/bus/platform/devices/88e3000.phy; do
        for f in "$d"/power/runtime_* "$d"/power/control; do file "$f"; done
    done
    found=0
    for d in /sys/class/power_supply/*; do
        [ -e "$d" ] || continue
        file "$d/uevent"
        found=1
    done
    [ "$found" = 1 ] || echo 'POWER_MEASUREMENT_UNAVAILABLE: no power_supply telemetry; state/counters are not watts'
    ;;
storage)
    df -k /newroot
    for d in /sys/class/block/sd*; do
        file "$d/uevent"
        file "$d/device/vendor"
        file "$d/device/model"
        file "$d/device/rev"
        file "$d/stat"
    done
    # Existing UFS sysfs queries only; no raw register or address scanning.
    for host in /sys/bus/platform/devices/1d84000.ufshc; do
        for group in device_descriptor geometry_descriptor health_descriptor \
                     attributes flags; do
            for f in "$host/$group"/*; do
                [ -f "$f" ] || continue
                file "$f"
            done
        done
        for f in "$host"/wb_on "$host"/auto_hibern8 "$host"/*pm_level; do file "$f"; done
    done
    for f in /sys/kernel/debug/ufshcd/*/stats \
             /sys/class/udc/*/state /sys/class/udc/*/current_speed; do file "$f"; done
    ;;
*) echo 'Usage: h2-diagnostics.sh identity|bindings|cpu|power|storage' >&2; exit 2 ;;
esac
exit 0
