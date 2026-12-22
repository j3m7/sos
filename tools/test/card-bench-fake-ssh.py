#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# A fake board for tools/test/card-bench-test.py: stands in for `ssh -T root@<host>` (the test puts
# it first in PATH under that name) and answers the `sd` commands tools/board/card-bench.py sends,
# with the firmware's own output (tools/test/card-bench-fixtures/ are lines of real transcripts of
# `sd info` and `sd bench` on a board; the questions of `sd format` are its source's, src/files/
# sdcard.c). Every line it is sent goes to $FAKE_LOG; the card's state (mounted, clock) lives in
# $FAKE_STATE, so a second connection sees what the first left.
#
# Scenarios, by environment:
#   FAKE_SERIAL=0x00005948     the card's serial
#   FAKE_ASK_SERIAL=...        the serial in the questions' "The card:" line, if another
#   FAKE_BENCH_QUESTION=...    a different question for `sd bench` (it takes only 'yes')
#   FAKE_IDLE_QUESTION=1       `sd bench` asks "Really? " with no 'yes' in it
#   FAKE_FAIL_CLOCK=<kHz>      the bench at that clock ends "run=failed bad=3"
#   FAKE_HANG=1                `sd bench` goes on until Ctrl-C
#   FAKE_UNMOUNTED=1           the card starts unmounted by hand
#   FAKE_BUSY_MOUNTS=<n>       the first n `sd mount` say the card is in use
#   FAKE_FORMAT_CRYPT=plain    `sd format` makes this kind whatever it was asked
#   FAKE_SPLIT_QUESTION=1      every question's ": " comes 0.4 s after the rest (a split read)
#   FAKE_SPEED_WRONG=<MHz>:<kHz>  `clocks sd <MHz>` says it set <kHz> instead (and sets it)
#   FAKE_ASKED=<MHz>              the clock saved before the run (default: none, "default")

import json
import os
import re
import select
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
FIX = os.path.join(HERE, "card-bench-fixtures")
ENV = os.environ
SERIAL = ENV.get("FAKE_SERIAL", "0x00005948")
STATE = ENV["FAKE_STATE"]
LOG = ENV["FAKE_LOG"]


def fixture(name):
    return open(os.path.join(FIX, name)).read()


def load():
    try:
        return json.load(open(STATE))
    except FileNotFoundError:
        return {"mounted": not ENV.get("FAKE_UNMOUNTED"), "by_hand": bool(ENV.get("FAKE_UNMOUNTED")),
                "khz": 25000, "asked": ENV.get("FAKE_ASKED", "default"), "crypt": "encrypted", "busy_mounts": int(ENV.get("FAKE_BUSY_MOUNTS", "0"))}


def save(st):
    json.dump(st, open(STATE, "w"))


def out(text):
    sys.stdout.write(text.replace("\n", "\r\n"))
    sys.stdout.flush()


def prompt():
    out("sos# ")


def info_text(st):
    if st["by_hand"] and not st["mounted"]:
        return "card:   unmounted by hand ('sd mount' mounts it again)\n"
    t = fixture("info.txt").replace("0x00005948", SERIAL)
    t = t.replace("SPI clock 25000 kHz", f"SPI clock {st['khz']} kHz")
    if st["crypt"] == "plain":
        t = re.sub(r"^crypt: .*$", "crypt:  none (a plain card)", t, flags=re.M)
    return t


class Input:
    def __init__(self):
        self.fd = sys.stdin.fileno()
        self.buf = b""

    def get(self, timeout=None):
        """('line', text), ('ctrl-c', ''), ('eof', '') or ('idle', '') after `timeout`. A line ends
        at CR or LF; an empty one is skipped."""
        while True:
            hit = [i for i, b in enumerate(self.buf) if b in (3, 10, 13)]
            if hit:
                i = hit[0]
                chunk, kind, self.buf = self.buf[:i], self.buf[i], self.buf[i + 1:]
                if kind == 3:
                    return "ctrl-c", ""
                if chunk:
                    return "line", chunk.decode()
                continue
            r, _, _ = select.select([self.fd], [], [], timeout)
            if not r:
                return "idle", ""
            data = os.read(self.fd, 4096)
            if not data:
                return "eof", ""
            self.buf += data


def log(line):
    with open(LOG, "a") as f:
        f.write(line + "\n")


def ask(inp, question):
    """Prints a question and returns the answer line (echoed)."""
    if ENV.get("FAKE_SPLIT_QUESTION") and question.endswith(": "):
        out(question[:-2])
        time.sleep(0.4)
        out(": ")
    else:
        out(question)
    kind, text = inp.get()
    if kind != "line":
        return None
    log(f"ANSWER {text}")
    out(text + "\n")
    return text


def card_line():
    s = ENV.get("FAKE_ASK_SERIAL", SERIAL)
    return f"The card: SDU1 (maker 0x74, OEM JE, rev 0.2), serial {s}, made 2015-01, 8.0 GB (15794176 sectors).\n"


def bench(inp, st):
    if st["mounted"]:
        out("the card is mounted: run 'sd unmount' first\n")
        return
    q = fixture("bench-question.txt").splitlines(True)
    text = card_line() + "".join(q[1:])
    plain = st.get("crypt") == "plain"
    if plain:  # like sd_bench.c: a plain card's free blocks hold nothing, so no question
        out(card_line())
    elif ENV.get("FAKE_IDLE_QUESTION"):
        ans = ask(inp, text + "Really? ")
        out("not benchmarked\n")
        return
    if not plain:
        question = ENV.get("FAKE_BENCH_QUESTION", "Benchmark the card? Type 'yes': ")
        ans = ask(inp, text + question)
        if ans != "yes" or ENV.get("FAKE_BENCH_QUESTION"):
            out("not benchmarked\n")
            return
    run = fixture("bench-run.txt").replace("khz=25000", f"khz={st['khz']}")
    run = run.replace("0x00005948", ENV.get("FAKE_BENCH_PSN", SERIAL))
    if plain:
        run = run.replace("enc=encrypted", "enc=plain")
    if ENV.get("FAKE_HANG"):
        out(run.splitlines(True)[0])
        while True:
            kind, _ = inp.get(timeout=0.2)
            if kind == "ctrl-c":
                log("CTRL-C")
                out("stopping (waiting for the card)\nstopped before anything was written\n")
                return
            if kind == "eof":
                return
    if str(ENV.get("FAKE_FAIL_CLOCK")) == str(st["khz"]):
        run = run.replace("run=ok", "run=failed").replace("bad=0", "bad=3")
    out(run)


def fmt(inp, st, plain):
    text = info_text(st) + "This erases the whole card (all partitions) and formats it as ext4"
    if plain:
        text += ", not\nencrypted: anyone with the card can read it.\n"
    else:
        text += ",\nencrypted with a new key that this device keeps. A PC can't read it.\n"
    text += "Room for 123456 files and directories (one per 16 KB, the default):\n"
    text += "It runs on core 1; Ctrl-C gives the prompt back but doesn't stop it.\n" + card_line()
    ans = ask(inp, text + "Erase the card? Type 'yes': ")
    if ans != "yes":
        out("not formatted\n")
        return
    kind = ENV.get("FAKE_FORMAT_CRYPT") or ("plain" if plain else "encrypted")
    if not plain:
        out("\nStore this key for recovery. It's shown only now, and it's the only\n")
        out("card id:  00112233445566778899aabbccddeeff\n")
        key = "data key: " + "ab" * 16 + "\n"
        out(key[:20])                                   # in two pieces, as a slow link may
        time.sleep(0.1)
        out(key[20:])
    time.sleep(0.2)
    out("formatted in 12.3 s\nmade /home, /sys and /var (the layout SOS keeps its data in)\n")
    st.update(mounted=True, by_hand=False, crypt=kind)
    out(info_text(st))


def main():
    inp = Input()
    st = load()
    out("\nSOS - Small/Secure OS\n\nConnected.\n\nlogged in as root (key test)\n")
    prompt()
    while True:
        kind, text = inp.get()
        if kind == "eof":
            return
        if kind != "line":
            prompt()
            continue
        log(text)
        out(text + "\n")
        words = text.split()
        st = load() if os.path.exists(STATE) else st
        if words[:2] == ["sd", "info"] or words == ["sd"]:
            out(info_text(st))
        elif words == ["clocks"]:
            asked = "default" if st["asked"] == "default" else f"{float(st['asked']):.1f} MHz"
            out("clock        asked         now       limit  from\n"
                "sys              -   150.0 MHz   150.0 MHz  crystal, system PLL\n"
                f"sd     {asked:>11} {st['khz'] / 1000:>7.1f} MHz    25.0 MHz  peri / 6\n")
        elif words[:2] == ["clocks", "sd"] and len(words) == 3:
            try:
                khz = 25000 if words[2] == "default" else round(float(words[2]) * 1000)
            except ValueError:
                khz = 0
            if not 1000 <= khz <= 75000 or khz % 100:
                out("usage: clocks [sd <MHz, 1 to 75, at most one decimal> | sd default | default]\n")
            else:
                wrong = ENV.get("FAKE_SPEED_WRONG", ":").split(":")
                if words[2] == wrong[0]:
                    khz = int(wrong[1])
                st["khz"], st["asked"] = khz, words[2]
                if st["by_hand"]:
                    out(f"sd: {khz / 1000:.1f} MHz from the next mount ('sd mount')\n")
                else:
                    out(f"sd: {khz / 1000:.1f} MHz (asked for {khz / 1000:.1f} MHz)\n")
        elif words == ["sd", "unmount"]:
            st.update(mounted=False, by_hand=True)
            out("unmounted; safe to remove the card\n")
        elif words == ["sd", "mount"]:
            if st["busy_mounts"] > 0:
                st["busy_mounts"] -= 1
                out("the card is in use by sd format\n")
            else:
                st.update(mounted=True, by_hand=False)
                out(info_text(st))
        elif words[:2] == ["sd", "bench"]:
            bench(inp, st)
        elif words[:2] == ["sd", "format"]:
            fmt(inp, st, words[2:] == ["plain"])
        else:
            out(f"{words[0] if words else ''}: unknown command\n")
        save(st)
        prompt()


if __name__ == "__main__":
    main()
