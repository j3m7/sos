#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""Run command lines on a board as root, over SSH, and check what each one said.

    tools/board/rootrun.py root@<host> <line> <expect> [<line> <expect> ...]

Each <line> is typed into one `ssh -T` session (boardio.Ssh: a line is sent when the previous one
has ended, which is when the board shows its prompt, not after a guess at how long it takes), and
what it printed must match the regular expression <expect>. An empty <expect> means the line must
print nothing at all: the commands it is for (`rm`) say nothing when they work, and a refusal
or an error is told in whatever words the firmware has for it ("needs root", "only on the serial
console", "not allowed to change this path", "no such file"), which no list of them would
keep up with. Every line is run, even after one that failed, so a
cleanup line at the end still cleans up; the exit status says whether they all did what they were
expected to.

Used by tools/man-install.sh and tools/tz-install.sh, which put a file in /var/conf and have root
install it (docs/design/users.md §8.1). The login must be root's: `root@<host>`.

Exit status: 0 every line did what was expected, 1 one did not, 2 the login or usage failed.
"""

import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import boardio  # noqa: E402

LINE_TIMEOUT = 180                  # a download and an install take a while


def main(argv):
    if len(argv) < 4 or len(argv) % 2 != 0:
        print(__doc__.split("\n\n")[0], file=sys.stderr)
        print("usage: rootrun.py root@<host> <line> <expect> [<line> <expect> ...]", file=sys.stderr)
        return 2
    target, steps = argv[1], list(zip(argv[2::2], argv[3::2]))
    user, _, host = target.rpartition("@")
    if user != "root":
        print(f"rootrun: needs a root login (root@<host>), not {target!r}", file=sys.stderr)
        return 2
    ch = boardio.Ssh(host, user)
    try:
        ch.login()
    except (boardio.Error, OSError) as e:
        print(f"rootrun: {e}", file=sys.stderr)
        return 2
    ok = True
    try:
        for line, expect in steps:
            out = boardio.clean(ch.run(line, LINE_TIMEOUT))
            print(f"{host}# {line}")
            if out:
                print(out)
            good = bool(re.search(expect, out, re.M)) if expect else not out.strip()
            if not good:
                print(f"rootrun: not what was expected from {line!r}"
                      + (f" (wanted /{expect}/)" if expect else ""), file=sys.stderr)
                ok = False
    except (boardio.Error, OSError) as e:
        print(f"rootrun: {e}", file=sys.stderr)
        ok = False
    finally:
        ch.close()
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))
