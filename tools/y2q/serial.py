#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Connect to the y2q ACM shell and save received bytes using only stdlib."""

import argparse
from datetime import datetime
import fcntl
import os
from pathlib import Path
import re
import select
import struct
import sys
import termios
import time
import tty
import uuid


DEFAULT_PORT = "/dev/serial/by-id/usb-Samsung_y2q_Linux_CDC_ACM_y2q-if00"
WORKSPACE = Path(__file__).resolve().parents[3]


class SerialSession:
    def __init__(self, port, logfile):
        self.fd = os.open(port, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        self.log = None
        try:
            # Advisory lock prevents two copies of this tool competing for RX.
            fcntl.flock(self.fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
            tty.setraw(self.fd, termios.TCSANOW)
            attr = termios.tcgetattr(self.fd)
            attr[2] = termios.CS8 | termios.CREAD | termios.CLOCAL
            attr[4] = attr[5] = termios.B115200
            attr[6][termios.VMIN] = attr[6][termios.VTIME] = 0
            termios.tcsetattr(self.fd, termios.TCSANOW, attr)
            fcntl.ioctl(self.fd, termios.TIOCMBIS,
                        struct.pack("I", termios.TIOCM_DTR | termios.TIOCM_RTS))
            logfile.parent.mkdir(parents=True, exist_ok=True)
            self.log = logfile.open("xb", buffering=0)
        except BaseException:
            os.close(self.fd)
            raise

    def close(self):
        if self.log is not None:
            self.log.close()
        os.close(self.fd)

    def write(self, data):
        remaining = memoryview(data)
        while remaining:
            if not select.select([], [self.fd], [], 5)[1]:
                raise TimeoutError("USB serial write timed out")
            try:
                count = os.write(self.fd, remaining)
            except BlockingIOError:
                continue
            remaining = remaining[count:]

    def read(self, timeout=0.2):
        if not select.select([self.fd], [], [], timeout)[0]:
            return b""
        try:
            data = os.read(self.fd, 65536)
        except BlockingIOError:
            return b""
        self.log.write(data)
        return data

    def drain(self, seconds=0.15):
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            self.read(min(0.05, max(0, deadline - time.monotonic())))

    def command(self, command, timeout=15):
        token = "Y2Q_" + uuid.uuid4().hex
        line = command + "; printf '\\n%s:%s\\n' " + token + ' "$?"\n'
        if "\n" in command or len(line.encode()) > 950:
            raise ValueError("Use one command line shorter than 850 bytes")
        self.write(line.encode())
        pattern = re.compile(rb"(?:^|\n)" + token.encode() + rb":(\d+)\r?\n")
        output = bytearray()
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            output.extend(self.read(min(0.2, max(0, deadline - time.monotonic()))))
            match = pattern.search(output)
            if match:
                return bytes(output[:match.start()]), int(match[1])
        raise TimeoutError("No command completion; see the saved RX log")


def interactive(session):
    if not sys.stdin.isatty():
        raise ValueError("Interactive mode requires a terminal; use --command")
    stdin_fd = sys.stdin.fileno()
    saved = termios.tcgetattr(stdin_fd)
    print("Ctrl-] exits locally. Ctrl-C is sent to the phone.", file=sys.stderr)
    try:
        tty.setraw(stdin_fd)
        session.write(b"\n")
        while True:
            ready = select.select([stdin_fd, session.fd], [], [], 1)[0]
            if session.fd in ready:
                sys.stdout.buffer.write(session.read(0))
                sys.stdout.buffer.flush()
            if stdin_fd in ready:
                data = os.read(stdin_fd, 4096)
                if not data:
                    return
                if b"\x1d" in data:
                    session.write(data.split(b"\x1d", 1)[0])
                    return
                session.write(data)
    finally:
        termios.tcsetattr(stdin_fd, termios.TCSADRAIN, saved)


def follow(session, seconds):
    session.write(b"/bin/busybox cat /dev/kmsg\n")
    deadline = None if seconds is None else time.monotonic() + seconds
    try:
        while deadline is None or time.monotonic() < deadline:
            sys.stdout.buffer.write(session.read())
            sys.stdout.buffer.flush()
    except KeyboardInterrupt:
        pass
    finally:
        session.write(b"\x03")
        session.drain(0.2)
    # Verify that Ctrl-C actually released the foreground reader.
    output, status = session.command("echo Y2Q_LOG_READER_STOPPED", timeout=5)
    if status or b"\nY2Q_LOG_READER_STOPPED\r\n" not in output:
        raise RuntimeError("Log reader did not return to the shell")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", default=DEFAULT_PORT)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--command", help="Execute one shell command and return its status")
    mode.add_argument("--follow", action="store_true", help="Read live /dev/kmsg; Ctrl-C stops")
    parser.add_argument("--seconds", type=float, help="Stop --follow after this duration")
    parser.add_argument("--timeout", type=float, default=15)
    parser.add_argument("--log", type=Path, help="New RX log file; existing files are never overwritten")
    args = parser.parse_args()
    if args.seconds is not None and (not args.follow or args.seconds <= 0):
        parser.error("--seconds requires --follow and a positive duration")
    if args.timeout <= 0:
        parser.error("--timeout must be positive")
    logfile = args.log or WORKSPACE / "out" / (
        "y2q-serial-" + datetime.now().astimezone().strftime("%Y%m%d-%H%M%S")
        + "-" + uuid.uuid4().hex[:8] + ".log")
    session = None
    try:
        session = SerialSession(args.port, logfile)
        print(f"RX log: {logfile.resolve()}", file=sys.stderr)
        if args.command is not None or args.follow:
            session.write(b"\x15\n")
            session.drain()
        if args.command is not None:
            output, status = session.command(args.command, args.timeout)
            sys.stdout.buffer.write(output)
            return status
        if args.follow:
            follow(session, args.seconds)
        else:
            interactive(session)
        return 0
    except PermissionError:
        print(f"No serial access. Run: sudo setfacl -m u:$(id -un):rw {args.port}",
              file=sys.stderr)
        return 1
    except (OSError, ValueError, TimeoutError, RuntimeError) as error:
        print(f"Serial error: {error}", file=sys.stderr)
        return 1
    finally:
        if session is not None:
            session.close()


if __name__ == "__main__":
    sys.exit(main())
