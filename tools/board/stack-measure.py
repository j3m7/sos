#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
#
# Core 0's stack peak per scenario, under network load (issue #918, its measurement plan of
# 2026-12-05): interrupt work (lwIP and the Wi-Fi driver) runs on the same 8 KB stack as the
# shell, and the deep command chains were never measured together with it.
#
# Needs an image built with -DSOS_TEST_COMMANDS=ON (`mem stack reset`): Release for the numbers
# that count (`just build-in build-stack-rel -DCMAKE_BUILD_TYPE=Release -DSOS_TEST_COMMANDS=ON`),
# Debug beside them (`just build-in build-stack-dbg -DSOS_TEST_COMMANDS=ON`). For each scenario:
# its setup, then `mem stack reset` on the console, the scenario (over SSH unless it is
# console-only), and `mem` on the console, whose `stack:` line is the peak since the reset.
# Meanwhile the host keeps uploading a 4 MB file to the card over SFTP (a bulk TCP stream into
# the board) and pings it 5 times a second with 1400-byte packets, so the interrupt path runs
# throughout.
#
#   SOS_CONSOLE_PASSWORD=... tools/board/stack-measure.py --who <name> [--board <name>]
#       [--user root] [--no-traffic] [--mail <account>] [--cert-host <host>] [--only <n>,...]
#       [--list]
#
# --no-traffic runs the scenarios with no uploads and no pings beside them: a scenario's floor
# is the minimum of 5 such runs (docs/development.md, "Measure the worst case").
#
# --user is the SSH user the scenarios, the scratch directory (/stack918) and the uploads run
# as: it must be one who may write in /, so root. With an ordinary user the run stops at its
# setup.
#
# --mail names a mail account already on the board, its INBOX synced, whose message 1 the test
# account sent itself (tools/board/mail-test.py's runs leave such messages): the send scenario
# writes a reply's draft and sends it, to the test account itself.
# Without --mail the mail scenarios are skipped. --cert-host names a host whose chain has RSA-4096
# keys (www.microsoft.com), for `tls roots add` (answered "no": never added). Prints one
# line per scenario and a table at the end; exits 1 when a scenario fails to run (its peak is not
# reported then).

import argparse
import os
import re
import subprocess
import sys
import tempfile
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import boardio  # noqa: E402

THRESHOLD = 5 * 1024        # #918, the user's decision of 2026-12-05: 5 KB in Release
TMP = "/stack918"           # scratch on the card, removed at the end
MAN = "/sys/man"            # CARD_MAN_DIR: the man pages, about 74 small files


class Scenario:
    """One measurement. prep(ctx) runs before the reset and returns the command lines (else
    `lines` are used); post(ctx, output) runs after the peak is read, to clean up. A line may be
    (command, question regex, answer): the command asks a question, which gets that answer. A
    number is a wait of that many seconds, taken here on the host while the traffic goes on
    (SOS has no `sleep` command, #1082): nothing is sent to the board."""

    def __init__(self, name, lines=None, where="ssh", needs=None, keys=None, timeout=120,
                 expect=None, prep=None, post=None, card_quiet=False):
        self.name = name
        self.lines = lines or []
        self.where = where          # "ssh" or "console"
        self.needs = needs          # "mail" or "cert_host": skipped without that option
        self.keys = keys            # keys typed after the last line (Ctrl-Q leaves the editor)
        self.timeout = timeout
        self.expect = expect        # a regex the output must hold, or None
        self.prep = prep
        self.post = post
        # It unmounts the card (the mount after it is the one measured): the SFTP uploads, which
        # keep a file open on the card, pause from before its setup until its peak is read.
        self.card_quiet = card_quiet


class Ctx:
    def __init__(self, a, con, ssh):
        self.a, self.con, self.ssh = a, con, ssh
        self.state = {}


def prep_unmount(c):
    """The card's whole mount, measured from the console: init, the encrypted card's key, the
    volume. Not a command that mounts the card inside it (`mail reply` and the like): after
    `sd unmount` every command refuses to mount until `sd mount` (#766), and the boot mounts the
    card, so only a card taken out or failing gets there. That chain is estimated, not measured."""
    out = boardio.clean(c.con.run("sd unmount", timeout=30))
    if "unmount" not in out:
        raise boardio.Error("sd unmount: " + out.strip())
    return ["sd mount"]


def prep_send(c):
    """A reply's draft to send: to the test account itself (see the header)."""
    out = boardio.clean(c.ssh.run(f"mail reply {c.a.mail} 1", timeout=60, keys="\x11"))
    m = re.search(r"send it with: mail send (\S+) (\S+)", out)
    if not m:
        raise boardio.Error("mail reply wrote no draft: " + out.strip()[-300:])
    return [f"mail send {m.group(1)} {m.group(2)}"]


def prep_cron(c):
    # cron's configuration changes only on the console
    out = boardio.clean(c.con.run(f"cron add every 24h -- tar tf {TMP}/t.tar", timeout=20))
    m = re.search(r"cron: entry (\d+) added", out)
    if not m:
        raise boardio.Error("cron add: " + out.strip())
    c.state["cron"] = m.group(1)
    return [f"cron run {m.group(1)}", 15]      # the task runs for a while: wait here


def post_cron(c, out):
    if "cron" in c.state:
        c.con.run(f"cron del {c.state.pop('cron')}", timeout=20)


def prep_roots(c):
    c.state["roots"] = boardio.clean(c.con.run("tls roots", timeout=20)).strip()
    # Answered "no": not added, and the pending root is dropped (certadd.c on_answer)
    return [(f"tls roots add {c.a.cert_host}", r"Type 'yes': $", "no")]


def post_roots(c, out):
    """`tls roots` as before: the root was only pending, and declined (never approved)."""
    after = boardio.clean(c.con.run("tls roots", timeout=20)).strip()
    same = after == c.state.pop("roots", None)
    print(f"   tls roots {'unchanged' if same else 'CHANGED: ' + after!r}")
    if not same:
        raise boardio.Error("tls roots changed")


def prep_nested(c, depth=4):
    """Shell scripts calling each other `depth` deep, the last listing a tarball."""
    c.ssh.run(f"mkdir {TMP}/nest", timeout=20)
    for i in range(depth):
        body = f"sh {TMP}/nest/s{i + 1}.sh" if i + 1 < depth else f"tar tf {TMP}/t.tar"
        c.ssh.run(f"echo '{body}' > {TMP}/nest/s{i}.sh", timeout=20)
    return [f"sh {TMP}/nest/s0.sh"]


SCENARIOS = [
    Scenario("idle, traffic only (the baseline)", [20], timeout=40),
    Scenario("sd mount after sd unmount (the card's whole mount)", where="console",
             prep=prep_unmount, expect=r"(?m)^volume: +ext4,", card_quiet=True),
    Scenario("mail send of a reply (\\Answered on the original)", needs="mail", prep=prep_send,
             expect=r"mail send: sent to 1 recipient"),
    Scenario("mail check (a TLS login)", needs="mail", timeout=90,
             prep=lambda c: [f"mail check {c.a.mail}"]),
    Scenario("mail sync", needs="mail", timeout=180, prep=lambda c: [f"mail sync {c.a.mail}"]),
    Scenario("tls roots add, an RSA-4096 chain (pending, then declined)", where="console",
             needs="cert_host", timeout=90, prep=prep_roots, post=post_roots,
             expect=r"not added"),
    Scenario("Lua sos.http.get",
             ["lua -e 'local r, e = sos.http.get(\"https://letsencrypt.org/robots.txt\") "
              "print(r and r.status or e)'"],
             timeout=90, expect=r"\b(200|301|302)\b"),
    Scenario("tar czf and tar cf of the man pages",
             [f"tar czf {TMP}/m.tgz {MAN}", f"tar cf {TMP}/t2.tar {MAN}"], timeout=180),
    Scenario("timectl zone install (download)", ["timectl zone install"], timeout=120,
             expect=r"timectl zone install: tzdata"),
    Scenario("scripts nested 4 deep", timeout=120, prep=prep_nested),
    Scenario("cron run", where="console", timeout=60, prep=prep_cron, post=post_cron),
]


def peak(con):
    out = boardio.clean(con.run("mem", timeout=20))
    m = re.search(r"^stack: (\d+) peak of (\d+) bytes", out, re.M)
    if not m:
        raise boardio.Error(f"no stack line in mem's output: {out!r}")
    return int(m.group(1)), int(m.group(2))


def reset(con):
    out = boardio.clean(con.run("mem stack reset", timeout=20))
    if "counting again from" not in out:
        raise boardio.Error("`mem stack reset` refused: is this a SOS_TEST_COMMANDS image? "
                            + out.strip())


class Traffic:
    """Until stop(): SFTP uploads of a 4 MB file to the card, one after another, and pings 5
    times a second with 1400-byte packets. pause() holds the uploads (the current one finishes
    first) while the pings go on; resume() starts them again."""

    def __init__(self, host, local, user=None):
        self.host, self.local = (f"{user}@{host}" if user else host), local
        self.stop_ev = threading.Event()
        self.go = threading.Event()
        self.go.set()
        self.idle = threading.Event()       # set while no upload runs
        self.ping = subprocess.Popen(["ping", "-q", "-i", "0.2", "-s", "1400", host],
                                     stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        self.uploads = self.failures = 0
        self.thread = threading.Thread(target=self._bulk, daemon=True)
        self.thread.start()

    def _bulk(self):
        while not self.stop_ev.is_set():
            self.idle.set()
            if not self.go.wait(timeout=1):
                continue
            if self.stop_ev.is_set():
                break
            self.idle.clear()
            try:
                p = subprocess.run(["sftp", "-q", "-o", "BatchMode=yes", "-b", "-", self.host],
                                   input=f"put {self.local} {TMP}/bulk.bin\n", text=True,
                                   capture_output=True, timeout=300)
                ok = p.returncode == 0
            except subprocess.TimeoutExpired:
                ok = False
            if ok:
                self.uploads += 1
            else:
                self.failures += 1
                time.sleep(2)
        self.idle.set()

    def pause(self):
        self.go.clear()
        if not self.idle.wait(timeout=320):
            raise boardio.Error("the SFTP upload in progress didn't finish in 320 s")

    def resume(self):
        self.go.set()

    def stop(self):
        self.stop_ev.set()
        self.go.set()
        self.ping.terminate()
        self.thread.join(timeout=320)


class NoTraffic:
    """--no-traffic: nothing runs beside the scenarios, for a scenario's floor (its own deepest
    path, docs/development.md: the minimum of 5 such runs)."""
    uploads = failures = 0

    def pause(self):
        pass

    def resume(self):
        pass

    def stop(self):
        pass


def main():
    p = argparse.ArgumentParser(description="core 0's stack peak per scenario (#918)")
    p.add_argument("--who", required=True)
    p.add_argument("--board")
    p.add_argument("--user", help="SSH user for the scenarios, the scratch directory and the "
                   "uploads: one who may write in / (root). Default: ssh's own choice")
    p.add_argument("--no-traffic", action="store_true",
                   help="no uploads and no pings beside the scenarios: a run for the floors")
    p.add_argument("--trace-dir", help="on a -DSOS_STACK_TRACE=ON image: save `mem stack trace` "
                   "after each scenario as <dir>/<scenario>-<run>.txt, for tools/stack-attrib.py")
    p.add_argument("--mail")
    p.add_argument("--cert-host")
    p.add_argument("--only", help="comma-separated scenario numbers (from --list)")
    p.add_argument("--list", action="store_true")
    a = p.parse_args()
    if a.list:
        for i, s in enumerate(SCENARIOS, 1):
            needs = f", needs --{s.needs.replace('_', '-')}" if s.needs else ""
            print(f"{i:2}  {s.name}  ({s.where}{needs})")
        return 0
    password = os.environ.get("SOS_CONSOLE_PASSWORD")
    if not password:
        print("stack-measure: set SOS_CONSOLE_PASSWORD", file=sys.stderr)
        return 2
    board, host, why = boardio.pick_target(a.board)
    if not why and not board:
        why = "no board: name one with --board (boards.conf)"
    if not why:
        why = boardio.slot_holder_check(a.who, board["name"])
    port = boardio.console_port(board) if not why else None
    if not why and not port:
        why = f"no console port for {board['name']} (its serial in boards.conf)"
    if why:
        print(f"stack-measure: {why}", file=sys.stderr)
        return 2
    only = {int(x) for x in a.only.split(",")} if a.only else None

    con = boardio.Console(port, password)
    con.login()
    version = boardio.clean(con.run("version", timeout=10)).strip().splitlines()
    print("stack-measure:", version[0] if version else "?")
    reset(con)          # refuses early on an image without the test commands
    ssh = boardio.Ssh(host, a.user)
    ssh.login()
    # The setup must have worked, or the scenarios below measure commands that fail at once.
    out = boardio.clean(ssh.run(f"mkdir {TMP}", timeout=10)).strip()
    if not out:
        out = boardio.clean(ssh.run(f"tar cf {TMP}/t.tar {MAN}", timeout=120))  # nested, cron
        out = "" if re.search(r"\d+ files", out) else (out.strip() or "tar cf said nothing")
    if out:
        print(f"stack-measure: the scratch directory {TMP} can't be set up as this SSH user "
              f"(--user root): {out.splitlines()[-1]}", file=sys.stderr)
        ssh.close()
        con.close()
        return 2
    work = tempfile.mkdtemp(prefix="stack918-")
    bulk = os.path.join(work, "bulk.bin")
    with open(bulk, "wb") as f:
        f.write(os.urandom(4 << 20))
    traffic = NoTraffic() if a.no_traffic else Traffic(host, bulk, a.user)
    time.sleep(5)
    ctx = Ctx(a, con, ssh)
    results, failed = [], 0
    try:
        for i, s in enumerate(SCENARIOS, 1):
            if only and i not in only:
                continue
            if s.needs and not getattr(a, s.needs):
                print(f"{i:2} {s.name}: skipped (needs --{s.needs.replace('_', '-')})")
                continue
            ch = con if s.where == "console" else ssh
            out = ""
            paused = False
            try:
                if s.card_quiet:
                    t0 = time.monotonic()
                    traffic.pause()
                    paused = True
                    print(f"{i:2} traffic: SFTP uploads paused (after {time.monotonic() - t0:.0f} s"
                          " for the one in progress); the pings go on")
                lines = s.prep(ctx) if s.prep else s.lines
                reset(con)
                for n, line in enumerate(lines):
                    keys = s.keys if n == len(lines) - 1 else None
                    if isinstance(line, (int, float)):      # a wait on the host, under traffic
                        time.sleep(line)
                        continue
                    if isinstance(line, tuple):     # a command that asks: (line, question, answer)
                        command, question, answer = line
                        ch.drain(quiet=0.2, limit=2.0)
                        ch.write(command + "\r")
                        out += ch.wait_for(question, s.timeout)
                        out += ch.run(answer, timeout=s.timeout)
                    else:
                        out += ch.run(line, timeout=s.timeout, keys=keys)
                got, size = peak(con)
                if a.trace_dir:             # a SOS_STACK_TRACE image: the chains at that peak
                    n = 1
                    while os.path.exists(os.path.join(a.trace_dir, f"{i}-{n}.txt")):
                        n += 1
                    with open(os.path.join(a.trace_dir, f"{i}-{n}.txt"), "w") as f:
                        f.write(boardio.clean(con.run("mem stack trace", timeout=30)))
            except boardio.Error as e:
                print(f"{i:2} {s.name}: FAILED to run: {e}")
                failed += 1
                ch.write("\x03")
                ch.drain()
                continue
            finally:
                if s.post:
                    s.post(ctx, boardio.clean(out))
                if paused:
                    traffic.resume()
                    print(f"{i:2} traffic: SFTP uploads resumed")
            if s.expect and not re.search(s.expect, boardio.clean(out)):
                print(f"{i:2} {s.name}: FAILED: no {s.expect!r} in its output")
                print("   " + boardio.clean(out)[-400:].replace("\n", "\n   "))
                failed += 1
                continue
            mark = "  AT OR OVER 5 KB" if got >= THRESHOLD else ""
            print(f"{i:2} {s.name}: {got} of {size} bytes{mark}")
            results.append((s.name, got))
    finally:
        traffic.stop()
        if a.no_traffic:
            print("traffic: none (--no-traffic)")
        else:
            print(f"traffic: {traffic.uploads} uploads of 4 MB over SFTP meanwhile"
                  f"{f', {traffic.failures} failed' if traffic.failures else ''}")
        os.unlink(bulk)
        os.rmdir(work)
        con.run("sd mount", timeout=30)         # in case a scenario left the card unmounted
        ssh.run(f"rm -r {TMP}", timeout=60)
        ssh.close()
        con.close()
    print()
    print("| Scenario | Peak (bytes) |")
    print("|---|---|")
    for name, got in results:
        print(f"| {name} | {got} |")
    worst = max((g for _, g in results), default=0)
    print(f"\nworst: {worst} bytes; the threshold is {THRESHOLD} (5 KB) in Release")
    if not a.no_traffic and not traffic.uploads:
        print("stack-measure: no upload over SFTP succeeded: the peaks above were measured "
              "without the bulk stream and don't count", file=sys.stderr)
        return 1
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
