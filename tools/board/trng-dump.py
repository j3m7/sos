#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Raw TRNG samples from a board, for NIST's SP 800-90B entropy tool (#936). Runs
# `health trng-dump` on the board's USB console (a test build: SOS_TEST_COMMANDS), checks the
# capture, and writes one byte per sample (0 or 1), the input of `ea_non_iid <file> 1`:
#
#   SOS_CONSOLE_PASSWORD=... tools/board/trng-dump.py --board dev-2 --who NAME --out dev2.bin
#   ea_non_iid -v dev2.bin 1
#
# --from <capture> checks a saved capture instead of running the board; --capture <file> keeps
# the text that came. The line format is src/core/trng_dump.h's. A capture is refused unless it
# is whole: the header, every data line once and in order, each 96 hex digits, and the done line
# whose counts agree with the header and the lines. Other lines (the log) are left out; a `trng`
# line that doesn't parse, or the run's "stopped" line, refuses the capture.
#
# A measurement tool only: these samples are drawn fresh for the dump and used for no key.

import argparse
import os
import re
import sys

import boardio

LINE_SAMPLES = 384
HEADER = re.compile(r"^trng dump: (\d+) samples in (\d+) lines of 384 ")
DATA = re.compile(r"^trng (\d{6}) ([0-9a-f]{96})$")
DONE = re.compile(r"^trng dump: done: (\d+) samples in (\d+) lines; blocks thrown away: (\d+) "
                  r"by the CRNGT, (\d+) by the corrector; (\d+) ms sampling$")


class Refused(Exception):
    pass


def parse(text):
    """The samples of a whole capture as bytes (one per sample, 0 or 1) and the done line's
    numbers; raises Refused with why, for a capture that is short, garbled or stopped."""
    header = done = None
    data = []
    for n, raw in enumerate(text.splitlines(), 1):
        line = raw.strip()
        if not line.startswith("trng "):
            continue                                    # the log, the prompt, the echo
        if line.startswith("trng dump: stopped"):
            raise Refused(f"line {n}: the run stopped: {line}")
        m = HEADER.match(line)
        if m:
            if header or data:
                raise Refused(f"line {n}: a second header")
            header = (int(m.group(1)), int(m.group(2)))
            continue
        m = DONE.match(line)
        if m:
            if done:
                raise Refused(f"line {n}: a second done line")
            done = tuple(int(g) for g in m.groups())
            continue
        m = DATA.match(line)
        if not m or not header or done:
            raise Refused(f"line {n}: not a data line in place: {line[:60]!r}")
        if int(m.group(1)) != len(data):
            raise Refused(f"line {n}: line {int(m.group(1))} where {len(data)} was due")
        data.append(bytes.fromhex(m.group(2)))
    if not header:
        raise Refused("no header line")
    if not done:
        raise Refused(f"no done line: the capture is short ({len(data)} of {header[1]} lines)")
    samples, lines = header
    if len(data) != lines or done[1] != lines:
        raise Refused(f"{len(data)} data lines, the header says {lines}, the done line {done[1]}")
    if samples != lines * LINE_SAMPLES or done[0] != samples:
        raise Refused(f"samples: header {samples}, done line {done[0]}, lines {lines * 384}")
    out = bytearray(samples)
    k = 0
    for chunk in data:
        for byte in chunk:
            for bit in range(8):                        # sample k is bit k % 8 of byte k / 8
                out[k] = (byte >> bit) & 1
                k += 1
    return bytes(out), {"samples": samples, "crngt": done[2], "vn": done[3], "ms": done[4]}


def capture(board_name, who, samples):
    board, why = boardio.pick_board(board_name)
    if not board:
        raise Refused(why or "no board: name one with --board")
    if board.get("shared") and not who:
        raise Refused(f"--who is required: {board['name']} is shared")
    if who:
        why = boardio.slot_holder_check(who, board["name"])
        if why:
            raise Refused(why)
    password = os.environ.get("SOS_CONSOLE_PASSWORD")
    if not password:
        raise Refused("set SOS_CONSOLE_PASSWORD (the console's password)")
    con = boardio.Console(boardio.console_port(board), password)
    try:
        con.login()
        # About 1.7 ms of sampling per 768 samples, and the console's own pace: minutes at most.
        return con.run(f"health trng-dump {samples}", timeout=900)
    finally:
        con.close()


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--board", help="the board's name in boards.conf")
    ap.add_argument("--who", help="the name you hold its slot under (a shared board)")
    ap.add_argument("--samples", type=int, default=1000000)
    ap.add_argument("--from", dest="src", metavar="CAPTURE", help="check a saved capture")
    ap.add_argument("--capture", help="keep the capture's text in this file")
    ap.add_argument("--out", required=True, help="the samples, one byte each, for ea_non_iid")
    args = ap.parse_args()
    try:
        if args.src:
            with open(args.src, encoding="utf-8", errors="replace") as f:
                text = f.read()
        else:
            text = capture(args.board, args.who, args.samples)
        if args.capture:
            with open(args.capture, "w", encoding="utf-8") as f:
                f.write(text)
        samples, info = parse(text)
    except (Refused, boardio.Error, OSError) as e:
        print(f"trng-dump: {e}", file=sys.stderr)
        return 1
    with open(args.out, "wb") as f:
        f.write(samples)
    ones = sum(samples)
    print(f"trng-dump: {info['samples']} samples to {args.out} ({ones / len(samples):.4f} ones); "
          f"blocks thrown away: {info['crngt']} by the CRNGT, {info['vn']} by the corrector; "
          f"{info['ms']} ms sampling")
    print(f"next: ea_non_iid -v {args.out} 1")
    return 0


if __name__ == "__main__":
    sys.exit(main())
