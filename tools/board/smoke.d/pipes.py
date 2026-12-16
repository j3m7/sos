# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# smoke.py module: pipes, redirection and the pager, docs/feature-review.md section 9 (and the
# pipe steps of section 12). Over SSH, in /smoke-pipes. What it doesn't do: the man pager's
# search (keys and screen positions), and the timing of a file being written (step 9a).

import re

SECTION = "9"
DIR = "/smoke-pipes"
FILES = ["t.txt", "h.txt", "d.gz"]


def _counts(out):
    m = re.search(r"^(\d+) (\d+) (\d+)$", out, re.M)
    return m.groups() if m else None


def same_counts(a, b, before=()):
    """Two commands whose `wc` counts must be equal (after the commands in `before`)."""
    def check(ssh):
        for c in before:
            ssh.run(c)
        x, y = _counts(ssh.run(a)), _counts(ssh.run(b))
        if not x or not y:
            return False, f"no counts from {a!r} or {b!r}"
        return (x == y), "" if x == y else f"{a!r} gave {x}, {b!r} gave {y}"
    return check


def lines_all_match(cmd, rx, at_least=1):
    def check(ssh):
        lines = [l for l in ssh.run(cmd).splitlines() if l.strip()]
        bad = [l for l in lines if not re.search(rx, l)]
        if len(lines) < at_least:
            return False, f"{len(lines)} line(s), wanted at least {at_least}"
        return (not bad), "" if not bad else f"a line without {rx!r}: {bad[0][:120]!r}"
    return check


def then_expect(before, cmd, patterns):
    """Runs `before`, then `cmd`, whose output must match every pattern."""
    def check(ssh):
        ssh.run(before)
        out = ssh.run(cmd)
        missing = [p for p in patterns if not re.search(p, out, re.M)]
        return (not missing), "" if not missing else f"no match for {missing[0]!r}: {out[:200]!r}"
    return check


def line_count(cmd, n):
    def check(ssh):
        lines = [l for l in ssh.run(cmd).splitlines() if l.strip()]
        return (len(lines) == n), "" if len(lines) == n else f"{len(lines)} lines, wanted {n}"
    return check


def no_hash(cmd):
    def check(ssh):
        out = ssh.run(cmd)
        if re.search(r"\b[0-9a-f]{64}\b", out):
            return False, f"a hash came out: {out[:200]!r}"
        return ("no such file" in out), "" if "no such file" in out else f"no error: {out[:200]!r}"
    return check


def glob_case(ssh):
    """A pattern in the other case: exFAT's names match without regard to case, so *.TXT gives
    the .txt files; ext4's names are case-sensitive (docs/design/ext4.md §15, "Names"), so it
    matches nothing and the command gets the pattern as it was typed."""
    ext4 = re.search(r"^volume: +ext4", ssh.run("sd"), re.M) is not None
    out = ssh.run("wc /smoke-pipes/*.TXT")
    if ext4:
        want = [r"\*\.TXT: invalid name"]
    else:
        want = [r"^\d+ \d+ \d+ /smoke-pipes/h\.txt\n\d+ \d+ \d+ /smoke-pipes/t\.txt\n"
                r"\d+ \d+ \d+ total$"]
    missing = [p for p in want if not re.search(p, out, re.M)]
    kind = "ext4" if ext4 else "exFAT"
    return (not missing), "" if not missing else f"on {kind}, no match for {missing[0]!r}: {out[:200]!r}"


# (name, command, patterns) or (name, check function taking the SSH channel), in order.
STEPS = [
    ("grep", lines_all_match("dmesg | grep sshd", r"sshd")),
    ("grep -v", ("dmesg | grep -v sshd | grep sshd | wc", [r"^0 0 0$"])),
    ("wc", ("help | wc", [r"^\d+ \d+ \d+$"])),
    ("head", line_count("dmesg | head 3", 3)),
    ("tail", line_count("dmesg | tail 3", 3)),
    ("tee", same_counts("dmesg | grep sshd | tee /smoke-pipes/t.txt | wc",
                        "cat /smoke-pipes/t.txt | wc")),
    ("redirect >", same_counts("cat /smoke-pipes/h.txt | wc", "help | wc",
                               before=["help > /smoke-pipes/h.txt"])),
    ("error not piped", ("ls /smoke-pipes/nosuch | wc", [r"no such file", r"^0 0 0$"])),
    ("refused producer", no_hash("ls /smoke-pipes/nosuch | sha256sum")),
    ("gzip in a pipe", then_expect("dmesg | gzip > /smoke-pipes/d.gz",
                                   "zcat /smoke-pipes/d.gz | head 1", [r"^\[ *\d+\.\d+\] "])),
    # #986: several files, with GNU's markers.
    ("cat several", same_counts("cat /smoke-pipes/t.txt /smoke-pipes/h.txt /smoke-pipes/t.txt | wc | grep -v x",
                                "cat /smoke-pipes/t.txt /smoke-pipes/t.txt /smoke-pipes/h.txt | wc")),
    ("wc several", ("wc /smoke-pipes/t.txt /smoke-pipes/h.txt",
                    [r"^\d+ \d+ \d+ /smoke-pipes/t\.txt$", r"^\d+ \d+ \d+ /smoke-pipes/h\.txt$",
                     r"^\d+ \d+ \d+ total$"])),
    ("head several", ("head 1 /smoke-pipes/t.txt /smoke-pipes/h.txt",
                      [r"^==> /smoke-pipes/t\.txt <==$", r"^==> /smoke-pipes/h\.txt <==$"])),
    ("tail several", ("tail 1 /smoke-pipes/t.txt /smoke-pipes/nosuch /smoke-pipes/h.txt",
                      [r"^==> /smoke-pipes/t\.txt <==$", r"nosuch: no such file", r"^==> /smoke-pipes/h\.txt <==$"])),
    ("grep several", lines_all_match("grep -n sshd /smoke-pipes/t.txt /smoke-pipes/t.txt", r"^/smoke-pipes/t\.txt:\d+:.*sshd")),
    ("ls several", ("ls /smoke-pipes/ /", [r"^/smoke-pipes/:$", r"^/:$"])),
    # #970: patterns expanded into the names that match, sorted.
    ("glob wc", ("wc /smoke-pipes/*.txt",
                 [r"^\d+ \d+ \d+ /smoke-pipes/h\.txt\n\d+ \d+ \d+ /smoke-pipes/t\.txt\n\d+ \d+ \d+ total$"])),
    ("glob case", glob_case),
    ("glob dirs", ("ls /smoke-pip*/", [r"\bt\.txt\b", r"\bh\.txt\b"])),
    ("glob no match", ("cat /smoke-pipes/*.none", [r"\*\.none: invalid name"])),
    ("glob ambiguous", ("help > /smoke-pipes/*.txt", [r"ambiguous redirect: /smoke-pipes/\*\.txt"])),
    ("binary to terminal", ("dmesg | gzip", [r"compressed data not written to the terminal"])),
    ("pager", ("help | more", [r"\bhelp\b", r"q quits"], {"keys": "q"})),
]
