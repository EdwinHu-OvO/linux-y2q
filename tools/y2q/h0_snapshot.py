#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Archive host-side H0 inputs. Never opens a device or changes a repository.

The source commits must remain available separately. Binary patches include
tracked changes; source copies include untracked y2q inputs. A build directory
is evidence of a build, not evidence that its firmware was installed.
"""
import argparse
from datetime import datetime
import hashlib
import importlib.metadata
import json
from pathlib import Path
import platform
import shutil
import subprocess
from zoneinfo import ZoneInfo

WORKSPACE = Path(__file__).resolve().parents[3]


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def command(argv, cwd):
    try:
        result = subprocess.run(argv, cwd=cwd, stdin=subprocess.DEVNULL,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                timeout=120, check=False)
        return {"argv": list(map(str, argv)), "cwd": str(cwd),
                "returncode": result.returncode,
                "output": result.stdout.decode(errors="replace")}
    except (OSError, subprocess.TimeoutExpired) as error:
        return {"argv": list(map(str, argv)), "cwd": str(cwd), "error": str(error)}


def save_json(path, value):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(value, indent=2, ensure_ascii=False) + "\n")


def copy(source, target):
    if source.is_dir():
        shutil.copytree(source, target, ignore=shutil.ignore_patterns(
            "__pycache__", "*.pyc", ".git"))
    else:
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(source, target)


def repository(repo, target):
    target.mkdir(parents=True)
    state = {key: command(["git", *args], repo) for key, args in {
        "head": ["rev-parse", "HEAD"],
        "branch": ["branch", "--show-current"],
        "status": ["status", "--porcelain=v1", "--untracked-files=all"],
        "submodules": ["submodule", "status", "--recursive"],
    }.items()}
    save_json(target / "state.json", state)
    # Relative paths and full binary data allow git apply in a separate checkout.
    for name, args in (("worktree.patch", ["diff", "--binary", "--full-index"]),
                       ("index.patch", ["diff", "--cached", "--binary", "--full-index"])):
        with (target / name).open("xb") as stream:
            subprocess.run(["git", *args], cwd=repo, stdout=stream, check=True)
    changed = subprocess.check_output(
        ["git", "diff", "HEAD", "--name-only", "-z"], cwd=repo).split(b"\0")
    for raw in changed:
        if raw:
            name = raw.decode()
            if (repo / name).is_file():
                copy(repo / name, target / "tracked-current" / name)
    untracked = subprocess.check_output(
        ["git", "ls-files", "--others", "--exclude-standard", "-z"], cwd=repo).split(b"\0")
    for raw in untracked:
        if raw:
            name = raw.decode()
            path = repo / name
            if path.is_file() and path.suffix != ".img" and not path.name.startswith(".tmp-"):
                copy(path, target / "untracked-current" / name)
    return state


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--baseline", required=True, type=Path,
                        help="Known boot-tested Linux build directory")
    parser.add_argument("--out", required=True, type=Path,
                        help="New directory under workspace out/; must not exist")
    args = parser.parse_args()
    baseline, out = args.baseline.resolve(), args.out.resolve()
    if WORKSPACE / "out" not in out.parents or out == baseline or baseline in out.parents:
        parser.error("Use a new independent directory under workspace out/")
    manifest = json.loads((baseline / "manifest.json").read_text())
    for name, expected in manifest["files"].items():
        if digest(baseline / "ESP" / name) != expected["sha256"]:
            parser.error(f"Baseline payload changed: {name}")
    out.mkdir(parents=True, exist_ok=False)
    mu = WORKSPACE / "Mu-Silicium"
    names = ["linux", "Mu-Silicium", "android_kernel_samsung_sm8250",
             "android_device_samsung_y2q", "android_device_samsung_sm8250-common"]
    for name in names:
        state = repository(WORKSPACE / name, out / "repositories" / name)
        if name == "Mu-Silicium":
            for line in state["submodules"].get("output", "").splitlines():
                fields = line[1:].split()
                if len(fields) >= 2 and line[0] != "-":
                    path = fields[1]
                    status = command(["git", "status", "--porcelain=v1"], mu / path)
                    if status.get("returncode") == 0 and status["output"]:
                        repository(mu / path, out / "repositories/Mu-submodules" / path)
    copy(WORKSPACE / "linux/tools/y2q", out / "source/linux/tools/y2q")
    for name in ["Platforms/Samsung/y2qPkg",
                 "setup_env.sh", "build_uefi.py", "Building.md", ".gitmodules"]:
        copy(mu / name, out / "source/Mu-Silicium" / name)
    for name in ["ESP", "manifest.json", "input.config", "kernel.config",
                 "host-validation.txt", "kernel.log", "dtb.log"]:
        if (baseline / name).exists():
            copy(baseline / name, out / "known-good" / name)
    for pattern in ("deployment-*", "live-*"):
        for path in baseline.glob(pattern):
            copy(path, out / "known-good" / path.name)
    for name in ["include/generated/compile.h", "include/config/kernel.release",
                 "include/generated/utsrelease.h", "modules.builtin", "modules.order"]:
        if (baseline / "kernel" / name).exists():
            copy(baseline / "kernel" / name, out / "known-good/kernel-metadata" / name)
    tools = {}
    for name in ["clang", "ld.lld", "llvm-ar", "llvm-objcopy", "gcc", "ld", "as",
                 "dtc", "make", "python3", "bison", "m4", "cmake", "ninja"]:
        path = shutil.which(name)
        tools[name] = {"path": path, "version": command([path, "--version"], mu)
                       if path else "MISSING"}
    dtc = baseline / "kernel/scripts/dtc/dtc"
    tools["kernel-dtc"] = {"path": str(dtc), "sha256": digest(dtc),
                           "version": command([str(dtc), "--version"], mu)}
    packages = {}
    for name in ["dtschema", "jsonschema", "ruamel.yaml", "pylibfdt"]:
        try:
            packages[name] = importlib.metadata.version(name)
        except importlib.metadata.PackageNotFoundError:
            packages[name] = "MISSING in this Python environment"
    save_json(out / "host.json", {"created": datetime.now(ZoneInfo("Asia/Shanghai")).isoformat(),
              "system": platform.platform(), "tools": tools, "python_packages": packages,
              "dt_validate": shutil.which("dt-validate"),
              "baseline": str(baseline), "baseline_status": manifest.get("status"),
              "source_restoration": "Requires the recorded Git commits plus patches and source copies",
              "excluded_untracked": ["Mu-Silicium/.tmp-y2q-ksu-policy-check.sh",
                                     "Mu-Silicium/boot-before-y2q-exact.img"],
              "device_access": False})
    # This initial list is also useful before later evidence is added. Seal the
    # final archive again after collecting evidence; never hash a file into itself.
    files = sorted(p for p in out.rglob("*") if p.is_file())
    (out / "SHA256SUMS.initial").write_text("".join(
        f"{digest(p)}  {p.relative_to(out)}\n" for p in files))
    print(out)
    print(f"Archived {len(files)} files; baseline payload hashes match.")


if __name__ == "__main__":
    main()
