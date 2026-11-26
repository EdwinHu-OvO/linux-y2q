#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Finite H2 ACM capture. Requires explicit authorization before running.

Storage writes require --prepare-storage; files remain for next-boot checks.
This tool does not deploy, reboot, change sysfs controls or delete evidence.
"""
import argparse
from datetime import datetime, timezone
import getpass
import hashlib
import json
import os
from pathlib import Path
import re
import shlex
import subprocess
import time

from serial import DEFAULT_PORT, SerialSession
from build_h2 import STAGES

# The deployed minimal BusyBox has readlink but no -f. Run this finite
# read-only command from the host so the original H2 payload stays identical
# across the staged boots, including the first deployed initramfs.
BINDINGS_COMMAND = (
    'echo FILE:/sys/kernel/debug/devices_deferred; '
    'cat /sys/kernel/debug/devices_deferred; echo READ_STATUS:$?; '
    'for bus in platform spmi amba; do for d in /sys/bus/$bus/devices/*; do '
    '[ -e "$d" ] || continue; echo DEVICE:$bus:${d##*/}; '
    'echo OF:$(readlink "$d/of_node"); echo DRIVER:$(readlink "$d/driver"); '
    'if [ -r "$d/waiting_for_supplier" ]; then '
    'echo WAITING:$(cat "$d/waiting_for_supplier"); fi; '
    'for link in "$d"/supplier:*; do [ -L "$link" ] || continue; '
    'echo SUPPLIER:$(readlink "$link"); done; done; done; true'
)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--stage", choices=[stage for stage, _ in STAGES], required=True)
    parser.add_argument("--out", type=Path, required=True, help="new capture directory")
    parser.add_argument("--port", default=DEFAULT_PORT)
    parser.add_argument("--seconds", type=int, default=180)
    parser.add_argument("--prepare-storage", action="store_true")
    parser.add_argument("--verify-storage", action="append", default=[])
    args = parser.parse_args()
    if args.seconds < 0 or args.seconds > 600:
        parser.error("--seconds must be 0..600")
    for run_id in args.verify_storage:
        if not re.fullmatch(r"[a-z0-9-]{1,80}", run_id):
            parser.error("invalid storage run ID")
    port = Path(args.port).resolve(strict=True)
    if not os.access(port, os.R_OK | os.W_OK):
        password = os.environ.get("SUDO_PWD")
        if not password:
            raise PermissionError("ACM access unavailable and SUDO_PWD is absent")
        result = subprocess.run(["sudo", "-S", "-p", "", "setfacl", "-m",
                                 f"u:{getpass.getuser()}:rw", str(port)],
                                input=(password + "\n").encode(), capture_output=True)
        if result.returncode:
            raise PermissionError("ACM ACL repair failed")
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=False, mode=0o700)
    records = []
    session = SerialSession(str(port), out / "serial.raw")
    summary = {"state": "INCOMPLETE", "stage": args.stage, "port": str(port),
               "host_start_utc": datetime.now(timezone.utc).isoformat()}

    def query(name, command, required=True):
        start = datetime.now(timezone.utc).isoformat()
        output, status = session.command(command, timeout=55)
        (out / (name + ".txt")).write_bytes(output)
        records.append({"name": name, "command": command, "status": status,
                        "host_start_utc": start, "host_end_utc": datetime.now(timezone.utc).isoformat(),
                        "sha256": hashlib.sha256(output).hexdigest()})
        print(f"{name}: exit={status} bytes={len(output)}", flush=True)
        if required and status:
            raise RuntimeError(f"{name} exited {status}; evidence retained")
        return output

    def binary(name, path):
        command = (f"/bin/busybox sha256sum {shlex.quote(path)}; printf '\\nHEX_BEGIN\\n'; "
                   f"/bin/busybox hexdump -v -e '1/1 \"%02x\"' {shlex.quote(path)}; "
                   "printf '\\nHEX_END\\n'")
        output = query(name + "-transfer", command)
        match = re.search(rb"\nHEX_BEGIN\r?\n([0-9a-f]+)\r?\nHEX_END", output)
        if not match:
            raise RuntimeError(f"No hex transfer for {path}")
        data = bytes.fromhex(match[1].decode())
        digest = hashlib.sha256(data).hexdigest()
        if not re.search(rb"\n" + digest.encode() + rb"  " + re.escape(path.encode()) + rb"\r?\n", output):
            raise RuntimeError(f"Transfer checksum mismatch for {path}")
        (out / name).write_bytes(data)
        return digest

    try:
        session.write(b"\x15\n")
        session.drain()
        data = query("boot-id-start", "cat /proc/sys/kernel/random/boot_id")
        ids = re.findall(rb"(?m)^([0-9a-f]{8}(?:-[0-9a-f]{4}){3}-[0-9a-f]{12})\r?$", data)
        if len(ids) != 1:
            raise RuntimeError("Ambiguous boot ID")
        boot_id = ids[0].decode()
        summary["boot_id"] = boot_id
        identity = query("identity", "/bin/sh /h2-diagnostics.sh identity")
        if b"7.3.0-y2q-h2" not in identity or ("y2q.h2_stage=" + args.stage).encode() not in identity:
            raise RuntimeError("Wrong kernel or H2 stage; no tests started")
        # Save the initial ring before any stress or optional descriptor queries.
        query("dmesg-start", "dmesg")
        # A short severity-filtered reread helps distinguish kernel errors from
        # background heartbeat text interleaved with a large ACM transcript.
        query("dmesg-errors-start", "dmesg | /bin/busybox grep -E '^<[0-4]>'; true")
        summary["fdt_sha256"] = binary("running-fdt.dtb", "/sys/firmware/fdt")
        summary["config_sha256_gz"] = binary("running-config.gz", "/proc/config.gz")
        binary("kernel-notes.bin", "/sys/kernel/notes")
        query("iomem", "cat /proc/iomem")
        query("memblock-memory", "cat /sys/kernel/debug/memblock/memory")
        query("memblock-reserved", "cat /sys/kernel/debug/memblock/reserved")
        for kind in ("bindings", "cpu", "power", "storage"):
            command = BINDINGS_COMMAND if kind == "bindings" else f"/bin/sh /h2-diagnostics.sh {kind}"
            query(kind + "-start", command)
        for name in ("rtc", "pstore"):
            command = ("cat /sys/class/rtc/rtc0/name /sys/class/rtc/rtc0/hctosys" if name == "rtc"
                       else "ls -l /sys/fs/pstore; /bin/busybox sha256sum /sys/fs/pstore/*; true")
            query(name, command)
        if args.prepare_storage or args.verify_storage:
            mount = query("userdata-check", 'while read -r source target fs options dump pass; do '
                          '[ "$target" != /newroot ] || printf "%s %s %s\\n" "$source" "$fs" "$options"; '
                          'done < /proc/mounts')
            match = re.search(rb"(?m)^(/dev/[a-z0-9]+) ext4 (\S+)\r?$", mount)
            if not match or b"rw" not in match[2].split(b","):
                raise RuntimeError("Require writable userdata ext4 at /newroot")
            device = match[1].decode().split("/")[-1]
            uevent = query("userdata-gpt", f"cat /sys/class/block/{device}/uevent")
            if not re.search(rb"(?m)^PARTNAME=userdata\r?$", uevent):
                raise RuntimeError("Mounted device is not GPT userdata")
            for run_id in args.verify_storage:
                query("storage-verify-" + run_id, "/h2-storage verify " + shlex.quote(run_id))
            if args.prepare_storage:
                query("storage-prepare", "/h2-storage prepare " + boot_id)
                summary["storage_run_id"] = boot_id
        query("cpu-test", "/h2-cpu")
        deadline = time.monotonic() + args.seconds
        sample = 0
        while time.monotonic() < deadline:
            time.sleep(min(30, max(0, deadline - time.monotonic())))
            query(f"alive-{sample:02d}", "cat /proc/sys/kernel/random/boot_id /proc/uptime; cat /sys/class/udc/*/state")
            sample += 1
        for kind in ("bindings", "cpu", "power", "storage"):
            command = BINDINGS_COMMAND if kind == "bindings" else f"/bin/sh /h2-diagnostics.sh {kind}"
            query(kind + "-end", command)
        query("dmesg", "dmesg")
        query("dmesg-errors", "dmesg | /bin/busybox grep -E '^<[0-4]>'; true")
        final = query("boot-id-end", "cat /proc/sys/kernel/random/boot_id /proc/uptime; echo Y2Q_H2_SHELL_RESPONSIVE")
        if not re.search(rb"(?m)^" + boot_id.encode() + rb"\r?$", final):
            raise RuntimeError("Boot ID changed")
        summary["state"] = "CAPTURE_COMPLETE_REVIEW_REQUIRED"
    finally:
        session.close()
        summary["host_end_utc"] = datetime.now(timezone.utc).isoformat()
        (out / "commands.json").write_text(json.dumps(records, indent=2) + "\n")
        (out / "summary.json").write_text(json.dumps(summary, indent=2) + "\n")


if __name__ == "__main__":
    main()
