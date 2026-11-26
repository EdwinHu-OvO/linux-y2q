#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Host-only build of an EFI Image, standalone DTB and BusyBox initramfs.

Uses this Linux checkout by default. Never mounts filesystems or accesses a
device. All generated files live under --out, outside the source tree.
"""
import argparse
import gzip
import hashlib
import json
import os
from pathlib import Path
import shlex
import shutil
import stat
import struct
import subprocess
import tarfile
import urllib.request

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
SOURCES = {
    "busybox-1.37.0.tar.bz2": (
        "https://busybox.net/downloads/busybox-1.37.0.tar.bz2",
        "3311dff32e746499f4df0d5df04d7eb396382d7e108bb9250e7b519b837043a4"),
    "musl-1.2.5.tar.gz": (
        "https://musl.libc.org/releases/musl-1.2.5.tar.gz",
        "a9a118bbe84d8764da0ea0d28b3ab3fae8477fc7e4085d90102b8596fc7c75e4"),
    "flex-2.6.4.tar.gz": (
        "https://github.com/westes/flex/releases/download/v2.6.4/flex-2.6.4.tar.gz",
        "e87aae032bf07c26f85ac0ed3250998c37621d95f8bd748b31f15b33c45ee995"),
    "bc-1.07.1.tar.gz": (
        "https://ftp.gnu.org/gnu/bc/bc-1.07.1.tar.gz",
        "62adfca89b0a1c0164c2cdca59ca210c1d44c3ffc46daf9931cf4942664cb02a"),
    "compiler-rt-20.1.8.src.tar.xz": (
        "https://github.com/llvm/llvm-project/releases/download/llvmorg-20.1.8/compiler-rt-20.1.8.src.tar.xz",
        "15277402f6fd63397c0917a5c7171cda82d16d226094b828c1ed0f58f73b9c69"),
    "cmake-20.1.8.src.tar.xz": (
        "https://github.com/llvm/llvm-project/releases/download/llvmorg-20.1.8/cmake-20.1.8.src.tar.xz",
        "3319203cfd1172bbac50f06fa68e318af84dcb5d65353310c0586354069d6634"),
}


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def run(args, cwd, log, env):
    print(f"[{log.name}] {shlex.join(map(str, args))}", flush=True)
    with log.open("a") as f:
        f.write(f"\n$ {shlex.join(map(str, args))}\n")
        f.flush()
        p = subprocess.run(list(map(str, args)), cwd=cwd, env=env,
                           stdin=subprocess.DEVNULL, stdout=f, stderr=subprocess.STDOUT)
    if p.returncode:
        print("\n".join(log.read_text(errors="replace").splitlines()[-35:]))
        raise SystemExit(f"Build failed ({p.returncode}); see {log}")


def extract(name, out):
    url, digest = SOURCES[name]
    archive = out / "downloads" / name
    archive.parent.mkdir(parents=True, exist_ok=True)
    if not archive.exists():
        print(f"Downloading {url}", flush=True)
        temp = archive.with_suffix(archive.suffix + ".part")
        with urllib.request.urlopen(url, timeout=60) as src, temp.open("wb") as dst:
            shutil.copyfileobj(src, dst)
        temp.replace(archive)
    if sha(archive) != digest:
        raise SystemExit(f"SHA-256 mismatch: {archive}")
    dest = out / "sources"
    dest.mkdir(exist_ok=True)
    with tarfile.open(archive) as tar:
        root = dest / tar.getmembers()[0].name.split("/")[0]
        if not root.exists():
            tar.extractall(dest, filter="data")
    return root


def bootstrap(out, jobs, env):
    host = out / "host"
    (host / "bin").mkdir(parents=True, exist_ok=True)
    env["PATH"] = str(host / "bin") + os.pathsep + env["PATH"]
    if not shutil.which("flex", path=env["PATH"]):
        src = extract("flex-2.6.4.tar.gz", out)
        build = out / "flex-build"
        build.mkdir(exist_ok=True)
        run([src / "configure", f"--prefix={host}", "--disable-shared",
             "--disable-nls", "CFLAGS=-O2 -std=gnu17"], build, out / "flex.log", env)
        run(["make", f"-j{jobs}", "-C", "src", "flex"], build, out / "flex.log", env)
        shutil.copy2(build / "src/flex", host / "bin/flex")
    if not shutil.which("bc", path=env["PATH"]):
        src = extract("bc-1.07.1.tar.gz", out)
        build = out / "bc-build"
        build.mkdir(exist_ok=True)
        run([src / "configure", "--without-readline", "--without-libedit",
             "CFLAGS=-O2 -std=gnu17"], build, out / "bc.log", env)
        if not shutil.which("ed"):
            # Exact equivalent of bc's six-line fix-libmath_h ed script.
            fixer = out / "fix-libmath.py"
            fixer.write_text('from pathlib import Path\n'
                             'p = Path("libmath.h")\n'
                             'lines = p.read_text().splitlines()[:-1]\n'
                             'lines = [chr(34) + s + chr(34) + "," for s in lines]\n'
                             'lines[0] = "{" + lines[0]\n'
                             'lines[-1] = lines[-1][:-1] + ",0}"\n'
                             'p.write_text("\\n".join(lines) + "\\n")\n')
            mf = build / "bc/Makefile"
            mf.write_text(mf.read_text().replace("$(srcdir)/fix-libmath_h",
                          "python3 " + shlex.quote(str(fixer))))
        (build / "bc/libmath.h").unlink(missing_ok=True)
        run(["make", f"-j{jobs}", "MAKEINFO=true"], build, out / "bc.log", env)
        shutil.copy2(build / "bc/bc", host / "bin/bc")
    musl = out / "musl"
    if not (musl / "lib/libc.a").exists():
        src = extract("musl-1.2.5.tar.gz", out)
        build = out / "musl-build"
        build.mkdir(exist_ok=True)
        run([src / "configure", "--target=aarch64", f"--prefix={musl}",
             "--disable-shared", "--disable-wrapper",
             "CC=clang --target=aarch64-linux-musl -fuse-ld=lld -mno-outline-atomics",
             "AR=llvm-ar", "RANLIB=llvm-ranlib"], build, out / "musl.log", env)
        run(["make", f"-j{jobs}"], build, out / "musl.log", env)
        run(["make", "install"], build, out / "musl.log", env)
    cc = host / "bin/aarch64-musl-clang"
    # musl's printf/strtod also need AArch64 binary128 arithmetic helpers.
    rt = out / "compiler-rt-build"
    builtins = rt / "lib/linux/libclang_rt.builtins-aarch64.a"
    if not builtins.exists():
        src = extract("compiler-rt-20.1.8.src.tar.xz", out)
        common = extract("cmake-20.1.8.src.tar.xz", out)
        link = out / "sources/cmake"
        if not link.exists():
            link.symlink_to(common.name, target_is_directory=True)
        run(["cmake", "-S", src / "lib/builtins", "-B", rt, "-G", "Ninja",
             "-DCMAKE_BUILD_TYPE=Release", "-DCMAKE_C_COMPILER=clang",
             "-DCMAKE_ASM_COMPILER=clang", "-DCMAKE_C_COMPILER_TARGET=aarch64-linux-musl",
             "-DCMAKE_ASM_COMPILER_TARGET=aarch64-linux-musl", f"-DCMAKE_SYSROOT={musl}",
             "-DCMAKE_SYSTEM_NAME=Linux", "-DCMAKE_SYSTEM_PROCESSOR=aarch64",
             "-DCOMPILER_RT_DEFAULT_TARGET_ONLY=ON", "-DCOMPILER_RT_BAREMETAL_BUILD=ON",
             "-DCOMPILER_RT_INCLUDE_TESTS=OFF", "-DCMAKE_C_FLAGS=-mno-outline-atomics",
             "-DLLVM_RUNTIMES_BUILD=ON"], REPO, out / "compiler-rt.log", env)
        run(["cmake", "--build", rt, f"-j{jobs}"], REPO, out / "compiler-rt.log", env)
    shutil.copy2(builtins, musl / "lib/libcompiler_rt.a")
    flags = ("clang --target=aarch64-linux-musl "
             f"--sysroot={shlex.quote(str(musl))} -fuse-ld=lld "
             f"-isystem {shlex.quote(str(musl / 'include'))} "
             f"-L{shlex.quote(str(musl / 'lib'))} -mno-outline-atomics ")
    cc.write_text('#!/bin/sh\ncase " $* " in\n'
                  '*" -c "*|*" -E "*|*" -S "*|*" -M "*|*" -MM "*|*" -r "*|*" -nostdlib "*)\n'
                  f'  exec {flags} "$@" ;;\n'
                  '*)\n'
                  f'  exec {flags} -nostdlib '
                  f'{shlex.quote(str(musl / "lib/crt1.o"))} '
                  f'{shlex.quote(str(musl / "lib/crti.o"))} '
                  '"$@" -Wl,--start-group -lc -lm -lcompiler_rt -Wl,--end-group '
                  f'{shlex.quote(str(musl / "lib/crtn.o"))} ;;\n'
                  'esac\n')
    cc.chmod(0o755)
    return cc


def check_config(config, fragment):
    actual = dict(line.split("=", 1) for line in config.read_text().splitlines()
                  if line.startswith("CONFIG_") and "=" in line)
    missing = []
    for line in fragment.read_text().splitlines():
        if not line.startswith("CONFIG_"):
            continue
        k, v = line.split("=", 1)
        if v != "n" and actual.get(k) != v:
            missing.append(f"{k}: expected {v}, got {actual.get(k, 'disabled')}")
        if v == "n" and actual.get(k) not in (None, "n"):
            missing.append(f"{k}: expected disabled, got {actual[k]}")
    if missing:
        raise SystemExit("Unmet config settings:\n" + "\n".join(missing))


def make_initramfs(busybox, target, extra_files=()):
    # newc built directly: root-owned files and device nodes without root/fakeroot.
    data = bytearray()
    ino = 0

    def entry(name, mode, payload=b"", major=0, minor=0):
        nonlocal ino
        ino += 1
        fields = [ino, mode, 0, 0, 1, 0, len(payload), 0, 0, major, minor,
                  len(name.encode()) + 1, 0]
        data.extend(b"070701" + "".join(f"{v:08x}" for v in fields).encode())
        data.extend(name.encode() + b"\0")
        data.extend(b"\0" * (-len(data) % 4))
        data.extend(payload)
        data.extend(b"\0" * (-len(data) % 4))

    for name in ("bin", "sbin", "usr", "usr/bin", "usr/sbin", "dev", "dev/pts",
                 "proc", "sys", "run", "tmp", "root"):
        entry(name, stat.S_IFDIR | (0o1777 if name == "tmp" else 0o755))
    entry("dev/console", stat.S_IFCHR | 0o600, major=5, minor=1)
    entry("dev/null", stat.S_IFCHR | 0o666, major=1, minor=3)
    entry("bin/busybox", stat.S_IFREG | 0o755, busybox.read_bytes())
    # Standalone ash dispatches all enabled applets; these also support direct exec.
    for name in ("sh", "mount", "mkdir", "setsid", "cttyhack", "sleep", "cat",
                 "head", "uname", "dmesg", "grep", "sed", "ls", "ln", "switch_root",
                 "tr", "umount"):
        entry(f"bin/{name}", stat.S_IFLNK | 0o777, b"busybox")
    entry("init", stat.S_IFREG | 0o755, (HERE / "init").read_bytes())
    entry("usb-debug.sh", stat.S_IFREG | 0o644, (HERE / "usb-debug.sh").read_bytes())
    for name, mode, source in extra_files:
        if not name or name.startswith("/") or ".." in Path(name).parts:
            raise ValueError(f"Invalid initramfs member: {name}")
        entry(name, stat.S_IFREG | mode, Path(source).read_bytes())
    entry("TRAILER!!!", 0)
    target.write_bytes(gzip.compress(data, compresslevel=9, mtime=0))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--linux", type=Path, default=REPO)
    parser.add_argument("--out", type=Path, default=REPO.parent / "out/y2q-linux")
    parser.add_argument("--jobs", type=int, default=min(os.cpu_count() or 1, 12))
    args = parser.parse_args()
    linux, out = args.linux.resolve(), args.out.resolve()
    if out == linux or linux in out.parents or out == REPO or REPO in out.parents:
        parser.error("--out must be outside the source repositories")
    out.mkdir(parents=True, exist_ok=True)
    env = os.environ.copy()
    env.update(LC_ALL="C", TZ="UTC", SOURCE_DATE_EPOCH="1793318400",
               KBUILD_BUILD_VERSION="1", KBUILD_BUILD_USER="y2q", KBUILD_BUILD_HOST="host",
               KBUILD_BUILD_TIMESTAMP="2026-10-30 00:00:00 UTC")
    for name in ("clang", "ld.lld", "llvm-ar", "llvm-strip", "gcc", "bison", "m4", "cmake", "ninja"):
        if not shutil.which(name):
            parser.error(f"Missing host dependency: {name}")
    cc = bootstrap(out, args.jobs, env)
    bb_src = extract("busybox-1.37.0.tar.bz2", out)
    bb_out = out / "busybox-build"
    bb_out.mkdir(exist_ok=True)
    bb_make = ["make", "-C", bb_src, f"O={bb_out}", "ARCH=arm64", "CROSS_COMPILE=",
               f"CC={cc}", "AR=llvm-ar", "NM=llvm-nm", "STRIP=llvm-strip",
               "HOSTCC=gcc -std=gnu17"]
    # BusyBox's older Kconfig resets booleans even with KCONFIG_ALLCONFIG.
    run(bb_make + ["allnoconfig"], REPO, out / "busybox.log", env)
    bb_config = bb_out / ".config"
    overrides = {line.split("=", 1)[0]: line for line in
                 (HERE / "busybox.config").read_text().splitlines()
                 if line.startswith("CONFIG_")}
    lines = []
    for line in bb_config.read_text().splitlines():
        key = line.split("=", 1)[0] if line.startswith("CONFIG_") else (
            line.split()[1] if line.startswith("# CONFIG_") else "")
        lines.append(overrides.pop(key, line))
    lines.extend(overrides.values())
    bb_config.write_text("\n".join(lines) + "\n")
    run(bb_make + ["oldconfig"], REPO, out / "busybox.log", env)
    check_config(bb_out / ".config", HERE / "busybox.config")
    # BusyBox's split config dependencies do not track AUTOCONF_TIMESTAMP.
    (bb_out / "libbb/messages.o").unlink(missing_ok=True)
    run(bb_make + [f"-j{args.jobs}", "busybox"], REPO, out / "busybox.log", env)
    k_out = out / "kernel"
    k_make = ["make", "-C", linux, f"O={k_out}", "ARCH=arm64", "LLVM=1"]
    k_env = dict(env, KCONFIG_ALLCONFIG=str(HERE / "minimal.config"))
    run(k_make + ["allnoconfig"], REPO, out / "kernel.log", k_env)
    check_config(k_out / ".config", HERE / "minimal.config")
    run(k_make + [f"-j{args.jobs}", "Image", "scripts_dtc", "qcom/sm8250-samsung-y2q.dtb"], REPO, out / "kernel.log", env)
    esp = out / "ESP/Linux"
    esp.mkdir(parents=True, exist_ok=True)
    shutil.copy2(k_out / "arch/arm64/boot/Image", esp / "Image.efi")
    # Firmware prefers the independent ESP DTB and falls back to its embedded
    # tree. Retain the historical Linux/ copy as an explicit debug override.
    esp_root = out / "ESP"
    entries = esp_root / "loader/entries"
    entries.mkdir(parents=True, exist_ok=True)
    shutil.copy2(HERE / "y2q-linux.conf", entries / "y2q-linux.conf")
    dtb_out = esp_root / "EFI/DTB"
    dtb_out.mkdir(parents=True, exist_ok=True)
    shutil.copy2(k_out / "arch/arm64/boot/dts/qcom/sm8250-samsung-y2q.dtb",
                 dtb_out / "sm8250-samsung-y2q.dtb")
    shutil.copy2(dtb_out / "sm8250-samsung-y2q.dtb", esp / "sm8250-samsung-y2q.dtb")
    make_initramfs(bb_out / "busybox", esp / "initramfs.cpio.gz")
    image = (esp / "Image.efi").read_bytes()
    pe = struct.unpack_from("<I", image, 0x3c)[0]
    assert image[:2] == b"MZ" and image[pe:pe + 4] == b"PE\0\0"
    assert struct.unpack_from("<H", image, pe + 4)[0] == 0xaa64
    assert struct.unpack_from("<H", image, pe + 24 + 68)[0] == 10
    elf = (bb_out / "busybox").read_bytes()
    assert elf[:5] == b"\x7fELF\x02" and struct.unpack_from("<H", elf, 18)[0] == 183
    # Refuse a dynamically linked BusyBox: there is no runtime loader in the archive.
    phoff = struct.unpack_from("<Q", elf, 32)[0]
    entsz, count = struct.unpack_from("<HH", elf, 54)
    assert all(struct.unpack_from("<I", elf, phoff + i * entsz)[0] != 3 for i in range(count))
    # Hash and package both Linux/ and the canonical firmware DTB path.
    (esp / "SHA256SUMS").unlink(missing_ok=True)
    esp_files = sorted(p for p in esp_root.rglob("*") if p.is_file())
    (out / "SHA256SUMS").write_text("".join(
        f"{sha(p)}  ESP/{p.relative_to(esp_root)}\n" for p in esp_files))
    release = (k_out / "include/config/kernel.release").read_text().strip()
    manifest = {"kernel_release": release, "linux_source": str(linux),
                "linux_head": subprocess.check_output(
                    ["git", "-C", str(linux), "rev-parse", "HEAD"], cwd=REPO, text=True).strip(),
                "linux_tracked_changes": subprocess.check_output(
                    ["git", "-C", str(linux), "status", "--porcelain", "-uno"], cwd=REPO, text=True),
                "sources": SOURCES, "validation": "HOST_BUILD_ONLY; y2q boot untested",
                "device_tree": {
                    "source": "arch/arm64/boot/dts/qcom/sm8250-samsung-y2q.dts",
                    "board_inputs": {name: sha(linux / "arch/arm64/boot/dts/qcom" / name)
                                     for name in ("sm8250-samsung-y2q.dts",
                                                  "sm8250-samsung-y2q-reserved-memory.dtsi")},
                    "handoff": "Firmware loads /EFI/DTB/sm8250-samsung-y2q.dtb; embedded fallback; standard FDT table"},
                "inputs": {p.name: sha(p) for p in sorted(HERE.iterdir()) if p.is_file()},
                "clang": subprocess.check_output(["clang", "--version"], text=True).splitlines()[0],
                "files": {str(p.relative_to(esp_root)): {"bytes": p.stat().st_size, "sha256": sha(p)}
                          for p in esp_files}}
    (out / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
    shutil.copy2(k_out / ".config", out / "kernel.config")
    shutil.copy2(bb_out / ".config", out / "busybox.config")
    (out / "start-linux.nsh").write_bytes(
        (HERE / "start-linux.nsh").read_bytes().replace(b"\n", b"\r\n"))
    with tarfile.open(out / "y2q-linux-efi-minimal.tar.gz", "w:gz") as tar:
        for p in esp_files:
            tar.add(p, arcname=str(p.relative_to(esp_root)))
    print(f"Built {release}: {esp}\nHost checks passed; y2q boot is not yet verified.")


if __name__ == "__main__":
    main()
