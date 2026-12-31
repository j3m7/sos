# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""Programs for compare-standin.sh: `ps`, `cc <words>`, or `run <file> <name> <words>`, in the emulator or acted."""
import os
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time

WORK = os.environ["STANDIN"]
HERE = os.path.dirname(os.path.realpath(__file__))
SDK = os.path.realpath(f"{HERE}/../..")
PS = f"{WORK}/ps"


def stands_for(path):
    """The program at `path` goes aside, and a script that runs it is there instead."""
    with open(path, "rb") as f:
        if f.read(2) == b"#!":              # one that stands for something already
            return
    fd, real = tempfile.mkstemp(dir=f"{WORK}/bin", prefix="real-")
    os.close(fd)
    shutil.move(path, real)
    with open(path, "w") as f:
        f.write(f'#!/usr/bin/env bash\n# real {real}\nexec python3 {HERE}/program.py run {real} "$0" "$@"\n')
    os.chmod(path, 0o755)


def alive(pid):
    try:
        os.kill(pid, 0)
        return True
    except ProcessLookupError:
        return False


def table():
    rows = []
    for n in sorted(os.listdir(PS), key=int):
        try:
            with open(f"{PS}/{n}") as f:
                pid, state, what = f.read().split("\t")
        except OSError:
            continue
        if alive(int(pid)):
            rows.append((n, state, what))
        else:
            os.path.exists(f"{PS}/{n}") and os.remove(f"{PS}/{n}")
    return rows


def ps():
    rows = table()
    print(" ID  USER      WHERE  STATE    AGE  CPU   MEMORY  WHAT" if rows else "nothing runs (a shell's background commands: 'jobs')")
    for n, state, what in rows:
        print(f"{n}  somebody  1      {state:7}  1s   1.0s  256 KB  {what}")


class End(Exception):
    pass


def run(real, path, words):
    name = os.path.basename(path)
    if len(table()) >= 4:
        print("native: no place for another program", file=sys.stderr)
        return 1
    n = 100
    while True:
        try:
            fd = os.open(f"{PS}/{n}", os.O_CREAT | os.O_EXCL | os.O_WRONLY)
            break
        except FileExistsError:
            n += 1

    def state(s):
        with open(f"{PS}/{n}", "w") as f:
            f.write(f"{os.getpid()}\t{s}\t{os.path.realpath(path)}")
    os.close(fd)
    state("runs")

    def stop(sig, _):
        raise End("stopped" if sig == signal.SIGTERM else "stopped (Ctrl-C)")
    signal.signal(signal.SIGTERM, stop)
    signal.signal(signal.SIGINT, stop)
    try:
        if name == os.environ.get("SPOIL"):
            print("spoiled")
            return 0
        act = ACTED.get(name)
        if act and (name != "ask" or sys.stdin.isatty()):
            return act(words, state, path)
        return emulated(real, words)
    except End as e:
        print(f"\nnative: {path} {e}", file=sys.stderr)
        return 1
    finally:
        os.path.exists(f"{PS}/{n}") and os.remove(f"{PS}/{n}")


def emulated(real, words):
    mem = {"mail": 1536, "mail-check": 1536, "mail-view": 1536}.get(os.path.basename(sys.argv[3]), 2048)
    sys.stdout.flush()
    copies = []
    for i, x in enumerate(words):               # the emulator's "/" is this directory: what is above it comes in as a copy
        if x.startswith("../") and os.path.isfile(x):
            with open(x, "rb") as f:
                real_x = re.match(rb"(?s)#!/usr/bin/env bash\n# real (\S+)\n", f.read(300))
            shutil.copyfile(real_x[1].decode() if real_x else x, f".in{i}")
            words[i] = f".in{i}"
            copies.append(f".in{i}")
    try:
        return emulate(real, words, mem)
    finally:
        for x in copies:
            os.remove(x)


def emulate(real, words, mem):
    p = subprocess.Popen([os.environ.get("PYTHON", "python3"), f"{SDK}/tools/run.py", os.path.dirname(SDK), os.getcwd(), real, *words],
                         env={**os.environ, "MEM": str(mem << 10), "BASH_ENV": ""})
    try:
        return 1 if p.wait() else 0
    except End:
        p.kill()
        p.wait()
        raise


def fault(words, state, path):
    name = os.path.relpath(os.path.abspath(path), WORK)[:32]        # as SOS cuts it
    raise End(f"{name} stopped: bad memory access at 0x115ff650 (address 0x20000000)")


def forever(words, state, path):
    state("waits")
    while True:
        time.sleep(1)


def flood(words, state, path):
    while True:
        print("x" * 70)
        time.sleep(0.01)


def leaves(words, state, path):
    for i in range(3):
        with open(f"leaves.{i}", "w") as f:
            f.write("x")
    forever(words, state, path)


def keeps(words, state, path):
    time.sleep(int(words[0]))
    print("kept")
    return 0


def held(words, state, path):
    print("held")
    return 0


def ask(words, state, path):
    if os.tcgetpgrp(0) != os.getpgrp():
        state("asks")
        print(f"\n[1] asks a question: {path}: fg", flush=True)
        os.kill(0, signal.SIGSTOP)              # the job, until fg
        state("runs")
    while True:
        print("name? ", end="", flush=True)
        got = sys.stdin.readline()
        if not got:
            print("end")
            return 0
        print(f"[{got}]", flush=True)


def keys():
    """A screen's keys, Ctrl-C (which ends the list) among them; Ctrl-\\ ends the program."""
    import termios
    import tty
    was = termios.tcgetattr(0)
    tty.setcbreak(0)
    now = termios.tcgetattr(0)
    now[3] &= ~termios.ISIG
    termios.tcsetattr(0, termios.TCSANOW, now)
    try:
        while True:
            b = os.read(0, 1)
            if b == b"\x1c":
                raise End("stopped (Ctrl-\\)")
            yield b.decode()
    finally:
        termios.tcsetattr(0, termios.TCSANOW, was)


def in_screen(words, state, path):
    print("in the screen")
    if words[0] == "fault":
        fault(words, state, path)
    if words[0] == "loop":                      # SOS ends it 5 s after a Ctrl-C
        state("waits")
        for k in keys():
            if k == "\x03":
                time.sleep(5)
                raise End("stopped (Ctrl-C)")
    print(f"\r\n{words[1]} got -, 0", flush=True)
    for i, k in enumerate(keys(), 1):
        if k == "q":
            break
        print(f"\r\n{words[1]} got {k}, {i}", flush=True)
    print(f"\r\n{words[1]} is done")
    return 0


def tetris(words, state, path):
    print("score 0", flush=True)
    for k in keys():
        if k == "q":
            break
        print("\r paused " if k == "p" else "\rscore 1", end="", flush=True)
    print("\r\nscore 168, 0 lines, level 1")
    return 0


def irc(words, state, path):
    conf = os.path.expanduser("~/irc.conf")
    if words == ["setup"]:
        for q in ("Server: ", "TLS [yes]: ", "Nickname: "):
            print(q, end="", flush=True)
            sys.stdin.readline()
        with open(conf, "w") as f:
            f.write("192.0.2.1")
        print("Saved.")
    elif words == ["show"]:
        with open(conf) as f:
            print("server:", f.read())
    elif words == ["forget"]:
        os.remove(conf)
        print("Removed.")
    elif words[:1] == ["-n"]:
        nick, room = words[1], "-"
        print(f"{nick} on irc.example  connecting", flush=True)
        time.sleep(1)
        if os.environ.get("NO_CHAT"):
            print("irc: closed by the server: go away")
            return 1
        print("logged in: /join #channel, /help", flush=True)
        line = ""
        for k in keys():
            if k == "\x03":
                return 130
            if k not in "\r\n":
                line += k
                continue
            if line == "/quit":
                return 0
            if line.startswith("/join "):
                room = line[6:]
                print(f"{room} -!- {nick} has joined", flush=True)
            else:
                print(f"{room} <{nick}> {line}", flush=True)
            line = ""
    elif words:
        print("irc: 127.0.0.1:1: refused")
        return 1
    else:
        print("connecting", flush=True)
        for k in keys():
            if k == "\x03":
                return 130
            print("\r\nEnter: go there" if k == "\x0f" else "\r\nconnecting", flush=True)
    return 0


def mail(words, state, path):
    if words[0] in ("check", "sync"):
        with open(f"{WORK}/var/mail/1001/_accounts/{words[1]}") as f:
            print(f.read())
        os.makedirs(f"{WORK}/var/mail/1001/_state/{words[1]}", exist_ok=True)
        if words[0] == "sync":
            os.makedirs(f"{WORK}/var/mail/1001/{words[1]}/.tests", exist_ok=True)
        return not os.path.exists(f"{WORK}/secret")
    if not os.path.exists(f"{WORK}/var/mail/1001/_state/cmp-mail/INBOX.state"):
        print("not synced yet")
        return 0
    print("1/20\r\nnumber 20", flush=True)
    cur = f"{WORK}/var/mail/1001/cmp-mail/cur"
    at, pressed = 20, 0
    for k in keys():
        if k in "\r\nJ":
            at -= pressed
            pressed = 1
            name = next(n for n in os.listdir(cur) if n.startswith(f"{at}."))
            os.rename(f"{cur}/{name}", f"{cur}/{name}S")
            print(f"\r\nThis is message {at}.", flush=True)
        elif k == "q":
            pressed += 10
            if pressed > 15:
                break
    return 0


ACTED = {**dict.fromkeys(("read_sram", "run_data", "write_code", "write_flash", "deep_stack"), fault), **dict.fromkeys(("loop", "sleeps"), forever),
         "flood": flood, "leaves_open": leaves, "keeps": keeps, "bad_calls": held, "forged_return": held, "bad_spans": lambda *_: 0,
         "ask": ask, "in_screen": in_screen, "tetris": tetris, "irc": irc, "mail": mail, "files": lambda *_: print("good") or 0,     # the emulator hasn't all of its calls
         "dirty": lambda *_: print("clean") or 0}


def cc(words):
    tcc = os.environ["STANDIN_TCC"]
    env = {**os.environ, "BASH_ENV": ""}
    if words[-1] == "-v":
        print("a compiler")
        return 0
    out = words[words.index("-o") + 1]
    if "-c" in words and os.path.exists(f"{tcc}/thumb-tcc"):
        line = [f"{tcc}/thumb-tcc", f"-B{tcc}", "-nostdinc", f"-I{SDK}/libc/include", f"-I{SDK}/libc/yasos", f"-I{tcc}/include", *words]
    elif "-c" in words:
        line = [f"{tcc}/armv8m-tcc", f"-B{tcc}/lib", "-ccompat", "-fvisibility=hidden", "-mcpu=cortex-m33", "-mfloat-abi=softfp", "-mfpu=fpv5-sp-d16",
                "-nostdinc", f"-I{SDK}/libc/include", f"-I{SDK}/libc/yasos", f"-I{tcc}/include", *words]
    else:
        line = [f"{SDK}/tools/cc.sh", tcc, "--libc", *words]
    p = subprocess.run(line, env=env)
    if p.returncode == 0 and "-c" not in words:
        stands_for(out)
    return 1 if p.returncode else 0


if __name__ == "__main__":
    what = sys.argv[1]
    sys.exit(ps() if what == "ps" else cc(sys.argv[2:]) if what == "cc" else run(sys.argv[2], sys.argv[3], sys.argv[4:]))
