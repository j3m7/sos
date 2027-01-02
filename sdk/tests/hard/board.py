# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""The part of hard-cases.py that runs on a board, and the comparison of two runs."""
import json
import os
import re
import subprocess
import sys
import threading
import time
from pathlib import Path

SOS = Path(__file__).resolve().parents[3]
HOME = "hard"                               # the directory in the user's home; removed at the end
ENDLESS = 45                                # seconds: a program that holds cases takes two or three; it ends with its connection
FLASHED = 2                                 # how many of the programs root installs, for flash: each copy is some 300 KB of it


def compare(one, two):
    """What differs between two runs. 0: nothing in the results."""
    def read(d):
        return json.loads((Path(d) / "run.json").read_text()), dict(x.split("\t", 1) for x in (Path(d) / "results.txt").read_text().splitlines())
    (a, x), (b, y) = read(one), read(two)
    for k in sorted(set(a) | set(b)):
        if a.get(k) != b.get(k):
            print(f"{k}: {a.get(k)} | {b.get(k)}")
    differ = [n for n in x if n in y and x[n] != y[n]]
    for n in differ:
        print(f"{n}: {x[n]} | {y[n]}")
    for d, p, q in ((one, x, y), (two, y, x)):
        only = [n for n in p if n not in q]
        if only:
            print(f"only in {d}: {len(only)}, {' '.join(only[:8])}")
    print(f"{len(set(x) & set(y))} results in both, {len(differ)} differ")
    return bool(differ)


class Board:
    def __init__(self, a):
        sys.path.insert(0, str(SOS / "tools/board"))
        import boardio
        from soaklib import KEYS
        board, self.host, why = boardio.pick_target(a.board)
        why = why or boardio.slot_holder_check(a.who, board["name"])
        if why:
            sys.exit(why)
        self.user, self.keys = a.user, {u: [os.path.expanduser(x) for x in k] for u, k in KEYS.items()}

    def to(self, root):
        u = "root" if root else self.user
        return ["-o", "BatchMode=yes", "-o", "ConnectTimeout=10", *self.keys.get(u, [])], f"{u}@{self.host}"

    def ex(self, line, root=False, limit=180):
        """(output, status); 255 if the connection didn't come or broke."""
        o, to = self.to(root)
        try:
            p = subprocess.run(["ssh", *o, to, line], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace", timeout=limit)
            return p.stdout, p.returncode
        except subprocess.TimeoutExpired as e:
            return (e.stdout or b"").decode(errors="replace"), 124

    def sftp(self, lines, root=False):
        o, to = self.to(root)
        p = subprocess.run(["sftp", *o, "-b", "-", to], input="\n".join(map(str, lines)) + "\n", capture_output=True, text=True, timeout=900)
        if p.returncode:
            raise RuntimeError("sftp: " + p.stderr[-300:])

    def up(self):
        """Seconds since the board's start; waits for it if it is away."""
        for _ in range(40):
            out, rc = self.ex("uptime", limit=20)
            m = re.search(r"up (\d+)d (\d+):(\d+):(\d+)", out)
            if not rc and m:
                return ((int(m[1]) * 24 + int(m[2])) * 60 + int(m[3])) * 60 + int(m[4])
            time.sleep(4)
        sys.exit("the board doesn't answer")


def board(w, a, verdict, through):
    plan = json.loads((w.dir / "plan.json").read_text())
    if "emulated" not in plan:
        sys.exit("first 'emulate'")
    b = Board(a)
    out, rc = b.ex("version")
    if rc:
        sys.exit(f"version: {out}")
    run = Path(a.run) if a.run else w.dir / time.strftime("run-%Y-%m-%d-%H%M%S")
    run.mkdir(parents=True, exist_ok=True)
    results, log = run / "results.txt", open(run / "log.txt", "a")
    done = {x.split("\t")[0] for x in results.read_text().splitlines()} if results.exists() else set()
    began, up = time.monotonic(), [b.up(), time.monotonic()]

    def say(*x):
        s = time.strftime("%H:%M:%S ") + " ".join(map(str, x))
        print(s, flush=True)
        print(s, file=log, flush=True)

    meta = {k: plan[k] for k in ("sos", "compiler", "cc", "libc")} | {
        "version": [x for x in out.splitlines() if not x.startswith("board: serial")], "clocks": b.ex("clocks")[0].splitlines(),
        "cases": len(plan["want"]), "not compiled": sorted(plan["not compiled"]), "wrong in the emulator": [n for n, _ in plan["emulated"]["wrong"]]}
    if a.image:
        meta["image"] = subprocess.run(["sha256sum", a.image], capture_output=True, text=True, check=True).stdout.split()[0]
    if (run / "run.json").exists():
        old = json.loads((run / "run.json").read_text())
        for k in ("compiler", "cc", "libc", "version"):
            if old[k] != meta[k]:
                sys.exit(f"{run} is of another {k}")
    (run / "run.json").write_text(json.dumps(meta, indent=1) + "\n")
    there = b.ex("sha256sum /var/lib/libc.so.1")[0].split()
    if not there or there[0] != plan["libc"]:
        sys.exit("the board's /var/lib/libc.so.1 isn't the one of this tree: install that package first")
    if b.ex(f"ls {HOME}")[1] == 0 and not a.run:
        sys.exit(f"~/{HOME} is there already")

    def late():
        return time.monotonic() - began > a.minutes * 60

    def write(key, why):
        with open(results, "a") as f:
            print(key, why or "right", sep="\t", file=f)
        done.add(key)
        if why:
            say("WRONG", key, why)

    def still_up():
        """Says so if the board started again meanwhile."""
        now = b.up()
        if now < up[0] + time.monotonic() - up[1] - 20:
            say("THE BOARD STARTED AGAIN")
            up[:] = [now, time.monotonic()]
            return False
        return True

    def program(part, k, command, root_file=False):
        names = plan["groups"][k]
        at = next((i for i, n in enumerate(names) if f"{part} {n}" not in done), len(names))
        if at == len(names):
            return
        t = time.monotonic()

        def ask(i):
            for again in (1, 0):
                text, rc = b.ex(f"{command} {i + at}", limit=ENDLESS)
                if rc != 255 or "begins" in text or not again:
                    break
                time.sleep(3)
            if rc:
                text += "" if still_up() else "\n(the board started again)"
            return re.sub(r"(?m)^#(\d+) (begins|ends)", lambda m: f"#{int(m[1]) - at} {m[2]}", text.replace("\r", "")), f"status {rc}"
        for n, text, rc in through(f"{part}{k}", names[at:], ask):
            write(f"{part} {n}", verdict(plan["want"][n], (text, rc)) if text is not None else rc)
        say(f"{part}{k}: {len(names) - at} cases, {time.monotonic() - t:.1f} s")

    def compiled():
        todo = [n for n in plan["singles"] if f"cc {n}" not in done and plan["made"].get(n)]
        for i in range(0, len(todo), 8):
            if late():
                return
            names, t = todo[i:i + 8], time.monotonic()
            lines = [f"cd {HOME}"]
            for k, n in enumerate(names):
                lines += [f'-own/cc -w -heap-size={w.heap} -stack-size={w.stack} tests2/{n}.c -o tests2/{n}', f"-sha256sum tests2/{n}", f'echo "#{k} begins"',
                          f'native tests2/{n} && echo "#{k} ends, 0" || echo "#{k} ends, $?"', f"-rm tests2/{n}"]
            (run / "lines").write_text("\n".join(lines) + "\n")
            b.sftp([f"put {run}/lines {HOME}/lines", f"chmod 755 {HOME}/lines"])
            text, rc = b.ex(f"sh {HOME}/lines", limit=240)
            text = text.replace("\r", "")
            if "nothing ran" in text:
                sys.exit(f"the board's sh refuses the lines: {text[-200:]!r}")
            if rc:
                say(f"sh: status {rc}: {text[-200:]!r}")
                still_up()
            sums = dict(reversed(x.split()) for x in re.findall(r"^[0-9a-f]{64} +\S+$", text, re.M))
            for k, n in enumerate(names):
                m = re.search(rf"^#{k} begins\n(.*?)\n?#{k} ends, (\d+)$", text, re.M | re.S)
                h = sums.get(f"tests2/{n}")
                write(f"cc {n}", "no file" if not h else f"another file than in the emulator: {h[:12]}" if h != plan["made"][n] else
                      verdict({**plan["want"][n], "rc": min(plan["want"][n]["rc"], 1)}, (m[1], min(int(m[2]), 1))) if m else "no end")   # SOS's $?: it failed, no number of its own
            say(f"cc: {len(names)} compiled and run, {time.monotonic() - t:.1f} s")
        (run / "lines").unlink(missing_ok=True)

    def flash():
        ks = list(range(FLASHED))
        if all(f"flash {n}" in done for k in ks for n in plan["groups"][k]):
            return
        command = "progmem" if b.ex("progmem")[1] == 0 else "lslib"
        b.sftp([x for k in ks for x in (f"put {w.bin}/shared{k} /var/bin/hard-{k}", f"chmod 755 /var/bin/hard-{k}")], root=True)
        t, hashes, ready = time.monotonic(), {}, False

        def watched(run):
            """Runs it, and lists the programs again and again meanwhile. All lists."""
            seen, over = [], threading.Event()

            def look():
                while not over.is_set():
                    seen.append(b.ex(command)[0])
            looker = threading.Thread(target=look)
            looker.start()
            try:
                run()
            finally:
                over.set()
                looker.join()
            return seen

        def rows(seen, k):
            """(hash, in flash?) of the program in each list that has it whole. An older program of this name has another hash."""
            return [(m[1], bool(m[2])) for text in seen for m in re.finditer(rf"^ *\S+ \wB +([0-9a-f]{{8}}) +\d+ +/var/bin/hard-{k}( \(in flash\))?", text.partition("COPY IN FLASH")[0], re.M)]

        def copied(name, h, text):
            return re.search(rf"^ *\S+ \wB +{h} .*\b{re.escape(name)}$", text.partition("COPY IN FLASH")[2], re.M)

        while not ready:                    # one is copied at a time, and only while it is in memory: start again those that have no copy yet
            if time.monotonic() - t > 420 or late():
                say(f"not in flash after {time.monotonic() - t:.0f} s: {b.ex(command)[0]}")
                return
            for k in ks:
                if k not in hashes:
                    got = rows(watched(lambda: b.ex(f"hard-{k}")), k)
                    if got:
                        hashes[k] = got[-1][0]
            text = b.ex(command)[0]
            left = [k for k in ks if k not in hashes or not copied(f"hard-{k}", hashes[k], text)]
            ready = not left and "being copied" not in text
            if left and "being copied" not in text:
                b.ex(f"hard-{left[0]} 0 1")
            if not ready:
                time.sleep(4)
        say(f"in flash after {time.monotonic() - t:.0f} s: {hashes}")
        for k in ks:
            got = rows(watched(lambda: program("flash", k, f"/var/bin/hard-{k}")), k)
            good = got and all(x == (hashes[k], True) for x in got)
            write(f"flash where hard-{k} ran from", "" if good else f"not always from flash: {got[:4]}")
            say(f"hard-{k} while it ran: {len(got)} times in the list, {'always' if good else 'NOT always'} from flash")

    def chip():
        """The coprocessor itself, against the functions in software and against this PC: a sum over all results."""
        if "chip doubles" in done:
            return
        here = w.dir / "pc-doubles"
        subprocess.run(["cc", "-O2", "-w", "-fno-strict-aliasing", "-ffp-contract=off", w.tests / "thumb-dcp-test.c", "-o", here], check=True)
        want = subprocess.run([here, "500", "77"], capture_output=True, text=True).stdout.split("\n")
        t = time.monotonic()
        got, rc = b.ex(f"{HOME}/doubles 500 77", limit=300)
        last = [x for x in got.replace("\r", "").split("\n") if x][-1:]
        write("chip doubles", "" if last == [x for x in want if x][-1:] and not rc else f"status {rc}, {got[-200:]!r}")
        say(f"doubles by the chip: {last}, {time.monotonic() - t:.1f} s")

    parts = a.parts.split(",")
    try:
        say("SOS", plan["sos"][:12], "compiler", plan["compiler"][:8], "board:", meta["version"][0])
        t = time.monotonic()
        if b.ex(f"ls {HOME}")[1]:
            subprocess.run([SOS / "sdk/tools/cc.sh", w.cc, "--libc", "-w", w.tests / "thumb-dcp-test.c", "-o", w.bin / "doubles"], check=True)
            files = [(w.bin / f"{f}{k}", f"{HOME}/{f}{k}") for k, fs in enumerate(plan["forms"]) for f in fs if f in parts] + [(w.bin / "doubles", f"{HOME}/doubles")]
            lines, own = [f"mkdir {HOME}"], w.root / "var/cc"
            if "cc" in parts:
                lines += [f"mkdir {HOME}/tests2", f"mkdir {HOME}/own", f"mkdir {HOME}/own/include"]
                files += [(w.src / f"{n}.c", f"{HOME}/tests2/{n}.c") for n in plan["singles"]] + [(h, f"{HOME}/tests2/{h.name}") for h in w.src.glob("*.h")]
                files += [(SOS / "sdk/out/cc", f"{HOME}/own/cc")]
                for f in sorted(own.rglob("*")) + sorted((own.parent / "include").rglob("*")):
                    r = f.relative_to(own if own in f.parents else own.parent)
                    if r.parts[0] in ("lib", "include"):
                        lines += [f"mkdir {HOME}/own/{r}"] if f.is_dir() else []
                        files += [] if f.is_dir() else [(f, f"{HOME}/own/{r}")]
            b.sftp(lines + [f"put {x} {y}" for x, y in files] + [f"chmod 755 {y}" for x, y in files if os.access(x, os.X_OK)])
            say(f"{len(files)} files, {sum(x.stat().st_size for x, _ in files) >> 10} KB copied in {time.monotonic() - t:.0f} s")
        for part in parts:
            for k in range(len(plan["groups"])) if part in ("shared", "static") else ():
                if part in plan["forms"][k] and not late():
                    program(part, k, f"{HOME}/{part}{k}")
            if part == "cc":
                compiled()
            if part == "flash" and not late():
                flash()
        if not late():
            chip()
    finally:
        whole = not late()
        if whole:
            b.ex(f"rm -r {HOME}", limit=120)
        if "flash" in parts:
            for k in range(FLASHED):
                b.ex(f"rm /var/bin/hard-{k}", root=True)
        wrong = [x for x in results.read_text().splitlines() if not x.endswith("\tright")] if results.exists() else []
        say(f"{len(done)} results, {len(wrong)} wrong, {(time.monotonic() - began) / 60:.1f} minutes; {'' if whole else 'NOT ALL, go on with --run '}{run}")
    return bool(wrong)
