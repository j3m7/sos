# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Talking to a board's shell from a script: the USB console (a serial port, password login) and
# SSH (`ssh -T`: SOS has no exec channel, so lines go to the shell as if typed). Used by
# tools/board/smoke.py. Python standard library only.

import os
import re
import select
import subprocess
import termios
import time

# The command prompt: "<user>@<hostname>" and "# " in a root shell, "> " in any other
# (docs/design/users.md, decision 12). The console is root, and so is an `ssh root@<host>` login.
# Images from before the user and hostname were in it have "sos# " and "sos> ". Its length varies:
# match it with PROMPT_RE and take it off with split_prompt(), never with a literal.
PROMPT_RE = r"(?:[a-z][a-z0-9_-]{0,15}@[A-Za-z0-9-]{1,32}|sos)[>#] "


def split_prompt(text, known=None):
    """(the text before the prompt at its end, the prompt), or (text, None) without one.
    known: the session's prompt, if it was seen before: it tells the prompt from output that
    ends right before it on the same line."""
    if known and text.endswith(known):
        return text[:-len(known)], known
    m = re.search(PROMPT_RE + r"\Z", text)
    return (text[:m.start()], m.group(0)) if m else (text, None)


def ends_with_prompt(text):
    """True if `text` ends with a prompt."""
    return split_prompt(text)[1] is not None


def is_root_prompt(prompt):
    """True for a root shell's prompt (a channel's last_prompt; None is no root's)."""
    return bool(prompt) and prompt.endswith("# ")


_ANSI = re.compile(r"\x1b\[[0-9;?]*[ -/]*[@-~]|\x1b[()][A-Za-z0-9]|\x1b[=>78]|\x07")


_HERE = os.path.dirname(os.path.abspath(__file__))


def boards():
    """This machine's boards.conf (tools/board/boards.sh reads it; docs/development.md, "Boards
    and board slots"): a list of dicts with serial, name, shared, development, min_image,
    host (its SSH address, "" when not given) and board (its PICO_BOARD, pico2_w by default). Empty with no file. Raises RuntimeError on a
    mistake in the file."""
    p = subprocess.run([os.path.join(_HERE, "boards.sh"), "list"], capture_output=True,
                       text=True)
    if p.returncode != 0:
        raise RuntimeError(p.stderr.strip() or "boards.sh list failed")
    out = []
    for line in p.stdout.splitlines():
        serial, name, shared, dev, min_image, host, board = line.split("\t")
        out.append({"serial": serial, "name": name, "shared": shared == "yes",
                    "development": dev == "yes", "min_image": min_image, "host": host,
                    "board": board})
    return out


def pick_board(name=None):
    """The board a script works on: the one boards.conf calls `name` (by name or serial), or,
    with no name, the one board it lists as shared, else the only board it lists. Returns
    (board dict or None, why not or None): (None, None) with no boards.conf and no name."""
    try:
        listed = boards()
    except RuntimeError as e:
        return None, str(e)
    if name:
        for b in listed:
            if name in (b["name"], b["serial"]) or name.upper() == b["serial"]:
                return b, None
        if not listed:
            return {"serial": None, "name": name, "shared": False, "development": False,
                    "min_image": "", "host": ""}, None
        return None, f"no board {name!r} in boards.conf"
    shared = [b for b in listed if b["shared"]]
    if len(shared) == 1:
        return shared[0], None
    if len(listed) == 1:
        return listed[0], None
    if not listed:
        return None, None
    return None, "boards.conf lists several boards: name one with --board"


DEFAULT_HOST = "sos"


def board_host(board, host=None, guess=True):
    """The SSH address a script uses for `board`: its `host` in boards.conf, or `host` (--host)
    when the file gives none. Returns (address, None) or (None, why not):
    - --host differing from the board's own host is refused, not followed: the slot check is
      made for the board named, so the commands must go to that board too;
    - with no host either way, DEFAULT_HOST ("sos") when `guess` (pick_target(): boards.conf lists
      at most one board, or this is its one shared board); otherwise refused, since guessing
      could send one board's run to another."""
    own = (board or {}).get("host") or ""
    name = (board or {}).get("name") or "the board"
    if host and own and host != own:
        return None, (f"--host {host}, but boards.conf gives {name} host = {own}: drop --host, "
                      f"or name the board that is {host} with --board")
    if host or own:
        return host or own, None
    if not guess:
        return None, (f"no SSH address for {name}: add `host = <address>` to its section in "
                      "boards.conf, or pass --host")
    return DEFAULT_HOST, None


def pick_target(name=None, host=None):
    """pick_board() and board_host() together, for a script's --board and --host: returns
    (board dict, address, None) or (None, None, why not). With no boards.conf the board is a
    stand-in named "the board" and the address --host, else DEFAULT_HOST. A board without `host`
    gets DEFAULT_HOST only when the file lists one board or it is the file's one shared board
    (the board scripts' default before `host` existed); any other needs its `host` or --host."""
    board, why = pick_board(name)
    if why:
        return None, None, why
    try:
        listed = boards()
    except RuntimeError as e:
        return None, None, str(e)
    shared = [b for b in listed if b["shared"]]
    guess = len(listed) <= 1 or (board is not None and len(shared) == 1 and
                                 shared[0]["serial"] == board["serial"])
    board = board or {"serial": None, "name": "the board", "shared": False,
                      "development": False, "min_image": "", "host": ""}
    address, why = board_host(board, host, guess)
    if why:
        return None, None, why
    return board, address, None


def console_port(board):
    """The USB console of a board, by its serial; None when the serial isn't known."""
    if not board or not board.get("serial"):
        return None
    return f"/dev/serial/by-id/usb-Raspberry_Pi_Pico_{board['serial']}-if00"


def slot_holder_answer(who, board, lock=None, timeout=None):
    """slot_holder_check() with the kind of answer: (None, True) if `who` holds `board`'s slot;
    (why, True) for a definite answer that it doesn't (held by someone else, or free); (why,
    False) for no answer at all (lock.sh timed out, couldn't run, or failed without naming a
    holder), which a long run may ask again."""
    lock = lock or os.path.join(_HERE, "lock.sh")
    try:
        st = subprocess.run([lock, "holder", "--board", board], capture_output=True, text=True,
                            timeout=timeout)
    except subprocess.TimeoutExpired:
        return f"lock.sh holder --board {board} gave no answer in {timeout} s", False
    except OSError as e:
        return f"lock.sh holder --board {board} didn't run: {e}", False
    if st.returncode == 3:
        return f"{board} is free: take the slot first: tools/board/lock.sh take --who {who!r} " \
               "--expect <time> --note <test>", True
    holder = st.stdout.strip()
    if st.returncode != 0 and not holder:
        return f"lock.sh holder --board {board} failed (status {st.returncode}): " \
               f"{st.stderr.strip()[:200]!r}", False
    if st.returncode != 0 or holder != who:
        return f"{board} is held by {holder!r}, not {who!r}: wait for the slot, or pass " \
               "--who as you hold it", True
    return None, True


def slot_holder_check(who, board, lock=None, timeout=None):
    """Whether `who` holds `board`'s slot: None if so, else why not (a line to print).

    Asks `lock.sh holder`, which prints the holder's name alone, and compares it exactly, as
    tools/board/boards.sh does for flash.sh: `--who Alice` doesn't pass while "Alice Smith" holds
    the slot (#550). `lock`: lock.sh's path (default: beside this file); `timeout`: seconds
    to wait for lock.sh (a run that goes on for hours asks again and again; None: no limit).
    slot_holder_answer() says whether a "no" was a definite one."""
    return slot_holder_answer(who, board, lock, timeout)[0]


def private_file_check(path):
    """None if `path` is the user's own and not readable by anyone else (mode 600 or narrower);
    else why not. Checked before the file is opened, as ssh does for a key (#550)."""
    st = os.stat(path)
    if st.st_uid != os.getuid():
        return f"{path} isn't yours (owner uid {st.st_uid})"
    if st.st_mode & 0o077:
        return f"{path} is readable by others (mode {st.st_mode & 0o777:o}): chmod 600 {path}"
    return None


def clean(text):
    """Terminal output as plain text: no escape sequences, no carriage returns."""
    return _ANSI.sub("", text).replace("\r", "")


# A background health check's first run after a boot (src/core/health_board.c health_checks[]):
# each comes at its own time after boot, the last at 120 s (net-pools), and one due while
# another runs waits for it. Until then its `health` row reads "never (not run yet)" (#1066).
# The limit is that last first run plus a margin; tools/test/board-scripts-test.sh holds it to
# the table.
HEALTH_FIRST_RUN_S = 180
HEALTH_POLL_S = 5


def health_row(ssh, check, limit=HEALTH_FIRST_RUN_S, poll=HEALTH_POLL_S, clock=time.monotonic,
               sleep=time.sleep):
    """`check`'s row of the `health` table once the check has run: while the row says it hasn't
    (just after a boot), `health` is read again every `poll` seconds for up to `limit`. Reads
    only: `health run` would change what the board does on its own. Returns (row, None), or
    (None, why): no such row, or not run after the limit."""
    start = clock()
    while True:
        out = ssh.run("health")
        m = re.search(rf"^{re.escape(check)} +\S+ +.*$", out, re.M)
        if not m:
            return None, f"no {check} line in health: {out[:200]!r}"
        row = m.group(0)
        if not re.search(r" never +\(not run yet\)$", row):
            return row, None
        waited = clock() - start
        if waited >= limit:
            return None, f"{check}: not run after {waited:.0f} s"
        sleep(min(poll, limit - waited))


def health_step(check, patterns):
    """A smoke step: `check`'s row, once it has run (health_row()), matches every pattern."""
    def step(ssh):
        row, why = health_row(ssh, check)
        if why:
            return False, why
        missing = [p for p in patterns if not re.search(p, row)]
        return (False, f"no match for {missing[0]!r} in: {row!r}") if missing else (True, "")
    return step


class Error(Exception):
    pass


# The scratch directories the harness makes at the top of the card (/smoke, /smoke-lua, /bench, ...)
# are root's to make: `/` is root's (docs/design/permissions.md §5). An ordinary user's session
# keeps them in the user's home instead, /home/<name>, and the harness leaves the scripts as they
# are: the session maps the paths on the way out and back (Ssh.top, below).
SCRATCH_RE = re.compile(r"(?<![\w.~/-])(/(?:smoke(?:-[a-z]+)?|bench)\b)")


class _Channel:
    """Reading with timeouts from a file descriptor, keeping what has arrived."""

    last_prompt = None  # the prompt run() saw last: "root@sos# ", "alice@sos> "
    top = ""            # where the scratch directories are: "" (at the top of the card), or a home

    def __init__(self, fd):
        self.fd = fd
        self.buf = ""

    def to_board(self, text):
        """A line with its scratch paths as this session keeps them."""
        return SCRATCH_RE.sub(lambda m: self.top + m.group(1), text) if self.top else text

    def from_board(self, text):
        """Output with the session's scratch paths as the scripts name them."""
        return text.replace(self.top + "/smoke", "/smoke").replace(self.top + "/bench", "/bench") \
            if self.top else text

    def at_top(self):
        """The directory that holds the scratch directories: "/" or the session's home."""
        return self.top or "/"

    def _read(self, timeout):
        r, _, _ = select.select([self.fd], [], [], timeout)
        if not r:
            return False
        data = os.read(self.fd, 4096)
        if not data:
            raise Error("connection closed")
        self.buf += data.decode("utf-8", "replace")
        return True

    def drain(self, quiet=1.0, limit=10.0):
        """Reads until nothing arrives for `quiet` seconds; returns what came."""
        end = time.monotonic() + limit
        while time.monotonic() < end and self._read(quiet):
            pass
        out, self.buf = self.buf, ""
        return out

    def wait_for(self, pattern, timeout):
        """Reads until the cleaned text matches `pattern`; returns (text up to the match end)."""
        rx = re.compile(pattern)
        end = time.monotonic() + timeout
        while True:
            m = rx.search(clean(self.buf))
            if m:
                text = clean(self.buf)
                self.buf = ""
                return text[:m.end()]
            left = end - time.monotonic()
            if left <= 0:
                raise Error(f"timed out waiting for {pattern!r}; got {clean(self.buf)[-200:]!r}")
            self._read(min(left, 0.5))

    def write(self, text):
        os.write(self.fd_out, text.encode())

    def run(self, line, timeout=30.0, keys=None, keys_after=2.0):
        """Sends one line and returns its output: after the echo, up to the next prompt.
        keys: bytes typed `keys_after` seconds later, for a command that waits for them (q for
        the pager, \x03 for Ctrl-C)."""
        self.drain(quiet=0.2, limit=2.0)
        line = self.to_board(line)
        self.write(line + "\r")
        if keys:
            time.sleep(keys_after)
            self.write(keys)
        # After keys (the pager's q), the prompt may follow the last screen line directly.
        start = "" if keys else r"(?:^|\n)"
        text = self.wait_for(start + PROMPT_RE + r"$", timeout)
        # A prompt that arrives with more output after it isn't the end: keep reading briefly.
        text += clean(self.drain(quiet=0.3, limit=1.0))
        text, seen = split_prompt(text, self.last_prompt)
        self.last_prompt = seen or self.last_prompt
        lines = text.split("\n")
        # Drop the echoed command line, wherever the line editor put it.
        for i, l in enumerate(lines[:3]):
            if l.rstrip().endswith(line.rstrip()):
                lines = lines[i + 1:]
                break
        return self.from_board("\n".join(lines).rstrip("\n"))


class Console(_Channel):
    """The USB console. Closing the port (with HUPCL) locks it again."""

    def __init__(self, port, password):
        fd = os.open(port, os.O_RDWR | os.O_NOCTTY)
        attrs = termios.tcgetattr(fd)
        attrs[0] = 0                                    # iflag
        attrs[1] = 0                                    # oflag
        attrs[2] = termios.CS8 | termios.CREAD | termios.CLOCAL | termios.HUPCL
        attrs[3] = 0                                    # lflag: raw, no echo
        attrs[4] = attrs[5] = termios.B115200
        attrs[6][termios.VMIN] = 0
        attrs[6][termios.VTIME] = 0
        termios.tcsetattr(fd, termios.TCSANOW, attrs)
        super().__init__(fd)
        self.fd_out = fd
        self.password = password

    def login(self):
        """Logs in once. A wrong password is not retried: answers are counted and delayed."""
        self.drain(quiet=0.5, limit=3.0)
        self.write("\r")
        seen = self.wait_for(r"Password: ?$|" + PROMPT_RE + "$", 10)
        self.last_prompt = split_prompt(seen)[1]
        if self.last_prompt:
            return
        self.write(self.password + "\r")
        self.wait_for(PROMPT_RE + r"$", 15)
        self.drain(quiet=1.0, limit=10.0)               # the log held while locked, redrawn prompt
        time.sleep(1.0)
        self.write("\r")
        seen = self.wait_for(r"Password: ?$|" + PROMPT_RE + "$", 10)
        self.last_prompt = split_prompt(seen)[1]
        if not self.last_prompt:
            raise Error("the console locked again right after login")

    def close(self):
        try:
            self.write("logout\r")
            time.sleep(0.3)
        except OSError:
            pass
        os.close(self.fd)


class Ssh(_Channel):
    """A shell over `ssh -T`."""

    def __init__(self, host, user=None, extra=(), new_session=False):
        """new_session: ssh gets a session of its own, so a Ctrl-C at the terminal reaches the
        script alone, not its connection (tools/board/perm-soak.py stops by itself)."""
        self.host, self.user, self.extra = host, user, tuple(extra)
        target = f"{user}@{host}" if user else host
        self.proc = subprocess.Popen(
            ["ssh", "-T", "-o", "BatchMode=yes", "-o", "ConnectTimeout=10", *extra, target],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, bufsize=0,
            start_new_session=new_session)
        super().__init__(self.proc.stdout.fileno())
        self.fd_out = self.proc.stdin.fileno()

    def _login_name(self):
        """The name ssh logs in with: the one given, or the one ssh picks itself (its config's
        `User`, else the local account), as `ssh -G` says."""
        if self.user:
            return self.user
        try:
            out = subprocess.run(["ssh", "-G", *self.extra, self.host], capture_output=True,
                                 text=True, timeout=10).stdout
        except (OSError, subprocess.TimeoutExpired):
            return "(the name ssh picks)"
        for line in out.splitlines():
            if line.startswith("user "):
                return line.split(" ", 1)[1].strip()
        return "(the name ssh picks)"

    def login(self):
        # A board refuses a name that is no user, and a key not listed for it, with the same
        # "Permission denied" (docs/design/users.md §5.1): say what to look at, not just that
        # the prompt never came.
        text = self.wait_for(r"(?:" + PROMPT_RE + r"$|Permission denied[^\n]*)", 20)
        if "Permission denied" in text:
            name = self._login_name()
            picked = "" if self.user else f"Without --user, ssh logs in as {name!r}. "
            raise Error(
                f"ssh login to {self.host} refused for the name {name!r}: the board has no such "
                "user, or this machine's key is not listed for it (the board does not say which). "
                f"{picked}Give --user <name> for a user the key is "
                "listed for (the board's console: `user` lists the users, `key list` the keys), "
                "or add one: `user add <name>`, `key add <name> <key>`.")
        self.last_prompt = split_prompt(text)[1]
        self.drain(quiet=0.5, limit=3.0)
        name = self._login_name()
        self.top = "" if name == "root" else f"/home/{name}"

    def close(self):
        try:
            self.write("logout\r")
            self.proc.wait(timeout=5)
        except (OSError, subprocess.TimeoutExpired):
            self.proc.kill()
