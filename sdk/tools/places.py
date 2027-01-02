#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""places.py <compiler's directory>: do mail, irc or cc run slowly because of where the loader puts them? Code, data and stack
that lie at the same place of the cache push each other out, and a program can take twice its time by that alone. For programs in
two parts the loader begins code and data at the same place of each 8 KB every time, so it can be known beforehand: tests of mail
and irc, and cc compiling Tetris, run in the emulator ($PYTHON has the `unicorn` package, 2.1), and a model of the cache looks at each
place the stack can have on a board. Says for each program how much longer all its runs take there than at the best place, out of
these and 64 others for data and stack. Ends with 3 if that is over 20 %, with 1 if it couldn't measure. It works on copies of
the sources in a directory of its own, and takes one to two minutes.

What it can't see: a program compiled on a board, any other program of ours, and what the tests don't do; SOS's own code and
the other core, which use the same cache; code against code, as both move together here; where
the shared C library's code lies on a board: here it moves with the stack. The times are estimates: 9 ns for each line of
the cache in use and 400 ns for each that has to be fetched, set by one program on a Pico Plus 2 W.

run.py calls watch() when PLACES names a file, which gets a line for each run."""
import atexit
import ctypes as C
import json
import os
import random
import shutil
import subprocess
import sys
import tempfile

START = 4032                            # of each 8 KB: code, and the arena with the data (CORE1_ARENA_AT)
LIMIT = 20                              # percent
LEAST = 300000                          # lines in use: a shorter run says nothing
# Where data and stack are, as bytes further than the code's place. First what a board can have: the data at 0; the stack's top
# in either half, as the arena's size is a multiple of 4096, lower by 0 to 224 bytes for the user's name, home, zone and directory.
BOARD = [(0, half - env) for half in (0, 4096) for env in range(0, 256, 32)]
_R = random.Random(1)
OTHERS = [(_R.randrange(256) * 32, _R.randrange(256) * 32) for _ in range(64)]

MODEL = r"""
// 16 KB, two ways, lines of 8 bytes, the older one of a set goes. The lines are recorded once, and played at each place.
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
static uint32_t *line, prev, data, stack;
static uint64_t n, room, most;
uint64_t touches;
int full;
void begin(uint32_t data_at, uint32_t stack_at, uint64_t limit) { data = data_at, stack = stack_at, most = limit; }
static void touch(uint32_t at, uint32_t len) {
    if (!len || full) return;
    uint32_t part = at < data ? 0 : at < stack ? 1u << 30 : 2u << 30;
    for (uint32_t l = at >> 3; l <= (at + len - 1) >> 3; l++) {
        uint32_t v = part | (l & 0x3fffffff);
        touches++;
        if ((v == prev && n) || n >= most) continue;
        if (n == room) {
            uint32_t *more = realloc(line, (room = room ? room * 2 : 1 << 20) * sizeof *line);
            if (!more) { full = 1; return; }
            line = more;
        }
        line[n++] = prev = v;
    }
}
// for unicorn: a piece of code that runs, and a load or store
void block(void *uc, uint64_t at, uint32_t len, void *user) { touch(at, len); }
void memory(void *uc, int kind, uint64_t at, int len, int64_t value, void *user) { touch(at, len); }
// misses, with code, data and stack moved by so many bytes, multiples of 8
uint64_t play(uint32_t code, uint32_t to_data, uint32_t to_stack) {
    static uint32_t tag[1024][2];
    static uint8_t last[1024];
    const uint32_t move[3] = { code >> 3, to_data >> 3, to_stack >> 3 };
    uint64_t misses = 0;
    memset(tag, 0xff, sizeof tag);
    memset(last, 0, sizeof last);
    for (uint64_t i = 0; i < n; i++) {
        uint32_t part = line[i] >> 30, l = (line[i] + move[part]) & 0x3fffffff, set = l & 1023;
        l |= part << 30;
        if (tag[set][0] == l) last[set] = 0;
        else if (tag[set][1] == l) last[set] = 1;
        else { int way = !last[set]; misses++; tag[set][way] = l; last[set] = way; }
    }
    return misses;
}
"""


CC = r'''set -euo pipefail
set -- "$(cd "$1" && pwd)" "$2"
"$1/tools/libc.sh" "$2"
"$1/tools/build-self.sh" "$2"
root=$(mktemp -d)
trap 'rm -rf "$root"' EXIT
mkdir -p "$root/var/lib" "$root/w"
[ ! -e "$1/out/card/var/lib" ] || cp "$1"/out/card/var/lib/* "$root/var/lib/"
export LIBS=$root/var/lib
cp -R "$1/out/card/var/cc" "$1/out/card/var/include" "$root/var/"
cp "$1"/../apps/tetris/*.[ch] "$root/w/"
cd "$root"
for c in rules tetris; do MEM=4194304 "$PYTHON" "$1/tools/run.py" "$1/.." . "$1/out/cc" -c "w/$c.c" -o "w/$c.o"; done
MEM=4194304 "$PYTHON" "$1/tools/run.py" "$1/.." . "$1/out/cc" w/rules.o w/tetris.o -o w/tetris
'''


def model():
    with tempfile.TemporaryDirectory(prefix="sos-places-") as d:    # a library stays loaded without its file
        with open(f"{d}/model.c", "w") as f:
            f.write(MODEL)
        subprocess.run(["gcc", "-std=gnu11", "-O2", "-shared", "-fPIC", f"{d}/model.c", "-o", f"{d}/model.so"], check=True)
        lib = C.CDLL(f"{d}/model.so")
    lib.begin.argtypes = [C.c_uint32, C.c_uint32, C.c_uint64]
    lib.play.argtypes = [C.c_uint32] * 3
    lib.play.restype = C.c_uint64
    return lib


def watch(program, base, name, args):
    """From run.py: the program's code begins at 'base', its arguments and environment take 'args' bytes above the stack's top."""
    from unicorn import UC_HOOK_BLOCK, UC_HOOK_MEM_READ, UC_HOOK_MEM_WRITE, UcError
    from unicorn.unicorn_py3.unicorn import uclib
    lib = model()
    lib.begin(program.data, program.low, 40_000_000)
    # The model itself is called, with no Python between: a tenth of the time.
    for kinds, call in ((UC_HOOK_BLOCK, lib.block), (UC_HOOK_MEM_READ | UC_HOOK_MEM_WRITE, lib.memory)):
        why = uclib.uc_hook_add(program.uc._uch, C.byref(C.c_size_t()), kinds, C.cast(call, C.c_void_p), None, 1, 0)
        if why:
            raise UcError(why)

    def end():
        touches = C.c_uint64.in_dll(lib, "touches").value
        if C.c_int.in_dll(lib, "full").value:
            print("places: no memory left for the recording", file=sys.stderr)
        elif touches >= LEAST:
            to = lambda want, at: (want - at) % 8192
            misses = [lib.play(to(START, base), to(START + d, program.data), to(START + s - args, program.top)) for d, s in BOARD + OTHERS]
            with open(os.environ["PLACES"], "a") as f:
                f.write(json.dumps({"program": name, "lines": touches, "misses": misses}) + "\n")
    atexit.register(end)


def judge(rows):
    """{program: (runs, percent over the best place at each of BOARD, the most of these for a single run)}"""
    def over(times):
        return [100 * (t / min(times) - 1) for t in times[:len(BOARD)]]
    runs = {}
    for r in rows:
        runs.setdefault(r["program"], []).append([9 * r["lines"] + 400 * m for m in r["misses"]])
    return {p: (len(all), over([sum(x) for x in zip(*all)]), max(max(over(times)) for times in all)) for p, all in runs.items()}


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    sdk = os.path.dirname(os.path.dirname(os.path.realpath(__file__)))
    tcc = os.path.realpath(sys.argv[1])
    if os.environ.get("SOS_CC_FORM", "two") != "two":
        sys.exit("places.py: only for programs in two parts")
    python = os.environ.get("PYTHON") or sys.executable
    if subprocess.run([python, "-c", "import unicorn"], capture_output=True).returncode:
        sys.exit(f"places.py: {python} has no package `unicorn`: PYTHON names one that has")
    with tempfile.TemporaryDirectory(prefix="sos-places-") as d:
        log = f"{d}/log"
        env = {**os.environ, "PLACES": log, "PYTHON": python}
        if "SOS_ZLIB" not in env and os.path.exists(f"{sdk}/../.git"):      # the copies aren't checkouts: compress.sh can't ask git there
            deps = f"{sdk}/../tools/deps.sh"
            pins = subprocess.run([deps, "pins"], capture_output=True, text=True, check=True).stdout
            commit = next(line.split()[1] for line in pins.splitlines() if line.split()[0] == "zlib")
            env["SOS_ZLIB"] = subprocess.run([deps, "copy", d, "zlib", commit], capture_output=True, text=True, check=True).stdout.strip()
        jobs = []
        for n, command in (("mail", ["apps/mail/tests/write.sh", tcc]), ("irc", ["apps/irc/tests/test.sh", tcc]),
                           ("cc", ["bash", "-c", CC, "cc", "sdk", tcc])):
            for part in ("apps", "sdk", "src"):     # each test builds the library anew, in sdk/out
                shutil.copytree(f"{sdk}/../{part}", f"{d}/{n}/{part}", ignore=shutil.ignore_patterns("out", "__pycache__"), symlinks=True)
            shutil.copy(f"{sdk}/../LICENSE", f"{d}/{n}")
            with open(f"{d}/{n}.txt", "w") as said:
                jobs.append((n, subprocess.Popen(["timeout", "-k", "5", "400", *command], cwd=f"{d}/{n}", env=env, stdin=subprocess.DEVNULL, stdout=said, stderr=subprocess.STDOUT)))
        failed = [n for n, p in jobs if p.wait()]
        for n in failed:
            with open(f"{d}/{n}.txt", errors="replace") as f:
                print(f"the tests of {n} failed:\n" + "".join(f.readlines()[-8:]))
        rows = [json.loads(line) for line in open(log)] if os.path.exists(log) else []
    bad = False
    for program, (n, over, run) in sorted(judge(rows).items()):
        high = [x for x in over if x > LIMIT]
        bad = bad or bool(high)
        print(f"{program}: +{min(over):.0f} to +{max(over):.0f} % over its best place, {n} runs, a single one up to +{run:.0f} %" + (f"; over {LIMIT} % at {len(high)} of {len(over)} places" if high else ""))
    missing = [n for n, _ in jobs if not any(r["program"].startswith(n) for r in rows)]
    if missing:
        print("nothing measured of: " + ", ".join(missing))
    if bad:
        print("Linked in another order, a program's files lie elsewhere: change the order in its build script, and run this again.")
    sys.exit(1 if failed or missing else 3 if bad else 0)


if __name__ == "__main__":
    main()
