# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""SFTP: the big file up and down, and small files up, listed and removed."""

import hashlib
import os

import benchlib

GROUP = "sftp"
ORDER = 60
NEEDS_CARD = True
USES_DIR = True
FIGURES = [
    ("sftp.put", "KB/s", "higher", "SFTP upload of the big file"),
    ("sftp.get", "KB/s", "higher", "SFTP download of the big file"),
    ("sftp.put.small", "files/s", "higher", "SFTP upload of 1 KB files"),
    ("sftp.ls", "ms", "lower", "SFTP listing of those files' directory"),
    ("sftp.rm.small", "files/s", "higher", "SFTP removal of those files"),
]


def run(b):
    d, tmp, top = b.data, b.tmp, benchlib.DIR
    s = b.sftp()
    try:
        def put():
            s.run([f"-rm {top}/up.bin"])
            return d["big"] / 1024 / s.run([f"put {tmp}/rand.bin {top}/up.bin"])
        b.add("sftp.put", b.repeat(put))
        if d["big_sha256"] not in b.out(f"sha256sum {top}/up.bin", 120):
            b.fail(["sftp.put"], "the uploaded file's hash differs")

        def get():
            back = os.path.join(tmp, "back.bin")
            secs = s.run([f"get {top}/up.bin {back}"])
            with open(back, "rb") as f:
                if hashlib.sha256(f.read()).hexdigest() != d["big_sha256"]:
                    raise benchlib.Failed("the downloaded file's hash differs")
            os.unlink(back)
            return d["big"] / 1024 / secs
        b.add("sftp.get", b.repeat(get))
        s.run([f"rm {top}/up.bin"])

        names = sorted(os.listdir(os.path.join(tmp, "small")))
        s.run([f"mkdir {top}/small"])
        secs = s.run([f"put {tmp}/small/{n} {top}/small/{n}" for n in names])
        b.add("sftp.put.small", [len(names) / secs], extra={"files": len(names)})
        b.add("sftp.ls", b.repeat(lambda: s.run([f"ls -l {top}/small"]) * 1000))
        secs = s.run([f"rm {top}/small/{n}" for n in names] + [f"rmdir {top}/small"])
        b.add("sftp.rm.small", [len(names) / secs])
    finally:
        s.close()
