#!/bin/busybox sh
# SPDX-License-Identifier: GPL-2.0-only
# Sourced by /init only for y2q.usb_debug=1. No raw MMIO or role changes.

count_usb_devs() {
    set -- /sys/bus/usb/devices/*/idVendor
    if [ -r "$1" ]; then
        echo "$#"
    else
        echo 0
    fi
}

usb_debug_heartbeat() {
    G=/sys/kernel/config/usb_gadget/y2q
    # Push initial screen status below S20+ top rounded display corners.
    if [ -w /dev/tty0 ]; then
        printf '\n\n\n\n\n\n=== y2q H3-A1 USB/Type-C live monitor ===\n' > /dev/tty0 2>/dev/null || true
    fi
    while :; do
        read -r alive_uptime alive_idle < /proc/uptime
        alive_state=unregistered
        alive_speed=unknown
        first_udc=""
        for alive_udc in /sys/class/udc/*; do
            [ -r "$alive_udc/state" ] || continue
            first_udc=${alive_udc##*/}
            alive_state=$(cat "$alive_udc/state" 2>/dev/null)
            alive_speed=$(cat "$alive_udc/current_speed" 2>/dev/null)
        done
        # Auto-rebind configfs ACM gadget if UDC appeared/reappeared after DRP Host->Device switch.
        if [ -n "$first_udc" ] && [ -w "$G/UDC" ]; then
            bound_udc=$(cat "$G/UDC" 2>/dev/null)
            if [ -z "$bound_udc" ]; then
                echo "$first_udc" > "$G/UDC" 2>/dev/null && \
                    echo "CDC ACM: re-bound $first_udc after role switch"
            fi
        fi
        tc_orient=$(cat /sys/class/typec/port0/orientation 2>/dev/null)
        tc_drole=$(cat /sys/class/typec/port0/data_role 2>/dev/null)
        tc_prole=$(cat /sys/class/typec/port0/power_role 2>/dev/null)
        host_devs=$(count_usb_devs)
        status_line="Y2Q ALIVE: up=$alive_uptime UDC=$alive_state/$alive_speed TC=${tc_orient:-?}/${tc_drole:-?}/${tc_prole:-?} usb_devs=$host_devs"
        echo "$status_line"
        if [ -w /dev/tty0 ]; then
            printf '%s\n' "$status_line" > /dev/tty0 2>/dev/null || true
        fi
        sleep 5
    done
}

setup_usb_trace() {
    TRACE=/sys/kernel/tracing
    mkdir -p "$TRACE"
    mount -t tracefs tracefs "$TRACE" || {
        echo 'Y2Q TRACE: tracefs unavailable'
        return 0
    }
    # Preserve boot-time power/clock events before enabling busy USB traces.
    cat "$TRACE/trace" > /run/y2q/boot-resource-trace.log
    echo 1024 > "$TRACE/buffer_size_kb"
    for event in dwc3/dwc3_event dwc3/dwc3_ctrl_req \
                 dwc3/dwc3_set_prtcap dwc3/dwc3_gadget_generic_cmd \
                 dwc3/dwc3_gadget_ep_cmd gadget; do
        if [ -e "$TRACE/events/$event/enable" ]; then
            echo 1 > "$TRACE/events/$event/enable"
        else
            echo "Y2Q TRACE: missing event $event"
        fi
    done
    echo 1 > "$TRACE/tracing_on"
    echo 'Y2Q TRACE: USB events enabled before gadget bind (1 MiB per CPU)'
}

usb_debug_state() {
    echo "uptime: $(cat /proc/uptime)"
    echo "cmdline: $(cat /proc/cmdline)"
    echo '--- processes ---'
    ps
    echo '--- UDC ---'
    for diag_udc in /sys/class/udc/*; do
        [ -e "$diag_udc" ] || continue
        for diag_attr in state current_speed maximum_speed function uevent; do
            echo "$diag_udc/$diag_attr:"
            dump_file "$diag_udc/$diag_attr"
        done
    done
    echo '--- runtime PM ---'
    for diag_dev in a6f8800.usb a600000.usb 88e3000.phy 88e8000.phy 1d84000.ufshc 1d87000.phy af00000.clock-controller; do
        for diag_attr in control runtime_status runtime_active_time runtime_suspended_time; do
            diag_path="/sys/bus/platform/devices/$diag_dev/power/$diag_attr"
            echo "$diag_path:"
            dump_file "$diag_path"
        done
    done
    echo '--- interrupts ---'
    cat /proc/interrupts
    echo '--- diskstats ---'
    cat /proc/diskstats
    echo '--- mounts ---'
    cat /proc/mounts
    echo '--- framebuffer and consoles ---'
    for diag_path in /proc/fb /proc/consoles \
        /sys/class/tty/console/active /sys/class/tty/tty0/active \
        /sys/class/graphics/fb0/name /sys/class/graphics/fb0/virtual_size \
        /sys/class/graphics/fb0/bits_per_pixel /sys/class/graphics/fb0/stride \
        /sys/class/graphics/fb0/mode /sys/class/graphics/fb0/modes \
        /sys/class/graphics/fb0/blank /sys/class/graphics/fb0/state \
        /sys/class/vtconsole/vtcon*/name /sys/class/vtconsole/vtcon*/bind; do
        [ -r "$diag_path" ] || continue
        echo "$diag_path:"
        dump_file "$diag_path"
    done
    echo '--- display power domains and shared supplies ---'
    dump_file /sys/kernel/debug/pm_genpd/pm_genpd_summary
    dump_file /sys/kernel/debug/regulator/regulator_summary
    echo '--- deferred probes ---'
    dump_file /sys/kernel/debug/devices_deferred
    echo '--- typec ---'
    for diag_tc in /sys/class/typec/port*; do
        [ -e "$diag_tc" ] || continue
        for diag_attr in orientation data_role power_role power_operation_mode supports_usb_power_delivery usb_power_delivery_revision; do
            [ -r "$diag_tc/$diag_attr" ] || continue
            echo "${diag_tc##*/}/$diag_attr=$(cat "$diag_tc/$diag_attr" 2>/dev/null)"
        done
    done
    echo '--- USB host devices ---'
    for diag_udev in /sys/bus/usb/devices/*; do
        [ -r "$diag_udev/idVendor" ] || continue
        echo "${diag_udev##*/}: vid=$(cat "$diag_udev/idVendor" 2>/dev/null) pid=$(cat "$diag_udev/idProduct" 2>/dev/null) spd=$(cat "$diag_udev/speed" 2>/dev/null) cls=$(cat "$diag_udev/bDeviceClass" 2>/dev/null) mfg=$(cat "$diag_udev/manufacturer" 2>/dev/null) prod=$(cat "$diag_udev/product" 2>/dev/null)"
    done
    echo '--- SCSI/USB block devices ---'
    for diag_blk in /sys/class/block/sd*; do
        [ -e "$diag_blk" ] || continue
        bname=${diag_blk##*/}
        bsize=$(cat "$diag_blk/size" 2>/dev/null)
        bvend=$(cat "$diag_blk/device/vendor" 2>/dev/null)
        bmod=$(cat "$diag_blk/device/model" 2>/dev/null)
        brem=$(cat "$diag_blk/removable" 2>/dev/null)
        bpart=$(sed -n 's/^PARTNAME=//p' "$diag_blk/uevent" 2>/dev/null)
        echo "$bname: sectors=$bsize rem=$brem vend=$bvend model=$bmod part=$bpart"
    done
    echo '--- input devices ---'
    if [ -x /bin/h3-probe ]; then
        /bin/h3-probe keys 0 2>&1 || true
    fi
    echo '--- power_supply ---'
    for diag_ps in /sys/class/power_supply/*; do
        [ -e "$diag_ps" ] || continue
        echo "$diag_ps/uevent:"
        dump_file "$diag_ps/uevent"
    done
    echo '--- thermal zones ---'
    for diag_tz in /sys/class/thermal/thermal_zone*; do
        [ -e "$diag_tz" ] || continue
        echo "${diag_tz##*/}: type=$(cat "$diag_tz/type" 2>/dev/null) temp=$(cat "$diag_tz/temp" 2>/dev/null)"
    done
    echo '--- cpufreq ---'
    for diag_pol in /sys/devices/system/cpu/cpufreq/policy*; do
        [ -e "$diag_pol" ] || continue
        echo "${diag_pol##*/}: gov=$(cat "$diag_pol/scaling_governor" 2>/dev/null) cur=$(cat "$diag_pol/scaling_cur_freq" 2>/dev/null) hw=$(cat "$diag_pol/cpuinfo_cur_freq" 2>/dev/null)"
    done
}

usb_debug_capture() {
    # The capture worker may block on a broken storage/controller driver;
    # heartbeat and ACM shell remain separate processes.
    CAPTURE_BASE=/run/y2q
    if [ "$ROOT_MOUNTED" = 1 ]; then
        CAPTURE_BASE=/newroot/var/log/y2q
    fi
    mkdir -p "$CAPTURE_BASE" || return 1
    boot_id=$(cat /proc/sys/kernel/random/boot_id 2>/dev/null)
    [ -n "$boot_id" ] || boot_id=unknown
    CAPTURE="$CAPTURE_BASE/usb-$boot_id"
    # Refuse to overwrite evidence even without a working clock/boot_id.
    while [ -e "$CAPTURE" ]; do CAPTURE="$CAPTURE-next"; done
    mkdir "$CAPTURE" || return 1
    echo "Y2Q CAPTURE: $CAPTURE (13 samples, about 2 minutes; heartbeat continues)"
    cp /run/y2q/pstore.log "$CAPTURE/previous-pstore.log"
    cp /run/y2q/boot-resource-trace.log "$CAPTURE/boot-resource-trace.log"
    dump_probe_state > "$CAPTURE/bindings.log" 2>&1
    for sample in 00 01 02 03 04 05 06 07 08 09 10 11 12; do
        echo "Y2Q CAPTURE: sample=$sample begin uptime=$(cat /proc/uptime)"
        usb_debug_state > "$CAPTURE/$sample-state.log" 2>&1
        dmesg > "$CAPTURE/$sample-dmesg.log" 2>&1
        if [ -r /sys/kernel/tracing/trace ]; then
            cat /sys/kernel/tracing/trace > "$CAPTURE/$sample-usb-trace.log" 2>&1
        fi
        # The driver's debugfs access handles clocks/runtime PM. It may
        # resume the core; state/IRQ snapshots above precede that access.
        for diag_dwc in /sys/kernel/debug/usb/*.usb; do
            [ -d "$diag_dwc" ] || continue
            echo "Y2Q CAPTURE: sample=$sample reading DWC3 debugfs"
            {
                echo "$diag_dwc/link_state:"
                cat "$diag_dwc/link_state"
                echo "$diag_dwc/regdump:"
                cat "$diag_dwc/regdump"
            } > "$CAPTURE/$sample-${diag_dwc##*/}.log" 2>&1
        done
        sync
        echo "Y2Q SAVED: sample=$sample uptime=$(cat /proc/uptime)"
        sleep 10
    done
    echo "Y2Q CAPTURE: complete at $CAPTURE; heartbeat and ACM shell remain active"
}
