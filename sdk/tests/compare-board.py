#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""The programs of two builds beside each other on a board: two compilers, or two C libraries. About 10 minutes. By hand only,
on a Pico Plus 2 W.

    sdk/tests/compare-board.py --board <name> --who <who holds its slot> --kit <directory> [<option>...] <name> <name> [<step>...]

compare-kit.sh makes the kit: a directory for each build, whose names are the two arguments (so `gcc tcc` for kit/gcc and kit/tcc), want/ and
mail/. Each build must give what the PC gives, and both the same (`maths` is only compared between the two). The user must be allowed to run native programs.
Steps, all but the last two if none is named: hello library hostile shell asks stops four mail screens irc cc make times login chat.
  cc, make, times   the board's `cc`; each --cc-run "<command>" is one more, as typed in ~/compare/w, and --cc <directory> is copied to
                    ~/compare/cc before: `--cc sdk/out/card/var/cc --cc-run ../cc/cc`. `times` prints figures, without limits
  login             with --login <file> alone: `mail check`, and a sync of the folder --login-folder, with the account in that file
                    (MAIL_TEST_HOST=, MAIL_TEST_USER=, MAIL_TEST_APP_PASSWORD=; mode 600). It is an account for tests. The password is typed at
                    SOS's question, never shown, and removed with its secret. Nothing is changed on the server or sent
  chat              with --chat <server> alone: one connection over TLS for each build's irc, a random nick, a channel of its own,
                    three lines, /quit. A server that doesn't want it isn't asked again
It stops at the first result it doesn't expect, removes what it made, also after Ctrl-C, SIGTERM and SIGHUP, and then says whether the memory, the installed programs and
core 1 are as before. Its files are in ~/compare; mail's in the user's mail directory, by the names cmp-mail and cmp-login.
No flashing, no restart, no settings. From a git checkout: the board's lock needs it. Try a change of this script with compare-standin.sh first.
Exit status 0: all as expected. 3: nothing was wrong, but a line of --known was, or something couldn't be tested. 1: the rest.
"""
import argparse
import collections
import os
import pty
import re
import secrets
import select
import signal
import struct
import subprocess
import sys
import termios
import threading
import time
import fcntl

ROOT = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "../.."))
sys.path.insert(0, os.path.join(ROOT, "tools/board"))
import boardio  # noqa: E402
from soaklib import KEYS  # noqa: E402

ALL = "hello library hostile shell asks stops four mail screens irc cc make times login chat".split()
ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
ap.add_argument("--board")
ap.add_argument("--who", required=True)
ap.add_argument("--user", default=os.environ.get("SOS_BOARD_USER"), help="on the board (default: $SOS_BOARD_USER)")
ap.add_argument("--kit", required=True)
ap.add_argument("--image", help="the commit the board must run")
ap.add_argument("--cc", metavar="DIRECTORY")
ap.add_argument("--cc-run", action="append", default=[], metavar="COMMAND")
ap.add_argument("--no-cc", action="store_true", help="the board has no `cc` installed: only those of --cc-run")
ap.add_argument("--login", metavar="FILE")
ap.add_argument("--login-folder", metavar="NAME", help="a folder of that account to sync")
ap.add_argument("--chat", metavar="SERVER")
ap.add_argument("--partial", action="store_true", help="programs named in MISSING are left out")
ap.add_argument("--go-on", action="store_true")
ap.add_argument("--next", action="store_true", help="a wrong line ends its step only, and the next one begins")
ap.add_argument("--known", action="append", default=[], metavar="TEXT", help="a checked line with this in its name may be wrong: "
                "it is understood, and the run goes on after it (once for each)")
ap.add_argument("--limit", type=int, default=1380, help="no step starts after so many seconds")
ap.add_argument("builds", nargs=2)
ap.add_argument("steps", nargs="*")
args = ap.parse_args()
if not args.user:
    ap.error("--user or SOS_BOARD_USER: the user on the board")
for name, given in (("login", args.login), ("chat", args.chat)):
    if name in args.steps and not given:
        ap.error(f"the step {name} needs --{name}")
STANDIN = bool(os.environ.get("STANDIN"))
if STANDIN:
    HOST = "standin"
else:
    board, HOST, why = boardio.pick_target(args.board)
    why = why or boardio.slot_holder_check(args.who, board["name"])
    if why:
        sys.exit(why)
STEPS = args.steps or [s for s in ALL if (s != "login" or args.login) and (s != "chat" or args.chat)]
if set(STEPS) - set(ALL):
    sys.exit(f"steps: {' '.join(ALL)}")
OPT = ["-o", "BatchMode=yes", "-o", "ConnectTimeout=10"]
KEY = [os.path.expanduser(x) for x in KEYS.get(args.user, [])]
PROMPT = rf"{args.user}@[\w-]+> $"
KIT, BOTH = os.path.abspath(args.kit), tuple(args.builds)
began = time.monotonic()
bad, count = 0, 0
known, unused = [], list(args.known)    # differences that --known names, and those of it that didn't come yet
untested, ended = [], []                # what was asked for and couldn't be tested; steps that --next left early
hidden = []                             # what no line of the log may show


class Stop(Exception):
    pass


class Ended(BaseException):
    """Ctrl-C, SIGTERM or SIGHUP: no `except` of a step takes it for something else."""


def masked(text):
    for x in hidden:
        text = text.replace(x, "<hidden>")
    return text


def say(ok, what, got="", must=False):
    """One checked line; the run ends at the first that is wrong. must: whatever the options, what follows would do harm."""
    global bad, count
    count += 1
    if not ok and not must and any(x in what for x in unused):
        unused.remove(next(x for x in unused if x in what))
        print(f"{time.monotonic() - began:6.0f} KNOWN {what}\n       got: {masked(repr(got))[-300:]}", flush=True)
        known.append(what)
        return ok
    bad += not ok
    print(f"{time.monotonic() - began:6.0f} {'ok  ' if ok else 'BAD '} {what}" + ("" if ok else "\n       got: " + masked(repr(got))[-700:]), flush=True)
    if not ok and (must or not args.go_on):
        raise Stop(what)
    return ok


def plain(b):
    return boardio.clean(b.decode("utf-8", "replace"))


Said = collections.namedtuple("Said", "code out err")


def ex(line, user=None, timeout=90):
    """`ssh board <line>`: its exit code, output and messages. A connection that fails is tried once more: a session may
    not be free yet. No answer is never a result: it raises Stop."""
    user = user or args.user
    if len(line) > 250:
        raise Stop(f"too long for a line: {line}")
    for again in (True, False):
        try:
            p = subprocess.run(["ssh", *OPT, *(KEY if user == args.user else ()), f"{user}@{HOST}", line], stdin=subprocess.DEVNULL,
                               capture_output=True, timeout=timeout)
        except subprocess.TimeoutExpired:
            raise Stop(f"no end after {timeout} s: {line}") from None
        if p.returncode != 255:
            return Said(p.returncode, plain(p.stdout), plain(p.stderr))
        if again:
            time.sleep(3)
    raise Stop(f"no connection for: {line}: {plain(p.stderr).strip()[-200:]}")


def there(path):
    """Whether the board has this file or directory."""
    r = ex(f"ls {path}")
    if r.code and not re.search("no such (file|directory)", r.out + r.err, re.I):      # the second: one on the way is missing
        raise Stop(f"ls {path}: {tuple(r)}")
    return r.code == 0


def home():
    """The names in the user's home."""
    r = ex("ls -a")
    if r.code or "." not in r.out.split():
        raise Stop(f"ls -a: {tuple(r)}")
    return [x.strip().rstrip("/") for x in r.out.splitlines()]


def root(line, timeout=60):
    r = ex(line, "root", timeout)
    return r.out + r.err


def w(line, timeout=90):
    """In ~/compare/w, the run's own empty directory."""
    return ex("cd compare/w; " + line, timeout=timeout)


def expect(what, r, code=0, out=None, err=""):
    """out, err: a pattern, or for `out` a tuple of texts of which it must be one, whole. None: not looked at."""
    good = r.code == code
    if isinstance(out, tuple):
        good &= r.out in out
    elif out is not None:
        good &= re.search(out, r.out, re.M) is not None
    if err is not None:
        good &= re.search(err, r.err, re.M) is not None if err else r.err == ""
    return say(good, what, tuple(r) if len(r.out) < 1500 else (r.code, differs(r.out, out), r.err))


def differs(got, wants):
    if not isinstance(wants, tuple):
        return got[-400:]
    a, b = got.splitlines(), wants[0].splitlines()
    n = next((i for i, (x, y) in enumerate(zip(a, b)) if x != y), min(len(a), len(b)))
    return f"line {n + 1} of {len(a)} ({len(b)} expected): {a[n:n + 1]} for {b[n:n + 1]}"


def want(name):
    with open(f"{KIT}/want/{name}", encoding="utf-8", errors="replace", newline="") as f:
        return boardio.clean(f.read())


def have(name):
    """The builds whose kit has this program: both, but with --partial."""
    return [v for v in BOTH if os.path.exists(f"{KIT}/{v}/{name}")]


def sftp(lines, timeout=400):
    p = subprocess.run(["sftp", *OPT, *KEY, "-b", "-", f"{args.user}@{HOST}"], input="\n".join(lines) + "\n", capture_output=True,
                       text=True, timeout=timeout)
    if p.returncode:
        raise Stop("sftp: " + p.stderr.strip()[-300:])


class Term:
    """A login at a real terminal of 24 x 80."""

    def __init__(self, user=None):
        user = user or args.user
        self.pid, self.fd = pty.fork()
        if not self.pid:
            try:
                os.environ["TERM"] = "xterm-256color"
                os.execvp("ssh", ["ssh", "-tt", *OPT, *(KEY if user == args.user else ()), f"{user}@{HOST}"])
            finally:
                os._exit(127)               # never this script a second time
        fcntl.ioctl(self.fd, termios.TIOCSWINSZ, struct.pack("HHHH", 24, 80, 0, 0))
        self.new = ""
        self.wait(PROMPT, 25)
        self.run("cd compare/w")

    def read(self, s):
        if not select.select([self.fd], [], [], s)[0]:
            return True
        try:
            b = os.read(self.fd, 65536)
        except OSError:
            return False
        text = b.decode("utf-8", "replace")
        for _ in range(text.count("\x1b[6n")):
            os.write(self.fd, b"\x1b[24;80R")
        self.new += text
        return bool(b)

    def plain(self):
        return re.sub(r"\x1b[78=>]", "", boardio.clean(self.new))

    def seen(self, pattern, s):
        """What came until the pattern did, and whether it did."""
        end = time.monotonic() + s
        while time.monotonic() < end:
            if re.search(pattern, self.plain(), re.M):
                got, self.new = self.plain(), ""
                return got, True
            if not self.read(0.05):
                break
        got, self.new = self.plain(), ""
        return got, False

    def wait(self, pattern, s=15, must=False):
        """What came until the pattern did; it is wrong if that doesn't come."""
        got, came = self.seen(pattern, s)
        if not came:
            say(False, f"at the terminal: waits for {pattern!r}", got, must)
        return got

    def rest(self, s=0.6):
        end = time.monotonic() + s
        while time.monotonic() < end and self.read(0.1):
            pass
        got, self.new = self.plain(), ""
        return got

    def type(self, text):
        os.write(self.fd, text.encode())

    def keys(self, text, pattern, s=15, must=False):
        self.rest(0.05)
        self.type(text)
        return self.wait(pattern, s, must)

    def run(self, line, s=30):
        self.rest(0.05)
        self.type(line + "\r")
        return self.wait(PROMPT, s)

    def close(self):
        try:
            self.type("\x03")
            self.rest(0.4)
            self.type("exit\r")
            self.rest(1)
        except OSError:
            pass
        try:
            os.kill(self.pid, 9)
        except ProcessLookupError:
            pass
        os.waitpid(self.pid, 0)
        os.close(self.fd)


class Beside:
    """A line in a connection of its own meanwhile; .r is what came of it."""

    def __init__(self, line, settle=2.5):
        self.line, self.settle, self.r = line, settle, None

    def __enter__(self):
        self.thread = threading.Thread(target=self.go, daemon=True)
        self.thread.start()
        time.sleep(self.settle)
        return self

    def go(self):
        try:
            self.r = w(self.line, 150)
        except Stop as e:
            self.r = Said(-1, "", str(e))

    def __exit__(self, kind, *_):
        self.thread.join(5 if kind else 160)


def rows():
    """`ps` as root: number -> (state, what). Anything but its table or its word that nothing runs raises Stop."""
    head, *lines = root("ps").splitlines() or [""]
    if head.startswith("nothing runs") and not lines:
        return {}
    state, what = head.find("STATE"), head.find("WHAT")
    found = {int(x.split()[0]): (x[state:].split()[0], x[what:]) for x in lines if re.match(r" *\d+  ", x) and len(x) > what}
    if state < 0 or what < 0 or not lines or len(found) != len(lines):
        raise Stop(f"ps: {[head, *lines]}")
    return found


def ids(name):
    return [n for n, (_, what) in rows().items() if what.endswith("/" + name)]


def nothing(s=12):
    """Nothing runs on core 1, or not within `s` seconds."""
    end = time.monotonic() + s
    while (left := rows()) and time.monotonic() < end:
        time.sleep(0.3)
    return not left


def memory():
    """SRAM's heap and PSRAM in use, in bytes, once it is quiet, without the PSRAM of the card's file system, whose cache fills up to its
    limit with use; and the first lines of `mem`."""
    time.sleep(1.5)
    out = root("mem")
    used = {k: int(n) for k, n in re.findall(r"^(heap|psram): +(\d+) in use", out, re.M)}
    m = re.search(r"^ +ext4 +\d+ +(\d+),", out, re.M)
    if m and "psram" in used:
        used["psram"] -= int(m[1])
    return used, [x.strip() for x in out.splitlines() if re.match("heap:|psram:", x)]


made = []           # what this run puts on the board outside its own directory, and that: (what, how it is removed, whether it is there)


def will_make(what, remove, is_there):
    """Said before it is made: the clean-up removes it, the last first, and looks whether it is gone."""
    made.append((what, remove, is_there))


FAULT = r"stopped: .*(at 0x|stack|memory)"
CUT = r"stopped"


# --- the steps ---------------------------------------------------------------------------------------------------------

def hello():
    """The small examples: each build's, the same words."""
    for v in BOTH:
        expect(f"{v} hello", w(f"../{v}/hello"), out=("hello\n",))
        expect(f"{v} args", w(f"../{v}/args one 'two  words' ''"), out=r"^one two  words")
        expect(f"{v} tables", w(f"../{v}/tables"), out=("good\n",))
        expect(f"{v} files", w(f"../{v}/files"), out=r"^good$")
        expect(f"{v} clock", w(f"../{v}/clock"), out=r"^good$")
        expect(f"{v} copy", w(f"../{v}/copy ../{v}/hello c1; sha256sum ../{v}/hello c1; rm c1"), out=r"([0-9a-f]{64})[^\n]*\n(.*\n)*.*\1")
    for v in have("doubles"):
        expect(f"{v} doubles", w(f"../{v}/doubles"), out=("good\n",))


def library():
    """The C library's own tests, against this PC's results."""
    said = {}
    for v in BOTH:
        r = w(f"../{v}/check arg", 60)
        expect(f"{v} check, {len(want('check.txt').splitlines())} lines", r, 1, (want("check.txt"),))
        r = w(f"../{v}/more")
        expect(f"{v} more", r, out=(want("more-UTC0.txt"), want("more-PST8PDT.txt")))
        said[v] = w(f"../{v}/maths", 60)
        say(said[v].code == 0 and len(said[v].out.splitlines()) > 40, f"{v} maths", said[v])
        for part in ("return", "exit", "reopen", "closed", "rest", "grow100000"):
            text, _, files = want(f"ends-{part}.txt").partition("\n== files\n")
            status, _, text = text.partition("\n")
            files = [x.split() for x in files.splitlines()]
            r = w(f"../{v}/ends {part} 2>&1")
            say(r.out.strip() == text.strip() and (r.code == 0) == (status == "status 0"), f"{v} ends {part}", (tuple(r), text))
            if files:
                names = " ".join(n for _, n in files)
                r = w(f"sha256sum {names}; rm {names}")
                say(re.findall(r"[0-9a-f]{64}", r.out) == [h for h, _ in files] and r.code == 0, f"{v} ends {part}: {names} as on the PC", tuple(r))
        w("rm -f a b c d gone pieces fine full")
    a, b = (said[v].out for v in BOTH)
    say(a == b, "maths: both the same", differs(a, (b,)))


def ends_alike(name, results):
    """Both builds ended the same way, but for addresses and for the program's name, which SOS cuts at 32 characters: with builds
    whose names aren't equally long, at another place."""
    names = "|".join(map(re.escape, BOTH))
    if len(results) == 2:
        a, b = (re.sub(rf"\S{{1,32}}(?= stopped: )|0x[0-9a-f]+|compare/({names})|\.\./({names})", "#", r.out + r.err).strip() for r in results)
        say(a == b and results[0].code == results[1].code, f"{name}: the same end for both", (a, b))


def hostile():
    """Each is stopped or refused, the next program finds nothing of it, and one beside it goes on."""
    for name, code, text in (("read_sram", 1, FAULT), ("run_data", 1, FAULT), ("write_code", 1, FAULT), ("write_flash", 1, FAULT),
                             ("deep_stack", 1, FAULT), ("bad_calls", 0, r"^held$"), ("bad_spans", 0, ""), ("forged_return", 0, r"^held$")):
        ends = []
        for v in have(name):
            r = w(f"../{v}/{name}", 60)
            ends.append(r)
            say(r.code == code and re.search(text, r.out + r.err, re.M), f"{v} {name}: {(r.err or r.out).strip()[-90:]}", tuple(r))
        ends_alike(name, ends)
        for v in BOTH:
            expect(f"after it {v} dirty", w(f"../{v}/dirty"), out=("clean\n",))
    for v, o in (BOTH, BOTH[::-1]):
        with Beside(f"../{v}/keeps 20") as b:
            for name in ("read_sram", "deep_stack", "write_code"):
                r = w(f"../{o}/{name}")
                say(r.code == 1 and re.search(FAULT, r.err), f"{o} {name} beside {v} keeps", tuple(r))
        expect(f"{v} keeps beside those", b.r, out=r"^kept$")


def shell():
    """Programs in the shell's lines."""
    for v in BOTH:
        p = f"../{v}"
        expect(f"{v} into a filter", w(f"{p}/args one two | grep two"), out=r"^one two")
        expect(f"{v} | sha256sum", w(f"{p}/hello | sha256sum"), out="5891b5b522d5df086d0ff0b110fbd9d21bb4fc7163af34d08286a2e846f6be03")
        expect(f"{v} reads a pipe", w(f"echo hi | {p}/ask"), out=("[hi\n]\nend\n",))
        expect(f"{v} > and cat", w(f"{p}/hello > o; {p}/hello >> o; cat o; rm o"), out=("hello\nhello\n",))
        expect(f"{v} 2> takes the fault's message", w(f"{p}/read_sram 2> e; echo =$?; cat e; rm e"), out=r"^=1\n(.*\n)*.*stopped: ")
        expect(f"{v} 2>&1", w(f"{p}/read_sram 2>&1"), 1, r"stopped: ")
        expect(f"{v} 2>/dev/null", w(f"{p}/read_sram 2>/dev/null"), 1, ("",))
        expect(f"{v} && and ||", w(f"{p}/hello && {p}/read_sram 2>/dev/null || echo $?"), out=("hello\n1\n",))
        w(f"echo {p}/hello > s.sh")
        w(f"echo {p}/args in a script >> s.sh; chmod +x s.sh")
        expect(f"{v} in a script", w("sh s.sh; rm s.sh"), out=("hello\nin a script\n",))


def asks():
    """In the background: a program's output, and `true && ask &`, whose question waits for fg."""
    t = Term()
    try:
        for v in BOTH:
            t.run(f"../{v}/hello > o &")
            time.sleep(1.5)
            nothing()
            r = w("cat o; rm o")
            say(tuple(r) == (0, "hello\n", ""), f"{v} in the background", (tuple(r), t.rest()))
            t.rest(0.2)
            t.type(f"true && ../{v}/ask && echo after-it &\r")
            t.wait("asks a question", 12)
            say(True, f"{v} ask in `a && b &`: it says that it asks")
            say([s for s, x in rows().values() if x.endswith("/ask")] == ["asks"], f"{v} ask in ps", rows())
            t.keys("fg\r", r"name\? $")
            t.keys("bob\r", r"\[bob\n\]\n(.*\n)*name\? $")
            got = t.keys("\x04", PROMPT)
            say(re.search(r"^after-it$", got, re.M), f"{v} ask by fg: the answer, Ctrl-D, and the rest of the line", got)
            t.type(f"true && ../{v}/ask &\r")
            t.wait("asks a question", 12)
            t.run("kill %1")
            say(nothing(), f"{v} ask: kill %1 ends it", rows())
    finally:
        t.close()


def stops():
    """Ctrl-C and kill, of what computes, sleeps, prints without an end and holds files open."""
    t = Term()
    try:
        for v in BOTH:
            for name in ("loop", "sleeps", "flood", "leaves_open"):
                t.rest(0.2)
                t.type(f"../{v}/{name}{' > flooded' if name == 'flood' else ''}\r")
                time.sleep(2)
                at = time.monotonic()
                t.type("\x03")
                got = t.wait(PROMPT, 10)
                say(time.monotonic() - at < 4, f"{v} {name}: Ctrl-C, {time.monotonic() - at:.1f} s", got)
                say(re.search(r"^1$", t.run("echo $?"), re.M), f"{v} {name}: $? is 1")
                with Beside(f"../{v}/{name}{' > flooded' if name == 'flood' else ''}") as b:
                    found = ids(name)
                    say(len(found) == 1, f"{v} {name} in ps", rows())
                    at = time.monotonic()
                    root(f"kill {found[0] if found else 0}")
                say(b.r.code == 1 and re.search(CUT, b.r.err) and time.monotonic() - at < 8, f"{v} {name}: kill", tuple(b.r))
                if name == "flood":
                    w("rm flooded")
            got = w("rm leaves.*")
            say(got.code == 0, f"{v} leaves_open: its files can be removed", tuple(got))
            expect(f"{v} hello after those", w(f"../{v}/hello"), out=("hello\n",))
    finally:
        t.close()


def four():
    """Two of each at once, a fifth is refused, and one that ends makes room."""
    t, b = Term(), Beside(f"native -m 256K ../{BOTH[1]}/keeps 26", 0.5)
    try:
        with b:
            for i, v in enumerate((*BOTH, BOTH[0])):       # a session has three jobs in the background
                t.run(f"native -m 256K ../{v}/keeps {24 - i} > k{i} &")
            running = rows()
            say(len(running) == 4, "four run, two of each build", running)
            r = w(f"native -m 256K ../{BOTH[0]}/hello")
            say(r.code == 1 and "no place for another program" in r.err, "a fifth is refused", tuple(r))
        expect("the one in a connection of its own kept", b.r, out=("kept\n",))
        nothing(40)
        expect("and the three in the background", w("cat k0 k1 k2; rm k0 k1 k2"), out=("kept\n" * 3,))
        expect("and there is room again", w(f"native -m 256K ../{BOTH[0]}/hello"), out=("hello\n",))
        say(nothing(), "all are gone", rows())
    finally:
        t.close()


def mail_folder(box):
    """The user's mail directory and its two of settings; those that weren't there go again at the end, if they are empty."""
    for d in (box, f"{box}/_accounts", f"{box}/_state"):
        if not there(d):
            will_make(d, lambda d=d: ex(f"rm {d}"), lambda d=d: there(d))       # plain rm refuses a directory with anything in it
    sftp([f"-mkdir {box}", f"-mkdir {box}/_accounts"])


def account(box, name):
    """An account of this run in the user's mail directory: nobody's before, and removed at the end."""
    at = [f"{box}/{name}", f"{box}/_state/{name}", f"{box}/_accounts/{name}"]
    say(not any(map(there, at)), f"no {name} in the user's mail yet", must=True)
    mail_folder(box)
    will_make(f"the mail account {name}", lambda: ex(f"rm -r {at[0]}; rm -r {at[1]}; rm {at[2]}", timeout=200), lambda: any(map(there, at)))


def mail_dir():
    m = re.search(r"\b(?:uid[ =:]*)?(\d{3,})\b", ex("id").out)
    if not m:
        raise Stop("no user number from `id`")
    return f"/var/mail/{m[1]}"


def mail():
    """The viewer over every kind of message, then the reader over a folder of made-up mail."""
    for v in BOTH:
        for n in want("list").split():
            r = w(f"../{v}/mail-view ../want/{n}")
            say(r.code == 0 and r.out == want(n + ".txt"), f"{v} mail-view {n}", differs(r.out, (want(n + ".txt"),)) if r.out else tuple(r))
        r = ex(f"cd compare/want; ../{v}/mail-check list 40", timeout=240)
        say(r.code == 0 and r.out == want("mail-check.txt"), f"{v} mail-check", differs(r.out, (want("mail-check.txt"),)))
    box = mail_dir()
    account(box, "cmp-mail")
    kit = f"{KIT}/mail"                         # account, folder and state, as `mail sync` made them
    below = sorted(os.path.relpath(os.path.join(at, d), kit) for at, dirs, _ in os.walk(kit) for d in dirs)
    files = sorted(os.path.relpath(os.path.join(at, n), kit) for at, _, names in os.walk(kit) for n in names)
    sftp([*(f"{'-' if d in ('_accounts', '_state') else ''}mkdir {box}/{d}" for d in below), *(f"put {kit}/{n} {box}/{n}" for n in files)])
    t = Term()
    try:
        for v in BOTH:
            got = t.keys(f"../{v}/mail read cmp-mail\r", r"1/20", 25) + t.rest(0.5)
            say("number 20" in got, f"{v} mail lists the folder", got)
            got = t.keys("\r", r"This is message 20\.")
            t.keys("J", r"This is message 19\.")
            t.rest(0.3)
            t.type("q")
            t.rest(0.6)
            t.type("q")
            t.wait(PROMPT)
            say(True, f"{v} mail opens a message, goes to the next, and quits")
            r = ex(f"ls {box}/cmp-mail/cur")
            say(sorted(re.findall(r"^(\d+)\.\d+\.sos:2,S$", r.out, re.M)) == ["19", "20"], f"{v} mail: the two are marked as read", tuple(r))
            for name in re.findall(r"^(\d+\.\d+\.sos:2,)S$", r.out, re.M):       # unread again for the next one
                ex(f"cd {box}/cmp-mail/cur; mv '{name}S' '{name}'")
    finally:
        t.close()


def test_account():
    path = args.login
    if boardio.private_file_check(path):
        raise Stop(boardio.private_file_check(path))
    got = {}
    with open(path) as f:
        for line in f:
            k, eq, v = line.strip().partition("=")
            if eq:
                got[k] = v.strip().strip("\"'")
    word = got["MAIL_TEST_APP_PASSWORD"]
    hidden.extend([word, word.replace(" ", ""), *(word[i:i + 4] for i in range(len(word) - 3)), got["MAIL_TEST_USER"]])
    return got["MAIL_TEST_HOST"], got["MAIL_TEST_USER"], word


def secret_there():
    r = ex("secret list")
    if r.code or not r.out.strip():
        raise Stop(f"secret list: {tuple(r)}")
    return "cmp-login" in r.out


def login():
    """`mail check` and a sync of one folder, with the test account."""
    host, user, word = test_account()
    box = mail_dir()
    say(not secret_there(), "no secret cmp-login yet", must=True)
    account(box, "cmp-login")
    here = os.path.join(KIT, "made")
    os.makedirs(here, exist_ok=True)
    fd = os.open(f"{here}/login", os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    try:
        os.write(fd, f"imap = {host}\nuser = {user}\nsecret = cmp-login\n".encode())
        os.close(fd)
        sftp([f"put {here}/login {box}/_accounts/cmp-login"])
    finally:
        os.remove(f"{here}/login")
    t = Term()
    try:
        will_make("the secret cmp-login", lambda: ex("secret remove cmp-login"), secret_there)
        t.keys(f"secret add cmp-login {host}:993\r", r"^Secret 'cmp-login': $", must=True)       # else it would be typed at the shell
        t.type(word + "\r")                         # at the hidden question, as a person would
        said = t.wait(PROMPT)
        for v in BOTH:
            r = w(f"../{v}/mail check cmp-login", 60)
            said += r.out + r.err
            if not say(r.code == 0, f"{v} mail check: the login is taken", tuple(r)):
                break                               # a refused login isn't tried again: the password may be revoked
            if args.login_folder:
                r = w(f"../{v}/mail sync cmp-login {args.login_folder}", 150)
                said += r.out + r.err
                say(r.code == 0, f"{v} mail sync, that folder", tuple(r))
        said += root("dmesg | tail -n 40")
        say(not any(x in said for x in hidden[:-1]), "the password was never shown")
    finally:
        t.close()


def screens():
    """Tetris and the test screen: keys, the end by q, a fault, Ctrl-C, Ctrl-\\ and kill; the shell's line is back each time."""
    if ".tetris" not in home():                 # the best score so far: this run's, then
        will_make("~/.tetris", lambda: ex("rm -f .tetris"), lambda: ".tetris" in home())
    t = Term()

    def back(what):
        say(re.search(r"^the-shell-is-back$", t.run("echo the-shell-is-back"), re.M), what + ": the shell is back")
    try:
        for v in BOTH:
            r = w(f"../{v}/tetris-check", 90)
            say(r.code == 0 and r.out == want("tetris-check.txt"), f"{v} Tetris' rules", differs(r.out, (want("tetris-check.txt"),)))
            t.keys(f"../{v}/tetris -s 7\r", r"(?i)score")
            for k in ("\x1b[D", "\x1b[D", "\x1b[A", " ", "\x1b[C", "z", " "):
                t.type(k)
                t.rest(0.3)
            t.keys("p", "paused")
            t.type("p")
            say(True, f"{v} Tetris takes keys")
            got = t.keys("q", PROMPT)
            say(re.search(r"^score \d+, \d+ lines?, level \d+", got, re.M), f"{v} Tetris: q, and the score", got)
            back(f"{v} Tetris")
            t.keys(f"../{v}/in_screen keys ann\r", r"ann got -, 0")
            for i, k in enumerate("abcde", 1):
                t.keys(k, rf"ann got {k}, {i}")
            t.keys("q", r"ann is done(.*\n)*.*" + PROMPT)
            back(f"{v} in_screen, five keys and q")
            t.keys(f"../{v}/in_screen fault\r", FAULT + r"(.*\n)*.*" + PROMPT)
            back(f"{v} in_screen, a fault")
            t.keys(f"../{v}/in_screen keys bob\r", r"bob got -, 0")
            t.keys("\x03", r"bob got [^,]*, 1")       # a key; Ctrl-\\ isn't
            t.keys("\x1c", PROMPT)
            back(f"{v} in_screen, Ctrl-\\")
            for key, name, least, most in (("\x03", "Ctrl-C", 5, 8), ("\x1c", "Ctrl-\\", 0, 3)):    # and 1 s for its stop
                t.rest(0.2)
                t.type(f"../{v}/in_screen loop\r")
                time.sleep(2)
                at = time.monotonic()
                t.keys(key, PROMPT)
                took = time.monotonic() - at
                say(least <= took < most, f"{v} in_screen, a loop without a call: {name}, {took:.1f} s")
            t.rest(0.2)
            t.type(f"../{v}/in_screen loop\r")
            time.sleep(2)
            root("kill " + " ".join(map(str, ids("in_screen"))))
            t.wait(PROMPT)
            back(f"{v} in_screen, kill")
    finally:
        t.close()


def irc():
    """Settings, the screen while it connects to nobody, keys, a refused connection."""
    say("irc.conf" not in home(), "the user has no irc settings", must=True)
    will_make("~/irc.conf", lambda: ex("rm -f irc.conf"), lambda: "irc.conf" in home())
    t = Term()
    try:
        for v in BOTH:
            t.keys(f"../{v}/irc setup\r", r"Server.*: $")
            t.keys("192.0.2.1\r", r"TLS.*: $")
            t.keys("no\r", r"Nickname.*: $")            # with TLS a server needs a name
            got = t.keys("cmptest\r", PROMPT)
            say("Saved." in got, f"{v} irc setup", got)
            expect(f"{v} irc show", w(f"../{v}/irc show"), out="192.0.2.1")
            t.keys(f"../{v}/irc\r", "connecting")
            t.keys("\x0f", "Enter: go there")
            t.keys("q", "connecting|cmptest on")
            t.keys("\x03", PROMPT)
            say(True, f"{v} irc: the screen, the list, Ctrl-C")
            got = t.keys(f"../{v}/irc -p -n cmptest 127.0.0.1:1\r", PROMPT, 60)
            say("irc: 127.0.0.1:1: " in got, f"{v} irc: a refused connection", got)
            expect(f"{v} irc forget", w(f"../{v}/irc forget"), out=r"Removed\.")
    finally:
        t.close()


def chat():
    """One connection for each build's irc, over TLS: a channel of its own, a few lines, /quit."""
    t = Term()
    try:
        for v in BOTH:
            nick, room = "g" + secrets.token_hex(4), "##" + secrets.token_hex(6)
            t.keys(f"../{v}/irc -n {nick} {args.chat}\r", "connecting", 15)
            got, _ = t.seen(r"logged in:|^irc: [^\n]*", 45)            # the line at the bottom has the nick while it connects, too
            if "logged in:" not in got:         # not tried again: these are the rules
                print(f"       {v} irc: the server didn't take the connection; NOT TESTED: {got[-200:]!r}")
                untested.append(f"chat with {v}'s irc")
                t.type("\x03")
                t.rest(1)
                return
            say(True, f"{v} irc is logged in, over TLS")
            t.rest(4)
            t.keys(f"/join {room}\r", rf"{room}.*{nick}|{nick}.*{room}", 20)
            for i in range(1, 4):
                t.keys(f"line {i} of three\r", rf"{nick}> line {i} of three")
                t.rest(1.5)
            say(True, f"{v} irc: its own channel, three lines")
            t.keys("/quit\r", PROMPT, 15)
            say(True, f"{v} irc: /quit")
            time.sleep(5)
    finally:
        t.close()


SOURCES = {
    "h.c": '#include <stdio.h>\nint main(int argc, char **argv) {\n    printf("made here, %d, %.3f\\n", argc, 1.5 * argc);\n    return argc > 2;\n}\n',
    "one.c": '#include <stdio.h>\n#include "two.h"\nint main(void) {\n    printf("%s %d\\n", two_name, two(20));\n    return 0;\n}\n',
    "two.h": "extern const char *const two_name;\nint two(int n);\n",
    "two.c": '#include "two.h"\nconst char *const two_name = "two";\nint two(int n) { return 2 * n + 2; }\n',
    "bad.c": "int main(void) {\n    int n = 1;\n    return n +;\n}\n",
    "none.c": "int missing(int);\nint main(void) { return missing(1); }\n",
    "Makefile": "# two files\nOBJS = one.o two.o\nboth: $(OBJS)\n\t$(CC) $(OBJS) -o $@ # link (both)\n%.o: %.c two.h\n\t$(CC) -c $< -o $@\n"
                "codes:\n\t@false || echo code $$? # the last (one)\n\t@echo a#b '# c';# gone\n.PHONY: codes clean\nclean:\n\trm $(OBJS) both\n",
}


def sources():
    here = os.path.join(KIT, "made")
    os.makedirs(here, exist_ok=True)
    for name, text in SOURCES.items():
        with open(f"{here}/{name}", "w") as f:
            f.write(text)
    sftp([f"put {here}/{n} compare/w/{n}" for n in SOURCES])


def compilers():
    """The compilers on the board, by their command lines."""
    return [*args.cc_run, *([] if args.no_cc else ["cc"])]


def cc():
    """Each compiler on the board: one file, two, an error, a missing function."""
    for c in compilers():
        print(f"       {c}:")
        compiles(c)


def compiles(c):
    sources()
    at = time.monotonic()
    expect("cc h.c", w(f"{c} h.c -o h", 120), out=None, err=None)
    print(f"       {time.monotonic() - at:.1f} s, the connection included")
    expect("what it made", w("./h; ./h a b"), 1, ("made here, 1, 1.500\nmade here, 3, 4.500\n",))
    expect("cc of two files", w(f"{c} one.c two.c -o both1 && ./both1", 120), out=r"^two 42$", err=None)
    expect("cc -c, then the link", w(f"{c} -c two.c -o t.o && {c} one.c t.o -o both2 && ./both2", 180), out=r"^two 42$", err=None)
    r = w(f"{c} bad.c -o bad", 60)
    say(r.code == 1 and re.search(r"bad\.c:3: error", r.err), "an error names its line", tuple(r))
    r = w(f"{c} none.c -o none", 60)
    say(r.code == 1 and "missing" in r.err, "a function that isn't there", tuple(r))
    r = w("ls bad none")
    say(r.code > 0 and len(re.findall("(?i)no such", r.out + r.err)) == 2, "and no program is left of either", tuple(r))
    w("rm h both1 both2 t.o")


def make():
    """make with each compiler: all of it, nothing, one file changed; $$? and comments; clean."""
    for c in compilers():
        print(f"       {c}:")
        makes(f"make 'CC={c}'")


def makes(c):
    sources()
    r = w(c, 180)
    say(r.code == 0 and r.out.count(" -c ") == 2 and "link" not in r.out, "make: two objects and the link", tuple(r))
    expect("its program", w("./both"), out=("two 42\n",))
    r = w(c)
    say(r.code == 0 and " -c " not in r.out, "make again: nothing to do", tuple(r))
    time.sleep(2)
    w("echo '// changed' >> two.c")
    r = w(c, 120)
    say(r.code == 0 and r.out.count(" -c ") == 1 and "two.c" in r.out, "make after a change: that file and the link", tuple(r))
    expect("$$? and comments", w("make codes"), out=("code 1\na#b # c\n",))
    r = w("make clean; ls both")
    say(r.code > 0 and re.search("(?i)no such", r.out + r.err), "make clean", tuple(r))


def times():
    """How long each compiler takes: to start, for hello, and for a file of a few hundred lines. No limits, only figures: `time`'s,
    in turns, after one of each that doesn't count. `-v` may fail for want of a file: it has started all the same."""
    sources()
    sftp([f"put {ROOT}/apps/tetris/{n} compare/w/{n}" for n in ("rules.c", "rules.h")])
    ways = compilers()
    for what, line in (("start (-v)", "-v"), ("hello, to a program", "h.c -o h"), ("Tetris' rules.c, to an object", "-c rules.c -o r.o")):
        took = {c: [] for c in ways}
        for i in range(6):
            for c in ways[i % len(ways):] + ways[:i % len(ways)]:
                r = w(f"time {c} {line}", 120)
                m = re.search(r"^time: +([\d.]+) s", r.out + r.err, re.M)
                core1 = re.search(r"core 1 (?:under )?([\d.]+) s", r.out + r.err)
                if say(m and (r.code == 0 or line == "-v"), f"{c} {line}", tuple(r)) and i:
                    took[c].append((float(m[1]), float(core1[1]) if core1 else 0))
        for c, t in took.items():
            if t:
                wall, on = (sorted(x)[len(t) // 2] for x in zip(*t))
                print(f"       TIME {what}, {c}: {wall:.2f} s in the middle, {on:.2f} s of it on core 1; all: " + " ".join(f"{x:.2f}" for x, _ in t))


# --- before and after ----------------------------------------------------------------------------------------------------

INSTALLED = "/var/bin/cc /var/bin/mail /var/bin/irc /var/bin/tetris"


def installed():
    return sorted(re.findall(r"^([0-9a-f]{64}) +(\S+)", ex(f"sha256sum {INSTALLED}", timeout=60).out, re.M))


def seconds_up():
    m = re.search(r"up (\d+)d (\d+):(\d+):(\d+)", root("uptime"))
    if not m:
        raise Stop("uptime: no time in its answer")
    return sum(int(x) * y for x, y in zip(m.groups(), (86400, 3600, 60, 1)))


def resets():
    m = re.search(r"was reset (\d+) times", root("core1 resets"))
    return int(m[1]) if m else None             # an image without the test commands


for part in ("want", "mail", *BOTH):
    if not os.path.isdir(f"{KIT}/{part}"):
        sys.exit(f"the kit has no {part}/: compare-kit.sh makes it")
for v in BOTH:
    with open(f"{KIT}/{v}/MISSING") as f:
        gone = f.read().strip()
    if gone and not args.partial:
        sys.exit(f"{v}: not all programs were built (--partial leaves them out):\n{gone}")
    if gone:
        print(f"LEFT OUT of {v}: " + ", ".join(x.split(":")[0] for x in gone.splitlines()))
    with open(f"{KIT}/{v}/hello", "rb") as f:
        print(f"{v}: " + ("ELF" if f.read(4) == b"\x7fELF" else "YAFF") + " files")

ran, end = [], ""
try:
    version = root("version").splitlines() or [""]
    print(version[0])
    if args.image and args.image[:12] not in version[0]:
        sys.exit(f"the board doesn't run {args.image}")
    if rows():
        sys.exit(f"something runs on core 1: {rows()}")
    if "compare" in home():
        sys.exit("~/compare is there already: from a run that was stopped? Look, and remove it first")
    start = {"up": seconds_up(), "clock": time.monotonic(), "resets": resets(), "installed": installed(), "mem": memory()}
except Stop as e:
    sys.exit(f"nothing was done: {e}")
print("before:", " | ".join(start["mem"][1]))


def no_restart():
    return seconds_up() - start["up"] >= time.monotonic() - start["clock"] - 6


def copy():
    will_make("~/compare", lambda: ex("rm -r compare", timeout=200), lambda: "compare" in home())
    files = {v: sorted(set(os.listdir(f"{KIT}/{v}")) - {"MISSING", "SHA256SUMS"}) for v in BOTH}
    sftp(["mkdir compare", "mkdir compare/w", "mkdir compare/want", "mkdir compare/want/mime", *(f"mkdir compare/{v}" for v in BOTH),
          *(x for v in BOTH for n in files[v] for x in (f"put {KIT}/{v}/{n} compare/{v}/{n}", f"chmod 755 compare/{v}/{n}")),
          f"put {KIT}/want/list compare/want/list", *(f"put {KIT}/want/{n} compare/want/{n}" for n in want("list").split())])
    if args.cc:
        sftp([f"put -r {os.path.abspath(args.cc)} compare/cc", "chmod 755 compare/cc/cc"])
    for v in BOTH:
        with open(f"{KIT}/{v}/SHA256SUMS") as f:
            sums = dict(x.split()[::-1] for x in f)
        got = {}
        for i in range(0, len(files[v]), 8):
            some = ex(f"cd compare/{v}; sha256sum " + " ".join(files[v][i:i + 8])).out
            got.update((n.split("/")[-1], h) for h, n in re.findall(r"^([0-9a-f]{64}) +(\S+)", some, re.M))
        say(got == sums, f"{len(sums)} programs of {v} are there, bit for bit", {n for n in sums if got.get(n) != sums[n]})


def run():
    global bad
    copy()
    for i, step in enumerate(STEPS):
        if time.monotonic() - began > args.limit:
            print(f"NOT RUN for want of time: {' '.join(STEPS[i:])}")
            bad += 1
            break
        at = time.monotonic()
        print(f"== {step}", flush=True)
        try:
            globals()[step]()
            ran.append(step)
        except Stop as e:
            if not args.next:
                raise
            print(f"       {step} ENDED at: {masked(str(e))}", flush=True)
            ended.append(step)
            for n in rows():
                root(f"kill {n}")
            nothing()
            ex("rm -r compare/w; mkdir compare/w")
        say(no_restart(), f"{step}: {time.monotonic() - at:.0f} s, no restart")


class Deaf:
    """The output once its reader may be gone (a closed terminal): that is no reason to leave things on the board."""

    def __init__(self, to):
        self.to = to

    def write(self, text):
        try:
            return self.to.write(text)
        except OSError:
            return len(text)

    def flush(self):
        try:
            self.to.flush()
        except OSError:
            pass


def stopped(number, _):
    for x in SIGNALS:
        signal.signal(x, signal.SIG_IGN)
    raise Ended(signal.Signals(number).name)


def deaf():
    for x in SIGNALS:
        signal.signal(x, signal.SIG_IGN)            # for ssh in the clean-up, too
    if not isinstance(sys.stdout, Deaf):
        sys.stdout = Deaf(sys.stdout)


def tidy(what, do):
    """One thing of the clean-up. Whatever comes of it, the next one has its turn."""
    try:
        return do()
    except Exception as e:
        say(False, f"clean-up: {what}", masked(str(e) or repr(e)))
    return None


def answers(s=60):
    """The board may be busy with what was stopped, or gone."""
    end = time.monotonic() + s
    while True:
        try:
            return bool(root("version"))
        except Stop:
            if time.monotonic() > end:
                return False


def clean_up():
    args.go_on = True
    unused.clear()                                  # --known is for the steps
    print("== clean-up", flush=True)
    if not answers():
        say(False, "the board doesn't answer. LEFT ON IT, perhaps: " + ", ".join(what for what, *_ in reversed(made)))
        return
    tidy("what still runs", lambda: [root(f"kill {n}") for n in rows()])
    for what, remove, _ in reversed(made):          # the last first: a directory after what was put into it
        tidy(what, remove)
    for what, _, is_there in reversed(made):
        tidy(what, lambda what=what, is_there=is_there: say(not is_there(), f"{what} is gone"))
    tidy("nothing runs", lambda: say(nothing(), "nothing is left on core 1", rows()))
    tidy("installed programs", lambda: say(installed() == start["installed"], f"the {len(start['installed'])} installed programs are as before"))
    if start["resets"] is None:
        print("       NOT MEASURED: how often core 1 was reset (an image without the test commands)")
    else:
        tidy("core 1", lambda: say(resets() == start["resets"], f"core 1 was reset as often as before ({start['resets']})"))
    tidy("uptime", lambda: say(no_restart(), "the board didn't restart"))
    if not STANDIN:
        time.sleep(32)                              # core 1 keeps its stack for 30 s after a program
    tidy("memory", same_memory)


def same_memory():
    mem = memory()
    print("before:", " | ".join(start["mem"][1]))
    print("after: ", " | ".join(mem[1]))
    more = {k: n - start["mem"][0].get(k, 0) for k, n in mem[0].items()}
    say(len(more) == 2 and max(more.values()) < 4096, f"memory in use, against before: {more}", mem)


SIGNALS = (signal.SIGINT, signal.SIGTERM, signal.SIGHUP)
try:
    for x in SIGNALS:
        signal.signal(x, stopped)
    try:
        run()
    except Stop as e:
        end = f"STOPPED at: {masked(str(e))}"
    except Exception as e:              # a fault of this script: cleaned up all the same
        end = f"STOPPED by {type(e).__name__}: {masked(str(e))[-300:]}"
    deaf()
except Ended as e:
    end = f"STOPPED by {e}"
    deaf()
clean_up()
for x in ended:
    print(f"ENDED EARLY: {x}")
for x in untested:
    print(f"NOT TESTED: {x}")
print(end or "to its end", f"| steps: {' '.join(ran)} | {count} checks, {bad} bad, {len(known)} known, {time.monotonic() - began:.0f} s", flush=True)
sys.exit(1 if bad or end or ended else 3 if known or untested else 0)
