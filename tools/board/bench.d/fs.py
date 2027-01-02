# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""Files on the card: `sd test`, a plain read, cp, gzip, zcat, a script writing small files.

`sd test` is the card's own rate, below the file system's users. It is console only: it runs
when SOS_CONSOLE_PASSWORD is set and the console's port is free, and is left out otherwise."""

import os
import re
import subprocess

import benchlib
import boardio

GROUP = "fs"
ORDER = 70
NEEDS_CARD = True
USES_DIR = True
FIGURES = [
    ("fs.sdtest.write", "KB/s", "higher", "`sd test`: the card's write rate (console)"),
    ("fs.sdtest.read", "KB/s", "higher", "`sd test`: the card's read rate (console)"),
    ("fs.read", "KB/s", "higher", "`wc` of the big file (a plain read)"),
    ("fs.cp", "KB/s", "higher", "`cp` of the big file"),
    ("fs.gzip", "KB/s", "higher", "`gzip -k` of the text file"),
    ("fs.gunzip", "KB/s", "higher", "`zcat` of it into `wc`"),
    ("fs.script.write", "files/s", "higher", "an `sh` script writing small files"),
]
SDTEST = ["fs.sdtest.write", "fs.sdtest.read"]


def console(b):
    """The board's console, logged in, or Skip with why there is none."""
    password = os.environ.get("SOS_CONSOLE_PASSWORD")
    port = b.a.port or boardio.console_port(b.board)
    if not password or not port:
        raise benchlib.Skip("console only: set SOS_CONSOLE_PASSWORD (and --port without "
                            "boards.conf)")
    if not os.path.exists(port):
        raise benchlib.Skip("the console's port isn't there")
    if subprocess.run(["fuser", "-s", port]).returncode == 0:
        raise benchlib.Skip("the console's port is open in another program")
    con = boardio.Console(port, password)
    try:
        con.login()
    except (boardio.Error, OSError):
        con.close()
        raise benchlib.Failed("no login on the console") from None
    return con


def sd_test_rates(out):
    """(write KB/s, read KB/s) from `sd test`'s two lines; Failed without them, or when the
    data it read back wasn't what it wrote."""
    mw = re.search(r"^write +\d+ KB: \d+ ms \((\d+) KB/s\)", out, re.M)
    mr = re.search(r"^read +\d+ KB: \d+ ms \((\d+) KB/s\), data (\S+)", out, re.M)
    if not mw or not mr:
        raise benchlib.Failed("sd test: no write and read lines")
    if mr.group(2) != "verified":
        raise benchlib.Failed("sd test: the data read back differs")
    return int(mw.group(1)), int(mr.group(1))


def sd_test(b):
    try:
        con = console(b)
    except benchlib.Skip as e:
        b.skip(SDTEST, str(e))
        return
    try:
        w, r = [], []
        for _ in range(b.a.repeat):
            rates = sd_test_rates(con.run(f"sd test {b.a.size}", timeout=300))
            w.append(rates[0])
            r.append(rates[1])
        b.add("fs.sdtest.write", w)
        b.add("fs.sdtest.read", r)
    except (boardio.Error, OSError) as e:
        b.fail(SDTEST, e.reason if isinstance(e, benchlib.Failed)
               else "the console didn't answer `sd test`")
    finally:
        con.close()


def run(b):
    d, top = b.data, benchlib.DIR
    sd_test(b)
    big, text = f"{top}/rand.bin", f"{top}/text.txt"
    b.add("fs.read", b.rate(f"wc {big}", d["big"], check=lambda o: None
                            if benchlib.wc_bytes(o) == d["big"] else "wrong size"))
    b.add("fs.cp", b.rate(f"cp {big} {top}/copy.bin", d["big"], before=f"rm {top}/copy.bin",
                          check=lambda o: "failed" if re.search(r"^cp: ", o, re.M) else None))
    if d["big_sha256"] not in b.out(f"sha256sum {top}/copy.bin", 120):
        b.fail(["fs.cp"], "the copy's hash differs")
    b.out(f"rm {top}/copy.bin")
    if b.installed("gzip"):
        b.add("fs.gzip", b.rate(f"gzip -k -f {text}", d["text"],
                                check=lambda o: None if "bytes from" in o else "no summary line"))
        b.add("fs.gunzip", b.rate(f"zcat {text}.gz | wc", d["text"], check=lambda o: None
                                  if benchlib.wc_bytes(o) == d["text"] else "wrong size"))
        b.out(f"rm {text}.gz")
    else:
        b.skip(["fs.gzip", "fs.gunzip"], "the program gzip isn't on this board")

    def script():
        b.out(f"rm -r {top}/s", 120)
        b.out(f"mkdir {top}/s")
        secs, out = b.script(f"{top}/write.sh", 300)
        if re.search(r"^sh: ", out, re.M):
            raise benchlib.Failed("sh write.sh stopped", out[-200:])
        return d["script_files"] / secs
    b.add("fs.script.write", b.repeat(script))
    n = benchlib.wc_lines(b.out(f"ls {top}/s | wc", 60))
    if n is None or n < d["script_files"]:
        b.fail(["fs.script.write"], "the script's files aren't all there")
    b.out(f"rm -r {top}/s", 120)
