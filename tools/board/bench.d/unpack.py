# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""Unpacking: `gunzip` to a file and into a pipe, `tar xzf` of 30 files, the same data every time.

The three commands that docs/design/service-places.md §8 sets a limit for."""

import gzip
import hashlib
import io
import os
import random
import tarfile

import benchlib

GROUP = "unpack"
ORDER = 75
NEEDS_CARD = True
USES_DIR = True
FIGURES = [
    ("unpack.file", "KB/s", "higher", "`gunzip` of a text file, to a file"),
    ("unpack.pipe", "KB/s", "higher", "`gunzip -c` of it into `wc`"),
    ("unpack.tar", "KB/s", "higher", "`tar xzf` of 30 files"),
    ("unpack.tiny", "ms", "lower", "`gunzip -c` of 5 bytes into `wc`: what a start costs"),
    ("unpack.many", "ms", "lower", "`gunzip` of 30 such files in one command, to new files: a file"),
]
SIZE, FILES, LINE, TINY = 560 * 1024, 30, 80, 10
TYPED = 256                                     # the longest line the shell takes


def available(b):
    return None if b.installed("gzip") else "the program gzip isn't on this board"


def archives():
    """(the text, it as .gz, it cut into FILES files as .tgz)"""
    # Words and a number a line, of a length that packs to about 37 %, as the design's own data did.
    rng, lines = random.Random(4), []
    while len(lines) * LINE < SIZE:
        lines.append(f"{' '.join(rng.choice(benchlib.WORDS) for _ in range(8))} {rng.getrandbits(112):028x}".ljust(LINE - 1)[:LINE - 1]
                     .encode() + b"\n")
    text = b"".join(lines)
    buf, part = io.BytesIO(), -(-len(text) // FILES)
    with tarfile.open(fileobj=buf, mode="w", format=tarfile.USTAR_FORMAT) as tar:
        for i in range(FILES):
            data = text[i * part:(i + 1) * part]
            info = tarfile.TarInfo(f"un/f{i:02d}.txt")
            info.size, info.mode, info.mtime = len(data), 0o644, 1764892800
            tar.addfile(info, io.BytesIO(data))
    return text, gzip.compress(text, 6, mtime=0), gzip.compress(buf.getvalue(), 6, mtime=0)


def run(b):
    top = benchlib.DIR
    text, packed, tgz = archives()
    want = hashlib.sha256(text).hexdigest()
    puts = []
    for name, data in (("un.txt.gz", packed), ("un.tgz", tgz), ("un5.gz", gzip.compress(b"tiny\n", mtime=0))):
        path = os.path.join(b.tmp, name)
        with open(path, "wb") as f:
            f.write(data)
        puts.append(f"put {path} {top}/{name}")
    puts.append(f"-mkdir {top}/tiny")
    puts += [f"put {os.path.join(b.tmp, 'un5.gz')} {top}/tiny/t{i:02d}.txt.gz" for i in range(FILES)]
    s = b.sftp()
    try:
        s.run(puts)
    finally:
        s.close()

    b.add("unpack.file", b.rate(f"gunzip -k -f {top}/un.txt.gz", len(text), before=f"rm {top}/un.txt",
                                check=lambda o: "gave an error" if "gunzip: " in o else None))
    if want not in b.out(f"sha256sum {top}/un.txt", 120):
        b.fail(["unpack.file"], "the file's hash differs")
    b.add("unpack.pipe", b.rate(f"gunzip -c {top}/un.txt.gz | wc", len(text), check=lambda o: None
                                if benchlib.wc_bytes(o) == len(text) else "wrong size"))
    if b.installed("tar"):
        b.add("unpack.tar", b.rate(f"tar xzf {top}/un.tgz -C {top}", len(text), before=f"rm -r {top}/un",
                                   check=lambda o: "gave an error" if "tar: " in o else None))
        if want not in b.out(f"cat {top}/un/f*.txt | sha256sum", 120):
            b.fail(["unpack.tar"], "the files' hash differs")
    else:
        b.skip(["unpack.tar"], "the program tar isn't on this board")
    one = f"gunzip -c {top}/un5.gz | wc"
    times = min(TINY, (TYPED + 2) // (len(one) + 2))
    line = "; ".join([one] * times)

    def tiny():
        secs, out = b.run(line)
        if out.count("\n") != times - 1:
            raise benchlib.Failed("gunzip: not all of them", out[-300:])
        return secs * 1000 / times
    b.add("unpack.tiny", b.repeat(tiny))

    def many():
        b.out(f"rm {top}/tiny/*.txt", 120)      # replacing one takes 14 times as long as a new one, and would hide the start
        secs, out = b.run(f"gunzip -k -f {top}/tiny/*.gz")
        if out.count("5 bytes") != FILES:
            raise benchlib.Failed("gunzip: not all of the small files", out[-300:])
        return secs * 1000 / FILES
    b.add("unpack.many", b.repeat(many))
    if f"{FILES * 5}" not in b.out(f"cat {top}/tiny/*.txt | wc").split():
        b.fail(["unpack.many"], "the small files' size differs")
    b.out(f"rm -r {top}/tiny", 60)
    b.out(f"rm -r {top}/un", 60)
    for name in ("un.txt", "un.txt.gz", "un.tgz", "un5.gz"):
        b.out(f"rm {top}/{name}")
