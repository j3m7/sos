#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Runs hwcheck on a board that is already running it (README.md) and keeps the output:
#
#   tools/hwcheck/run.py --serial 0952B42A617AA974 [--passes N] [--flash] [--log hwcheck.log]
#
# --flash asks the park image for its flash write test (1 MB to 16 MB); the RAM-only image runs
# its own, on all 16 MB, at every pass whatever this says.
#
# Opens the board's USB serial port by its serial number, asks for N passes, prints and logs
# every line, and exits 0 if the run ends PASS, 1 if FAIL, 2 if it stopped answering.

import argparse
import os
import select
import sys
import termios
import time


def open_port(path):
    fd = os.open(path, os.O_RDWR | os.O_NOCTTY)
    attrs = termios.tcgetattr(fd)
    attrs[0] = attrs[1] = attrs[3] = 0          # raw: no input, output or line processing
    attrs[2] = termios.CS8 | termios.CREAD | termios.CLOCAL
    attrs[6][termios.VMIN], attrs[6][termios.VTIME] = 0, 0
    termios.tcsetattr(fd, termios.TCSANOW, attrs)
    return fd


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--serial", required=True, help="the board's USB serial number")
    ap.add_argument("--passes", type=int, default=1)
    ap.add_argument("--flash", action="store_true", help="the park image's flash write test too")
    ap.add_argument("--log", default="hwcheck.log")
    ap.add_argument("--quiet-limit", type=int, default=600,
                    help="seconds without output before giving up (default 600)")
    a = ap.parse_args()

    path = f"/dev/serial/by-id/usb-Raspberry_Pi_Pico_{a.serial}-if00"
    for _ in range(100):                        # the port appears a moment after the load
        if os.path.exists(path):
            break
        time.sleep(0.1)
    fd = open_port(path)
    want = "SUMMARY:" if a.passes > 1 else "RESULT:"
    seen_ready, result, buf, last = False, None, b"", time.monotonic()
    with open(a.log, "a", encoding="utf-8") as log:
        log.write(f"--- {time.strftime('%Y-%m-%d %H:%M:%S %Z')} board {a.serial}, "
                  f"{a.passes} pass(es){', flash write test' if a.flash else ''}\n")
        os.write(fd, b"?\r")                    # "ready:" again, if it was printed already
        while result is None:
            if time.monotonic() - last > a.quiet_limit:
                print(f"run.py: no output for {a.quiet_limit} s", file=sys.stderr)
                return 2
            r, _, _ = select.select([fd], [], [], 1.0)
            if not r:
                continue
            chunk = os.read(fd, 4096)
            if not chunk:
                continue
            last = time.monotonic()
            buf += chunk
            while b"\n" in buf:
                raw, buf = buf.split(b"\n", 1)
                line = raw.decode("utf-8", "replace").rstrip("\r")
                print(line, flush=True)
                log.write(line + "\n")
                if line.startswith("ready:") and not seen_ready:
                    seen_ready = True
                    os.write(fd, f"{a.passes}{'f' if a.flash else ''}\r".encode())
                elif seen_ready and line.startswith(want):
                    result = "PASS" in line.split(":", 1)[1].split()[0]
    os.close(fd)
    return 0 if result else 1


if __name__ == "__main__":
    sys.exit(main())
