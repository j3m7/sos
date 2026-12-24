#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Benchmarks of a board, to compare one release of SOS with another: it times what a person
# waits for (an SSH login, a keystroke's echo, an SFTP transfer, a download, a mail sync, file
# commands on the card, Lua, a boot), writes the figures to a JSON file and a markdown page, and
# compares two such files. docs/development.md, "Board benchmark run"; the results kept per
# release are in docs/benchmarks/.
#
#   tools/board/bench.py run --who NAME [--board B] [--label v0.1.0] [--out DIR/NAME]
#   tools/board/bench.py run --who NAME --only ssh,lua     (only those groups)
#   tools/board/bench.py run --who NAME --quick            (one sample each, small files, no
#                                                           reboot: a look, not a comparison)
#   tools/board/bench.py compare OLD.json NEW.json [--markdown] [--threshold 5]
#   tools/board/bench.py report RUN.json                   (the run's markdown page again)
#   tools/board/bench.py list                              (the benchmarks, without a board)
#
# The benchmarks are modules, one per feature area, in tools/board/bench.d/ (benchlib.py says
# what a module holds): a new feature adds a module or figures to one, and a figure an older
# release can't give is left out there with the reason, and shows as "new" in a comparison.
#
# Every time is taken on the workstation, from the moment a line is sent to the moment its
# prompt is back: v0.1.0 has no `time <command line>`, and one clock for every release is what
# makes them comparable. So each figure includes the Wi-Fi round trip (`ssh.command` shows its
# size). A benchmark runs --repeat times; its figure is the median, and `compare` calls a
# change real only when it is over the threshold and the two sets of samples don't overlap.
#
# Run the releases the same way: the same board, card, place and access point, the same
# options, one after the other. The test data comes from a fixed seed, so every run gets the
# same bytes. A run works in /bench on the card (removed at the end), restarts the board once
# (`reboot`: the boot time, and every run then starts from the same state), and with the mail
# group adds a mail account entry of its own on the console and removes it. It changes nothing
# else: no settings, no clock, no flash, and nothing on the mail server. A shared board's slot
# must be yours (tools/board/lock.sh). Exits 0 when every benchmark ran, 1 when one failed, 2
# when it couldn't start.
#
# What it writes holds nothing that names the board or its network: no serial, address, host
# name or account, and no output of the board beyond the figures.

import argparse
import json
import os
import re
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import boardio  # noqa: E402
import benchlib  # noqa: E402
from benchlib import die  # noqa: E402

BOARD_TYPES = {"pico2_w": "Pico 2 W", "pimoroni_pico_plus2_w_rp2350": "Pico Plus 2 W"}


def cmd_run(a, mods):
    groups = [m.GROUP for m in mods]
    for opt in (a.only, a.skip):
        unknown = set(opt.split(",")) - set(groups) if opt else None
        if unknown:
            die(f"no group {', '.join(sorted(unknown))} (groups: {', '.join(groups)})")
    wanted = [m for m in mods if (not a.only or m.GROUP in a.only.split(","))
              and not (a.skip and m.GROUP in a.skip.split(","))]
    if a.quick:
        a.repeat, a.size, a.text = 1, min(a.size, 512), min(a.text, 256)
        a.files, a.messages = min(a.files, 100), min(a.messages, 20)
        wanted = [m for m in wanted if not getattr(m, "SLOW", False)]
    if a.no_reboot:
        wanted = [m for m in wanted if m.GROUP != "boot"]
    if a.no_card:
        wanted = [m for m in wanted if not m.NEEDS_CARD]
    if not wanted:
        die("nothing to run")

    board, host, why = boardio.pick_target(a.board, a.host)
    if why:
        die(why)
    if board["shared"]:
        if not a.who:
            die(f"--who is required: {board['name']} is shared (the name you hold its slot under)")
        why = boardio.slot_holder_check(a.who, board["name"])
        if why:
            die(why)

    b = benchlib.Bench(a, board, host, benchlib.catalog(mods))
    started = time.strftime("%Y-%m-%d %H:%M UTC", time.gmtime())
    t0 = time.monotonic()
    try:
        b.open()
        image = b.read_image()
    except boardio.Error as e:
        die(f"no SSH login on {host}: {e}")
    if image["no_carrier"] and not a.no_card:
        die("the image is built for no carrier (no card code): run with --no-card")
    # What the files call the board: its type, never its name on this machine or its serial.
    b.board_label = a.board_label or image["board_type"] or \
        BOARD_TYPES.get(board.get("board") or "pico2_w", "board")
    label = a.label or image["release"]
    names = [m.GROUP for m in wanted]
    print(f"benchmark run on {board['name']} ({host}), {started}: {image['version']}")
    print(f"label {label!r}, board {b.board_label!r}; groups: {', '.join(names)}; repeat "
          f"{a.repeat}, big file {a.size} KB, text {a.text} KB, directory of {a.files} files")

    with tempfile.TemporaryDirectory(prefix="sos-bench-") as tmp:
        b.tmp = tmp
        uploaded = False
        try:
            for m in wanted:
                if b.card and getattr(m, "USES_DIR", False) and not uploaded:
                    b.data = benchlib.make_data(tmp, a.size, a.text, a.files, a.small)
                    try:
                        benchlib.upload(b)
                    except boardio.Error as e:
                        die(str(e))
                    uploaded = True
                    m_card = re.search(r"^card: +(.*)$", b.out("sd"), re.M)
                    b.image["card"] = m_card.group(1).strip() if m_card else None
                print(f"{m.GROUP}:", flush=True)
                benchlib.run_group(b, m)
            print("end:", flush=True)
            for m in wanted:
                if hasattr(m, "finish"):
                    benchlib.run_group(b, m, m.finish)
        finally:
            if b.ssh and uploaded:
                try:
                    b.out(f"rm -r {benchlib.DIR}", 900)
                    if re.search(rf"(^| ){benchlib.DIR.strip('/')}/?$", b.out(f"ls {b.ssh.at_top()}"), re.M):
                        print(f"bench: {benchlib.DIR} is still on the card", file=sys.stderr)
                except boardio.Error as e:
                    print(f"bench: cleanup: {e}", file=sys.stderr)
            b.close()

    doc = benchlib.document(b, label, started, time.monotonic() - t0, names)
    base = a.out or f"bench-{re.sub(r'[^A-Za-z0-9._-]+', '-', label)}"
    base = base[:-5] if base.endswith(".json") else base
    with open(base + ".json", "w") as f:
        json.dump(doc, f, indent=1)
        f.write("\n")
    with open(base + ".md", "w") as f:
        f.write(benchlib.report_text(doc, b.figures))
    print(f"{len(b.results)} figures, {len(b.skipped)} skipped, {len(b.failed)} failed, in "
          f"{benchlib.duration(doc['seconds'])}; written: {base}.json and {base}.md")
    for bid, why in b.failed.items():
        print(f"FAILED {bid}: {why}")
    return 1 if b.failed else 0


def load_result(path):
    try:
        with open(path) as f:
            doc = json.load(f)
    except (OSError, ValueError) as e:
        die(f"{path}: {e}")
    if not isinstance(doc, dict) or doc.get("schema") != benchlib.SCHEMA:
        die(f"{path}: not a bench.py result of this version")
    return doc


def cmd_compare(a, mods):
    print(benchlib.compare_text(load_result(a.old), load_result(a.new), benchlib.catalog(mods),
                                a.threshold, a.markdown))
    return 0


def cmd_report(a, mods):
    sys.stdout.write(benchlib.report_text(load_result(a.result), benchlib.catalog(mods)))
    return 0


def cmd_list(_, mods):
    for m in mods:
        where = "needs the card" if m.NEEDS_CARD else "runs without a card"
        print(f"{m.GROUP} ({where}): {(m.__doc__ or '').strip().splitlines()[0]}")
        for bid, unit, better, title in m.FIGURES:
            print(f"  {bid:<22} {unit:<8} {better:<7} {title}")
    return 0


def main():
    mods = benchlib.load_modules()
    groups = ", ".join(m.GROUP for m in mods)
    ap = argparse.ArgumentParser(description="Benchmarks of a board, and their comparison "
                                 "between two releases.")
    sub = ap.add_subparsers(dest="cmd", required=True)
    r = sub.add_parser("run", help="run the benchmarks on a board and write the result files")
    r.add_argument("--who", help="your name in the board slot (tools/board/lock.sh)")
    r.add_argument("--board", help="the board's name in boards.conf (default: its one shared "
                   "board)")
    r.add_argument("--host", help="the board's SSH address (default: its `host` in boards.conf)")
    r.add_argument("--user", help="SSH user: a user of the board, with the key listed for it (default: ssh's own choice)")
    r.add_argument("--port", help="the console's serial port, for `sd test` and the mail "
                   "account (default: the board's, by its serial in boards.conf)")
    r.add_argument("--label", help="the run's name in a comparison (default: the image's "
                   "release, as `version` gives it)")
    r.add_argument("--board-label", help="what the result files call the board, e.g. 'Pico 2 W "
                   "+ Adalogger' (default: its type)")
    r.add_argument("--out", help="the result files' path without extension: .json and .md "
                   "are written (default: bench-<label>)")
    r.add_argument("--only", help="comma-separated groups: " + groups)
    r.add_argument("--skip", help="comma-separated groups to leave out")
    r.add_argument("--repeat", type=int, default=3, help="samples of each benchmark (default 3)")
    r.add_argument("--size", type=int, default=4096, help="the big file, in KB (default 4096)")
    r.add_argument("--text", type=int, default=1024, help="the text file, in KB (default 1024)")
    r.add_argument("--files", type=int, default=1000, help="files in the big directory "
                   "(default 1000)")
    r.add_argument("--small", type=int, default=50, help="1 KB files sent by SFTP (default 50)")
    r.add_argument("--messages", type=int, default=250, help="messages the mail group keeps of "
                   "the INBOX (default 250)")
    r.add_argument("--quick", action="store_true", help="one sample, small files, no reboot, "
                   "idle wait or mail")
    r.add_argument("--no-reboot", action="store_true", help="leave the boot group out")
    r.add_argument("--no-card", action="store_true", help="a board without a card: leave out "
                   "the groups that need it")
    r.add_argument("--http-base", help="a tools/test/http-test-server.py the board can reach, "
                   "e.g. http://192.168.1.10:8080 (default: one started here)")
    r.add_argument("--image", help="the image's sos.bin, to record its size")
    r.set_defaults(fn=cmd_run)
    c = sub.add_parser("compare", help="compare two result files")
    c.add_argument("old")
    c.add_argument("new")
    c.add_argument("--threshold", type=float, default=5.0, help="percent a figure must change "
                   "by to count (default 5)")
    c.add_argument("--markdown", action="store_true", help="a table for docs/benchmarks/")
    c.set_defaults(fn=cmd_compare)
    p = sub.add_parser("report", help="a result file as its markdown page")
    p.add_argument("result")
    p.set_defaults(fn=cmd_report)
    ls = sub.add_parser("list", help="list the benchmarks")
    ls.set_defaults(fn=cmd_list)
    a = ap.parse_args()
    return a.fn(a, mods)


if __name__ == "__main__":
    sys.exit(main())
