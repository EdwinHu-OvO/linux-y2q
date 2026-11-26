#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Native file-only checks; never invokes the on-device default path."""
import os
from pathlib import Path
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent


def main():
    with tempfile.TemporaryDirectory(prefix="h2-storage-") as temporary:
        base = Path(temporary)
        root = base / "test-files"
        binary = base / "h2-storage"
        subprocess.run([os.environ.get("CC", "cc"), "-std=gnu11", "-O2",
                        "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                        f'-DH2_ROOT="{root}"', str(HERE / "h2-storage.c"),
                        "-o", str(binary)], check=True)

        def run(*args, success=True, contains=None):
            result = subprocess.run([str(binary), *args], capture_output=True, text=True)
            assert (result.returncode == 0) == success, result.stdout + result.stderr
            if contains:
                assert contains in result.stdout + result.stderr, result.stdout + result.stderr

        run("prepare", "run-one", contains="PASS direct-read")
        run("verify", "run-one", contains="PASS direct-read")
        data = root / "run-one/data.bin"
        magic, size, seed = (root / "run-one/manifest.txt").read_text().split()
        assert magic == "y2q-h2-storage-v1" and int(size) == 64 * 1024 * 1024
        seed = int(seed, 16)
        # Independent Python computation checks the byte order and absolute
        # offset used by the native writer, including the final word.
        mask = (1 << 64) - 1
        with data.open("rb") as stream:
            for offset in (0, 8, 4096, 1048576, int(size) - 8):
                value = ((seed ^ (offset // 8)) + 0x9e3779b97f4a7c15) & mask
                value = ((value ^ (value >> 30)) * 0xbf58476d1ce4e5b9) & mask
                value = ((value ^ (value >> 27)) * 0x94d049bb133111eb) & mask
                value ^= value >> 31
                stream.seek(offset)
                assert stream.read(8) == value.to_bytes(8, "little")
        run("prepare", "run-one", success=False, contains="never reuse")
        with data.open("r+b") as stream:
            stream.seek(12345)
            original = stream.read(1)
            stream.seek(12345)
            stream.write(bytes([original[0] ^ 1]))
            stream.flush()
            os.fsync(stream.fileno())
        run("verify", "run-one", success=False, contains="mismatch offset=12345")
        with data.open("r+b") as stream:
            stream.truncate(4096)
        run("verify", "run-one", success=False, contains="regular 64 MiB")
        run("verify", "../run-one", success=False, contains="Usage:")
        run("verify", "", success=False, contains="Usage:")
        (root / "symlink-run").symlink_to(root / "run-one", target_is_directory=True)
        run("verify", "symlink-run", success=False, contains="open run")
        print("PASS: native ASan/UBSan, O_DIRECT round trip, independent pattern, "
              "corruption offset, truncation, duplicate ID and symlink/path rejection")


if __name__ == "__main__":
    main()
