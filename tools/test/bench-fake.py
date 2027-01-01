#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# tools/board/bench.py's card modules against a board that isn't there (tools/test/bench-test.sh
# runs this): a few dozen lines of shell over a socket pair, working in a directory of the
# workstation, answering with the firmware's own lines (src/shell/pipe.c wc_line(),
# src/files/files.c, tar.c, tar_create.c, gzip.c, src/shell/shell.c cmd_mem()). The modules
# run whole (sftp, fs, unpack, hash, pipes, dir, and system's end figures), their checks included: a
# wrong hash, count or summary line fails here as it would on a board. Then the record of the
# run is checked for what must not be in a published file: the board's serial, name and
# address, and the board's output.
#
#   tools/test/bench-fake.py        prints "ok", or what went wrong (exit 1)

import argparse
import glob
import gzip
import hashlib
import io
import json
import os
import shutil
import socket
import sys
import tarfile
import tempfile
import threading

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(ROOT, "tools", "board"))
import boardio  # noqa: E402
import benchlib  # noqa: E402

SERIAL = "CCCCCCCCCCCCCCCC"
HOST = "fakeboard.example"
NAME = "bench-7"


class Shell:
    """The commands the benchmarks send, on files under `root`."""

    def __init__(self, root):
        self.root = root
        self.marked = set()                 # the files `chmod +x` marked: `sh` runs only those

    def p(self, path):
        return os.path.join(self.root, path.lstrip("/"))

    def line(self, line):
        if len(line) > 256:
            return "line over 256 bytes; not run\n"
        if "; " in line:
            return "".join(self.line(one) for one in line.split("; "))
        target = None
        if " > " in line:
            line, target = line.rsplit(" > ", 1)
        stages = [s.strip() for s in line.split(" | ")]
        data, said = self.command(stages[0].split())
        for stage in stages[1:]:
            if stage == "sha256sum":
                data = f"{hashlib.sha256(data).hexdigest()}  -\n".encode()
                continue
            if stage != "wc":
                return f"{stage.split()[0]}: unknown command\n"
            data = self.wc(data).encode()
        if target:
            with open(self.p(target), "wb") as f:
                f.write(data)
            data = b""
        return data.decode("utf-8", "replace") + said

    @staticmethod
    def wc(data):
        return f"{data.count(b'\n')} {len(data.split())} {len(data)}\n"

    def command(self, w):
        """(what goes down the pipe, what goes to the terminal)."""
        cmd, args = w[0], w[1:]
        if cmd == "echo":
            return (" ".join(args) + "\n").encode(), ""
        if cmd == "mkdir":
            os.mkdir(self.p(args[0]))
            return b"", ""
        if cmd == "rm":
            path = self.p(args[-1])
            if not os.path.lexists(path):
                return b"", f"rm: {args[-1]}: no such file or directory\n"
            if args[0] == "-r":
                shutil.rmtree(path)
            else:
                os.unlink(path)
            return b"", ""
        if cmd in ("cat", "zcat") or (cmd == "gunzip" and args[0] == "-c"):
            data = b""
            for path in sorted(glob.glob(self.p(args[-1]))):
                with open(path, "rb") as f:
                    data += f.read()
            return (data if cmd == "cat" else gzip.decompress(data)), ""
        if cmd == "gunzip":
            said = ""
            for path in sorted(glob.glob(self.p(args[-1]))):
                with open(path, "rb") as f, open(path.removesuffix(".gz"), "wb") as out:
                    n = out.write(gzip.decompress(f.read()))
                said += f"{os.path.basename(path)}: {n} bytes in 1 ms (1 KB/s)\n"
            return b"", said
        if cmd == "wc":
            with open(self.p(args[0]), "rb") as f:
                return self.wc(f.read()).encode(), ""
        if cmd == "grep":
            with open(self.p(args[1]), "rb") as f:
                return b"".join(l for l in f if args[0].encode() in l), ""
        if cmd == "chmod" and args[0] == "+x":
            self.marked.add(args[1])
            return b"", ""
        if cmd == "cp":
            shutil.copyfile(self.p(args[0]), self.p(args[1]))
            n = os.path.getsize(self.p(args[1]))
            return b"", f"copied {n} bytes in 2000 ms ({n // 2048} KB/s)\n"
        if cmd in ("sha256sum", "sha1sum", "sha512sum"):
            with open(self.p(args[0]), "rb") as f:
                return f"{hashlib.new(cmd[:-3], f.read()).hexdigest()}  {args[0]}\n".encode(), ""
        if cmd == "gzip":
            path = self.p(args[-1])
            with open(path, "rb") as f:
                data = f.read()
            with open(path + ".gz", "wb") as f:
                f.write(gzip.compress(data, 1))
            made = os.path.getsize(path + ".gz")
            return b"", (f"{os.path.basename(path)}.gz: {made} bytes from {len(data)} "
                         f"({made * 100 // len(data)}%) in 900 ms (1100 KB/s)\n")
        if cmd == "sh":
            if args[0] not in self.marked:
                return b"", f"sh: {args[0]}: not marked to run: chmod +x\n"
            with open(self.p(args[0])) as f:
                for line in f:
                    if line.strip():
                        self.line(line.strip())
            return b"", ""
        if cmd == "tar" and args[0] in ("xf", "xzf"):
            with tarfile.open(self.p(args[1])) as tar:
                names = tar.getmembers()
                tar.extractall(self.p(args[3]), filter="data")
            files = sum(m.isfile() for m in names)
            return b"", (f"{files} files, {len(names) - files} directories, 0 skipped: 62.5 KB "
                         "in 4.1 s (15 KB/s, 240 files/s)\n")
        if cmd == "tar" and args[0] == "cf":
            buf = io.BytesIO()
            with tarfile.open(fileobj=buf, mode="w") as tar:
                tar.add(self.p(args[3] + "/" + args[4]), arcname=args[4])
                names = tar.getmembers()
            with open(self.p(args[1]), "wb") as f:
                f.write(buf.getvalue())
            files = sum(m.isfile() for m in names)
            return b"", (f"{args[1]}: {files} files, {len(names) - files} directories, 0 "
                         "skipped: 62.5 KB read in 3.0 s (20 KB/s, 330 files/s)\n")
        if cmd == "ls":
            path = self.p(args[0])
            if not os.path.isdir(path):
                return b"", f"ls: {args[0]}: no such file or directory\n"
            names = sorted(os.listdir(path))
            return "".join(f"{n}\n" for n in names).encode(), ""
        if cmd == "du":
            return f"64 KB  {args[-1]}\n".encode(), ""
        if cmd == "which":
            return f"{args[0]}: /var/bin/{args[0]} (native)\n".encode(), ""
        if cmd == "version":
            return (f"SOS v9.9.9 (0123456789ab)\nboard: serial {SERIAL} (Pico 2 W)\n").encode(), ""
        if cmd == "mem":
            return (b"heap:  88208 in use, 120000 top, 380000 total\n"
                    b"       largest free block 250000 (240000 above the top)\n"
                    b"stack: 4376 peak of 16384 bytes\n"), ""
        if cmd == "sd":
            return b"card:   SDHC, 7600 MB, SPI clock 25000 kHz\n", ""
        return b"", f"{cmd}: unknown command\n"


class FakeProc:
    def poll(self):
        return None

    def kill(self):
        pass

    def wait(self, timeout=None):
        return 0


class FakeSsh(boardio._Channel):
    """A boardio channel whose other end is a Shell on a thread."""

    def __init__(self, shell, prompt="alice@sos> "):
        ours, theirs = socket.socketpair()
        self.sock = ours
        super().__init__(ours.fileno())
        self.fd_out = ours.fileno()
        self.proc = FakeProc()
        threading.Thread(target=self.serve, args=(theirs, shell, prompt.encode()),
                         daemon=True).start()

    @staticmethod
    def serve(sock, shell, prompt):
        sock.sendall(b"SOS v9.9.9 (0123456789ab)\r\n" + prompt)
        buf = b""
        while True:
            data = sock.recv(4096)
            if not data:
                return
            buf += data
            while b"\r" in buf:
                line, buf = buf.split(b"\r", 1)
                line = line.decode()
                if line == "logout":
                    sock.close()
                    return
                try:
                    out = shell.line(line) if line else ""
                except (OSError, IndexError, tarfile.TarError) as e:
                    out = f"{line.split()[0]}: {e}\n"
                sock.sendall((line + "\n" + out).replace("\n", "\r\n").encode() + prompt)

    def login(self):
        self.last_prompt = boardio.split_prompt(self.wait_for(boardio.PROMPT_RE + r"$", 5))[1]

    def close(self):
        self.sock.close()


class FakeSftp:
    """benchlib.Sftp's run() and close(), on the Shell's directory."""

    def __init__(self, shell):
        self.shell = shell

    def run(self, commands, timeout=300):
        for c in commands:
            w = c.lstrip("-").split()
            try:
                if w[0] == "put":
                    shutil.copyfile(w[1], self.shell.p(w[2]))
                elif w[0] == "get":
                    shutil.copyfile(self.shell.p(w[1]), w[2])
                elif w[0] == "rm":
                    os.unlink(self.shell.p(w[1]))
                elif w[0] == "mkdir":
                    os.mkdir(self.shell.p(w[1]))
                elif w[0] == "rmdir":
                    os.rmdir(self.shell.p(w[1]))
                elif w[0] == "ls":
                    os.listdir(self.shell.p(w[-1]))
                else:
                    raise boardio.Error(f"fake sftp: {c}")
            except OSError as e:
                if not c.startswith("-"):
                    raise boardio.Error(f"fake sftp: {c}: {e}") from None
        return 0.5

    def close(self):
        pass


def main():
    failures = []

    def check(ok, what):
        if not ok:
            failures.append(what)

    mods = {m.GROUP: m for m in benchlib.load_modules()}
    with tempfile.TemporaryDirectory() as card, tempfile.TemporaryDirectory() as tmp:
        shell = Shell(card)
        a = argparse.Namespace(user=None, no_card=False, repeat=2, size=64, text=32, files=30,
                               small=5, quick=False, no_cold=False, image=None, port=None,
                               http_base=None)
        board = {"serial": SERIAL, "name": NAME, "shared": False, "board": "pico2_w"}
        b = benchlib.Bench(a, board, HOST, benchlib.catalog(mods.values()),
                           connect=lambda: FakeSsh(shell))
        b.sftp = lambda: FakeSftp(shell)
        b.board_label = "Pico 2 W + Adalogger"
        b.open()
        b.read_image()
        b.tmp = tmp
        b.data = benchlib.make_data(tmp, a.size, a.text, a.files, a.small)
        benchlib.upload(b)
        os.environ.pop("SOS_CONSOLE_PASSWORD", None)        # fs.sdtest: left out, with a reason
        for g in ("sftp", "fs", "unpack", "hash", "pipes", "dir"):
            benchlib.run_group(b, mods[g])
        benchlib.run_group(b, mods["system"], mods["system"].finish)

        want = {f[0] for g in ("sftp", "fs", "unpack", "hash", "pipes", "dir") for f in mods[g].FIGURES}
        want -= {"fs.sdtest.write", "fs.sdtest.read"}
        want |= {"end.heap", "end.stack"}
        check(not b.failed, f"failed on the fake board: {b.failed}")
        check(want <= set(b.results), f"no figure for: {sorted(want - set(b.results))}")
        check(set(b.skipped) == {"fs.sdtest.write", "fs.sdtest.read", "image.size"},
              f"skipped: {b.skipped}")
        check(len(b.results["dir.create"]["samples"]) == 2, "dir.create: not --repeat samples")
        check(b.results["end.heap"]["value"] == 88208, "end.heap isn't mem's `in use`")
        check(sorted(os.listdir(os.path.join(card, "bench"))) == sorted(benchlib.DATA_FILES),
              f"left in /bench: {sorted(os.listdir(os.path.join(card, 'bench')))}")

        # `sh` runs a file marked to run (permissions.md §3, §4), whoever logged in, wherever it
        # is: the bench marks each script once before its first run, and a second run asks no
        # second mark.
        sh2 = Shell(card)
        with open(sh2.p("/bench/probe.sh"), "w") as f:
            f.write("echo probed\n")
        b2 = benchlib.Bench(a, board, HOST, benchlib.catalog(mods.values()),
                            connect=lambda s=sh2: FakeSsh(s))
        b2.open()
        for _ in range(2):
            secs, out = b2.script("/bench/probe.sh", 20)
            check("sh: " not in out, f"script not run: {out!r}")
        check(sh2.marked == {"/bench/probe.sh"}, f"marked: {sh2.marked}")
        os.unlink(sh2.p("/bench/probe.sh"))
        b2.close()

        # Every prompt ends a command: an ordinary login's, root's (and the console's), users.md
        # decision 12, with the longest names, and those of older images.
        for prompt in ("alice@sos> ", "root@sos# ", "a" * 16 + "@" + "B" * 32 + "> ", "sos> ", "sos# "):
            ch = FakeSsh(shell, prompt)
            ch.login()
            out = ch.run("version")
            check(out == "" or "unknown command" in out or out.strip() != "",
                  f"a command gave nothing at the {prompt!r} prompt")
            check(boardio.ends_with_prompt("x\n" + prompt) and not boardio.ends_with_prompt("x\nsos"),
                  f"the {prompt!r} prompt isn't known")
            ch.close()
        # `sd test` is console only, so only its lines are read here: the firmware's words.
        said = ("test file dated 2026-12-07 17:54 PST\n"
                "write 4096 KB: 3798 ms (1078 KB/s), slowest 4 KB write 9 ms\n"
                "read  4096 KB: 4227 ms (968 KB/s), data {}")
        check(mods["fs"].sd_test_rates(said.format("verified")) == (1078, 968),
              "sd test's rates aren't read")
        for wrong, why in ((said.format("MISMATCH"), "sd test: the data read back differs"),
                           ("sd test: out of memory", "sd test: no write and read lines")):
            try:
                mods["fs"].sd_test_rates(wrong)
                check(False, f"sd test: no failure for {wrong[-20:]!r}")
            except benchlib.Failed as e:
                check(e.reason == why, f"sd test: {e.reason!r}, not {why!r}")

        # A wrong answer fails the benchmark: a file that isn't the one uploaded.
        with open(shell.p("/bench/rand.bin"), "ab") as f:
            f.write(b"x")
        for f in mods["hash"].FIGURES:              # a group runs once in a run: start it over
            del b.results[f[0]]
        benchlib.run_group(b, mods["hash"])
        check(b.failed.get("hash.sha256") == "sha256sum: wrong hash" and
              "hash.sha256" not in b.results,
              f"a wrong hash wasn't a failure: {b.failed.get('hash.sha256')!r}")

        # What is kept names neither the board nor its network, whatever a reason quoted.
        b.fail(["net.ping"], f"ssh -T {HOST} timed out; {NAME} ({SERIAL}) at 192.168.1.89:22")
        b.skip(["net.fetch.http.pipe"], f"can't reach http://10.0.0.7:8080 from {HOST}")
        b.keep_out("<mail account>", "imap.example.org", "someone@example.org")
        b.skip(["mail.check"], "imap.example.org refused someone@example.org")
        doc = benchlib.document(b, "v9.9.9", "2026-12-07 10:00 UTC", 754, ["sftp"])
        kept = json.dumps(doc) + benchlib.report_text(doc, b.figures) + \
            benchlib.compare_text(doc, doc, b.figures, 5, True)
        check(b.skipped["mail.check"] == "<mail account> refused <mail account>",
              f"keep_out: {b.skipped['mail.check']!r}")
        for secret in (SERIAL, HOST, NAME, "192.168.1.89", "10.0.0.7", "example.org",
                       "0123456789ab  ",
                       "2026-12-07 10:00 UTC  f0"):
            check(secret not in kept, f"the result files hold {secret!r}")
        check(doc["board"] == {"name": "Pico 2 W + Adalogger", "card": None},
              f"board: {doc['board']}")
        check("it took 13 min" in benchlib.report_text(doc, b.figures), "no run time in minutes")
        check("| sftp | " in benchlib.report_text(doc, b.figures), "no time per group")
        b.close()

    for f in failures:
        print(f"FAIL: {f}")
    if not failures:
        print("ok")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
