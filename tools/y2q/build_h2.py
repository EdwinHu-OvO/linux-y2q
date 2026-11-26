#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Build the isolated H2 kernel, diagnostic initramfs and staged ESP files.

Host-only. Requires an existing static ARM64 BusyBox and musl C compiler;
does not download, mount, connect to a device or build/flash firmware.
"""
import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import shutil
import subprocess

HERE = Path(__file__).resolve().parent
LINUX = HERE.parents[1]
STAGES = (
    ("00-baseline", ()),
    ("01-devlink", ("fw_devlink=off",)),
    ("02-smp", ("fw_devlink=off", "maxcpus=1")),
    ("03-idle", ("fw_devlink=off", "maxcpus=1", "cpuidle.off=1")),
    ("04-clocks", ("fw_devlink=off", "maxcpus=1", "cpuidle.off=1", "clk_ignore_unused")),
    ("05-domains", ("fw_devlink=off", "maxcpus=1", "cpuidle.off=1", "clk_ignore_unused", "pd_ignore_unused")),
    ("06-repeat", ("fw_devlink=off", "maxcpus=1", "cpuidle.off=1", "clk_ignore_unused", "pd_ignore_unused")),
    ("07-repeat", ("fw_devlink=off", "maxcpus=1", "cpuidle.off=1", "clk_ignore_unused", "pd_ignore_unused")),
)


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--linux", type=Path, default=LINUX)
    parser.add_argument("--busybox", type=Path, required=True)
    parser.add_argument("--cc", type=Path, required=True)
    parser.add_argument("--host-bin", type=Path, required=True)
    parser.add_argument("--jobs", type=int, default=12)
    args = parser.parse_args()
    out, linux = args.out.resolve(), args.linux.resolve()
    if out == linux or linux in out.parents:
        parser.error("--out must be outside the Linux source tree")
    out.mkdir(parents=True, exist_ok=True)
    kernel = out / "kernel"
    kernel.mkdir(exist_ok=True)
    env = dict(os.environ, LC_ALL="C", TZ="UTC", SOURCE_DATE_EPOCH="1795651200",
               KBUILD_BUILD_VERSION="1", KBUILD_BUILD_USER="y2q", KBUILD_BUILD_HOST="host",
               KBUILD_BUILD_TIMESTAMP="2026-11-26 00:00:00 UTC")
    env["PATH"] = str(args.host_bin.resolve()) + os.pathsep + env["PATH"]
    commands = []

    def run(command, cwd=linux):
        command = list(map(str, command))
        commands.append({"cwd": str(cwd), "argv": command})
        with (out / "build-h2.log").open("a") as log:
            log.write(repr(command) + "\n")
            log.flush()
            subprocess.run(command, cwd=cwd, env=env, stdout=log,
                           stderr=subprocess.STDOUT, check=True)

    base = ["make", f"O={kernel}", "ARCH=arm64", "LLVM=1"]
    run(base + ["y2q_defconfig"])
    run(base + [f"-j{args.jobs}", "Image", "scripts_dtc", "qcom/sm8250-samsung-y2q.dtb"])
    payload = out / "ESP/H2"
    payload.mkdir(parents=True, exist_ok=True)
    shutil.copy2(kernel / "arch/arm64/boot/Image", payload / "Image.efi")
    shutil.copy2(kernel / "arch/arm64/boot/dts/qcom/sm8250-samsung-y2q.dtb",
                 payload / "sm8250-samsung-y2q.dtb")
    shutil.copy2(kernel / ".config", out / "kernel.config")
    canonical = out / "ESP/EFI/DTB"
    canonical.mkdir(parents=True, exist_ok=True)
    shutil.copy2(payload / "sm8250-samsung-y2q.dtb", canonical / "sm8250-samsung-y2q.dtb")
    helpers = out / "helpers"
    helpers.mkdir(exist_ok=True)
    extra = [("h2-diagnostics.sh", 0o755, HERE / "h2-diagnostics.sh")]
    for name in ("h2-storage", "h2-cpu"):
        target = helpers / name
        run([args.cc.resolve(), "-std=gnu11", "-Os", "-static", "-Wall", "-Wextra",
             "-Werror", HERE / (name + ".c"), "-o", target])
        # ELF64, little endian, AArch64 and no dynamic program interpreter.
        blob = target.read_bytes()
        if blob[:6] != b"\x7fELF\x02\x01" or int.from_bytes(blob[18:20], "little") != 183:
            raise ValueError(f"Not an ARM64 ELF: {target}")
        phoff = int.from_bytes(blob[32:40], "little")
        entsize = int.from_bytes(blob[54:56], "little")
        count = int.from_bytes(blob[56:58], "little")
        if any(int.from_bytes(blob[phoff+i*entsize:phoff+i*entsize+4], "little") == 3
               for i in range(count)):
            raise ValueError(f"Dynamic interpreter in {target}")
        extra.append((name, 0o755, target))
    spec = importlib.util.spec_from_file_location("y2q_initramfs", HERE / "build.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    module.make_initramfs(args.busybox.resolve(), payload / "initramfs.cpio.gz", extra)
    entries = out / "ESP/loader/entries"
    entries.mkdir(parents=True, exist_ok=True)
    initial = ["fw_devlink=off", "maxcpus=1", "cpuidle.off=1", "clk_ignore_unused", "pd_ignore_unused"]
    common = (r"efi=debug memblock=debug initrd=\H2\initramfs.cpio.gz rdinit=/init "
              r"root=PARTLABEL=userdata rootwait console=tty0 earlycon=efifb loglevel=4 "
              r"printk.time=1 printk.devkmsg=on panic=5 oops=panic y2q.usb_debug=1 "
              'dyndbg="func ufshcd_dev_cmd_completion +p; file drivers/amba/bus.c +p"')
    matrix = []
    for stage, removed in STAGES:
        remaining = [argument for argument in initial if argument not in removed]
        filename = "y2q-h2-" + stage + ".conf"
        options = common + " y2q.h2_stage=" + stage + " " + " ".join(remaining)
        (entries / filename).write_text(
            f"title y2q H2 {stage}\narchitecture aa64\nefi /H2/Image.efi\n"
            "# Standard firmware FDT; staged removal of bring-up arguments.\n"
            f"options {options.rstrip()}\n")
        matrix.append({"stage": stage, "entry": filename, "removed": list(removed),
                       "remaining": remaining, "expected_cpus": 1 if "maxcpus=1" in remaining else 8,
                       "observation_seconds": 180 if stage[:2] < "06" else 300})
    files = {str(p.relative_to(out / "ESP")): {"bytes": p.stat().st_size, "sha256": sha(p)}
             for p in sorted((out / "ESP").rglob("*")) if p.is_file()}
    facts = {"state": "HOST_BUILT_NOT_DEPLOYED", "linux_head": subprocess.check_output(
             ["git", "rev-parse", "HEAD"], cwd=linux, text=True).strip(),
             "config_sha256": sha(out / "kernel.config"),
             "defconfig_sha256": sha(linux / "arch/arm64/configs/y2q_defconfig"),
             "busybox": {"path": str(args.busybox.resolve()), "sha256": sha(args.busybox.resolve())},
             "cc_wrapper": {"path": str(args.cc.resolve()), "sha256": sha(args.cc.resolve())},
             "files": files, "matrix": matrix, "commands": commands}
    (out / "payload-manifest.json").write_text(json.dumps(facts, indent=2) + "\n")
    print(json.dumps({"state": facts["state"], "out": str(out), "files": files}, indent=2))


if __name__ == "__main__":
    main()
