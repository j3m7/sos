#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Julio Martinez
"""run.py <SOS checkout> <directory> <program> [arguments]: a program for SOS on the PC, in an emulated
Cortex-M33 (Python's `unicorn` package), loaded by the firmware's own loader. Its files are those of
<directory>, which is its "/" and where it starts. For trying the C library, not the box: the emulator
checks no memory protection, and calls the firmware refuses may work here. A file in two parts has them
36 KB apart, further than on a board, which shows an address taken from the wrong one. With MEM_SHOW set it says at the end
how much memory was touched. With DCP set the program has the double-precision coprocessor, a model of it (dcp.py), and stderr says at the end how many of its instructions ran.
With KEYS set there is a full screen of 24 x 80 (SIZE=100x50: 50 rows of 100), and time passes only while the program waits. KEYS is what is typed, words with
a space between: a character, `space`, `left` and the like, `.500` for 500 ms without a key, `left*3` for three; `show` prints the screen as it is
(`marks`: with each attribute switch as <bits>), `!x` is typed while the program works, `[ a b ]` is there all at once, and
`40x12` makes the terminal 40 columns by 12 rows. At its end
the program is ended, as by Ctrl-\\; `ctrl-c` is a key. The clock then begins in 2001, or at CLOCK, in seconds since 1970. NO_TIME: the calendar isn't set. TAKEN=3: SOS says nothing of the place in the first file, as when another user took it over. OWNER=0: whose every file is. RUN_USER and RUN_HOME: the program's $USER (`ann`) and $HOME (`/`; empty: none). ZONE: the board's time zone, a rule. The last frame is printed when the screen closes, with a letter for each colour.
With NET=<port> too, the calls on connections work: each goes to that port of this PC, or, with NET="<port> 465=<other>", one to
their port 465 to the other, SECRETS="name=secret name@port=secret ..." are the user's (one with a port is for no other),
NAME is the program's argv[0], as typed on a board, if not its bare name.
NET_ERROR is what a connection that is refused is said to have failed for, NET_ISSUER whose root is missing,
and `?some_words` among the keys waits until the screen shows "some words".
FAIL="18:1:28 9:*:5": the first call 18 answers -28, each call 9 -5; 1w is an open to write, and "14:1:do" runs $DO before that call. CUT=<n>: the power goes before the n-th call that changes files, status 99.
`do` among the keys runs the shell command $DO in <directory>; `card` puts another card in, with the same files.
With LINES_RUN set, command lines that the program runs (SOS_CALL_RUN) are run by this PC's sh in <directory>, and each is said as it starts;
`refused <why>` and `nomem` are answered as SOS answers a line that it can't run or has no memory for. A mark is needed as on a board.
One whose output goes through (SOS_RUN_THROUGH) is run as it is; `asks <why>` and `stopped <command>` are in run_through(). IN_A_LINE: the
program is in such a line itself. What it writes to the system's log is on stderr, behind `log: `.
THEIRS="x y": root runs the program, and these files and directories in <directory> (`x`, `d/y`) are another user's, whatever OWNER says, as is each that $DO makes. At the end stderr says
`theirs: ` and the paths of those that are then.
IN: the directory the program says it starts in, if not /.
With PIPED set, stdin is a pipe into the program: it can be read while the full screen is open, and waited for.
What a program's library has to ask for before it goes there (SOS_CALL_HEAP_TO) is shut until then, in whole pages, and full of what another
one left. SOS_OLD=1: as an older SOS, which clears all memory before the start and doesn't know that call, nor 24, 25 and 49.
A program's shared libraries come from <directory>/lib, from LIBS, or without either from sdk/out, and lie behind its arena."""
import fcntl
import base64
import ctypes as C
import glob
import hashlib
import os
import re
import select
import shutil
import signal
import socket
import stat
import struct
import subprocess
import sys
import tempfile
import time

from unicorn import (UC_ARCH_ARM, UC_HOOK_BLOCK, UC_HOOK_CODE, UC_HOOK_INTR, UC_MODE_MCLASS, UC_MODE_THUMB, UC_PROT_ALL, UC_PROT_NONE,
                     Uc, UcError)
from unicorn import arm_const as A

import dcp

BASE, SIZE = 0x11000000, int(os.environ.get("MEM", 1 << 20))     # MEM: the arena in bytes, as native -m
APART = 36864                           # between code and data of a program in two parts; not out of MEM, as a board has no such gap
REGS = [getattr(A, f"UC_ARM_REG_R{i}") for i in range(13)] + [A.UC_ARM_REG_SP, A.UC_ARM_REG_LR]
HEAP_ASKS, CLEAR_MORE = 0xC1EA20AD, 1 << 16
O_KNOWN = 0o3 | 0o100 | 0o200 | 0o1000 | 0o2000
O_UNFINISHED = 0x10000000


class Span(C.Structure):
    _fields_ = [("base", C.c_uint32), ("end", C.c_uint32)]


SHIM = r"""
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "native/load.h"
#if __has_include("native/load_lib.h")
#include "native/load_lib.h"
static uint8_t *file_of(const char *dir, const char *name, size_t *len) {
    char path[4096];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *f = fopen(path, "rb");
    uint8_t *b = f ? calloc(1, 4 << 20) : NULL;         // zeros behind it
    *len = b ? fread(b, 1, (4 << 20) - 4096, f) : 0;
    if (f) fclose(f);
    return b;
}
// The libraries that the program and its libraries name, each once: their code from `at` + `size` on, their data at its heap. As on a board
// (native/run_host.c), but for the search for shared ones.
static const char *libraries(load_t *l, const uint8_t *file, uint32_t len, uint8_t *arena, uint32_t at, uint32_t size, uint32_t room,
                             const char *dir, uint32_t *r9) {
    static char said[256], names[LOAD_LIBS][LOAD_LIB_NAME];
    static uint8_t *files[LOAD_MODULES];
    const char *why;
    size_t lens[LOAD_MODULES] = { len };
    load_libs_t libs = { 0 };
    uint32_t code = at + size;
    files[0] = (uint8_t *)file;
    for (uint32_t m = 0; m <= libs.n; m++) {
        uint8_t head[LOAD_HEAD] = { 0 }, more[LOAD_LIB_MORE];
        memcpy(head, files[m], lens[m] < sizeof head ? lens[m] : sizeof head);
        const char *name = m ? names[m - 1] : "the program";
        uint32_t n, from = load_dynamic_at(head, lens[m], m, &n, &why);
        load_names_t need = { 0 };
        if (!why && from) why = load_names(&need, head, lens[m], m, files[m] + from, n);
        if (why) { snprintf(said, sizeof said, "%s: %s", name, why); return said; }
        if (m && strncmp((const char *)files[m] + need.own, name, LOAD_LIB_NAME)) { snprintf(said, sizeof said, "%s has another name inside", name); return said; }
        for (unsigned i = 0; i < need.needs; i++) {
            const char *want = (const char *)files[m] + need.need[i];
            if (!load_name_ok(want, LOAD_LIB_NAME)) return "a library's name isn't one";
            uint32_t k = 0;
            while (k < libs.n && strcmp(names[k], want)) k++;
            libs.uses[m][i] = (uint8_t)(k + 1);
            if (k < libs.n) continue;
            if (k == LOAD_LIBS) return "it needs more than four libraries";
            strcpy(names[k], want);
            if (!(files[k + 1] = file_of(dir, want, &lens[k + 1]))) { snprintf(said, sizeof said, "needs %s/%s, which isn't there", dir, want); return said; }
            libs.n++;
        }
        if (!m) continue;
        uint32_t align, more_at = load_lib_more_at(head, lens[m], &why), bytes;
        load_t lib;
        if (more_at) memcpy(more, files[m] + more_at, sizeof more);
        if (more_at && !(bytes = load_lib_code(head, more, lens[m], &align))) why = "can't be loaded";
        if (!why) {
            code = (code + 4096 + 32 * m + align - 1) & -align;
            why = code + bytes > at + size + room ? "the emulator has no room" : load_lib_layout(&lib, head, more, lens[m], code, (core1_span_t){ l->heap, l->stack_low });
        }
        if (why) { snprintf(said, sizeof said, "%s: %s", name, why); return said; }
        for (int i = 0; i < LOAD_PIECES; i++)
            memcpy(arena + (lib.piece[i].to - at), files[m] + lib.piece[i].from, lib.piece[i].len);
        l->mem.lib[m - 1] = lib.mem.code;
        libs.elf[m - 1] = lib.elf;
        l->heap = lib.heap;
        code += bytes;
    }
    if (!libs.n) return NULL;
    static link_fix_t f;
    link_fixes(&f, l, &libs);
    f.host = arena, f.host_at = at;
    switch (link_fix(&f)) {
    case LINK_DONE: break;
    case LINK_MISSING: snprintf(said, sizeof said, "%s wants '%s', and no library has it", f.at ? names[f.at - 1] : "the program", (char *)arena + (f.name - at)); return said;
    case LINK_NO_ROOM: return "the program needs more memory";
    default: snprintf(said, sizeof said, "%s is damaged", f.at ? names[f.at - 1] : "the program"); return said;
    }
    l->heap = f.heap;
    *r9 = f.module[0].r9;
    return NULL;
}
#else
#define libraries(...) NULL
#endif
// The arena's image, and what the start needs: entry, r9, heap, stack_low, stack_top. NULL, or why not.
const char *shim(const uint8_t *file, uint32_t len, uint8_t *arena, uint32_t at, uint32_t size, uint32_t args,
                 uint32_t out[6], uint32_t room, const char *dir) {
    const char *why;
    uint8_t head[LOAD_HEAD] = { 0 }, more[LOAD_MORE] = { 0 };
    memcpy(head, file, len < sizeof head ? len : sizeof head);
    uint32_t n, from = load_more_at(head, len, &n, &why);
    if (!from) return why;
    memcpy(more, file + from, n);
    load_t l;
    why = load_layout(&l, head, more, len, (core1_span_t){ at, at + size }, args);
    if (why) return why;
    memset(arena, 0, size + room);
    for (int i = 0; i < LOAD_PIECES; i++)
        memcpy(arena + (l.piece[i].to - at), file + l.piece[i].from, l.piece[i].len);
    load_fix_t f = { 0 };
    if ((why = libraries(&l, file, len, arena, at, size, room, dir, &f.r9))) return why;
    if (!f.r9) {
        f = load_fixes(&l, arena);
        if (load_fix(&f)) return "damaged";
    }
    uint32_t v[6] = { l.entry, f.r9, l.heap, l.stack_low, l.stack_top, l.mem.data.start };
    memcpy(out, v, sizeof v);
    return NULL;
}
"""


def loader(sos):
    """The firmware's loader, built for the PC. It stays in sdk/out under the state of all it is made from, so that a suite with
    hundreds of runs builds it once; several at once may each build it, and the last one's stays. The 8 newest are kept."""
    src = [f"{sos}/src/{x}" for x in ("native/load.c", "native/load_elf.c", "native/load_fix.c", "native/link_fix.c", "native/box_check.c", "core/core1_regions.c")]
    src = [s for s in src if os.path.exists(s)]
    flags = ["-std=gnu11", "-w", "-shared", "-fPIC", f"-DLOAD_APART={APART}u", f"-I{sos}/src"]
    state = [SHIM, *flags]
    for f in sorted([os.path.realpath(shutil.which("gcc") or "gcc"), *src, *glob.glob(f"{glob.escape(sos)}/src/**/*.h", recursive=True)]):
        s = os.stat(f)
        state.append(f"{f} {s.st_size} {s.st_mtime_ns} {s.st_ino}")
    kept = f"{sos}/sdk/out/loader/{hashlib.sha256(chr(10).join(state).encode()).hexdigest()[:24]}.so"
    if not os.path.exists(kept):
        with tempfile.TemporaryDirectory(prefix="sos-run-") as d:       # a library stays loaded without its file
            with open(f"{d}/shim.c", "w") as f:
                f.write(SHIM)
            subprocess.run(["gcc", *flags, f"{d}/shim.c", *src, "-o", f"{d}/shim.so"], check=True)
            try:
                os.makedirs(os.path.dirname(kept), exist_ok=True)
                shutil.copy(f"{d}/shim.so", f"{kept}.{os.getpid()}")
                os.replace(f"{kept}.{os.getpid()}", kept)
                for old in sorted(glob.glob(f"{glob.escape(os.path.dirname(kept))}/*.so"), key=os.path.getmtime)[:-8]:
                    os.unlink(old)
            except OSError:                     # nowhere to keep it
                kept = f"{d}/shim.so"
            lib = C.CDLL(kept)
    else:
        lib = C.CDLL(kept)
    lib.shim.restype = C.c_char_p
    return lib


class Program:
    def __init__(self, sos, root, argv):
        self.root, self.files, self.dirs, self.status = os.path.realpath(root), {}, {}, None
        self.changes = 0                # calls that change files, for $CUT
        self.served = {}                # how many of each, for $FAIL
        self.card = 1
        self.marked = {}                # inode: path, of the unfinished files
        self.owned = None               # inodes of another user's files; None: one owner
        if "THEIRS" in os.environ:
            self.owned = {os.stat(os.path.join(root, name)).st_ino for name in os.environ["THEIRS"].split()}
        self.cut_output = False
        self.calls = self.most = self.use = self.refused = 0
        with open(argv[0], "rb") as f:
            image = f.read()
        self.apart = APART if image[:4] == b"\x7fELF" and image[7] == 65 else 0
        self.arena_size = SIZE + self.apart
        self.room = room = 1 << 20 if self.apart else 0       # behind the arena, for the code of libraries: to be read only
        strings = [os.environ.get("NAME", os.path.basename(argv[0]))] + argv[1:]
        env = ["USER=" + os.environ.get("RUN_USER", "ann")] + [f"HOME={home}" for home in [os.environ.get("RUN_HOME", "/")] if home] + ([f"TZ={os.environ['ZONE']}"] if "ZONE" in os.environ else [])
        block = b"".join(s.encode() + b"\0" for s in strings + env)
        words = len(strings) + len(env) + 2
        args = (4 * words + len(block) + 7) & ~7
        arena, out = (C.c_uint8 * (self.arena_size + room))(), (C.c_uint32 * 6)()
        why = loader(sos).shim(image, len(image), arena, C.c_uint32(BASE), self.arena_size, args, out, room,
                               (os.environ.get("LIBS") or next((d for d in [os.path.join(root, "lib")] if os.path.isdir(d)), os.path.join(os.path.dirname(os.path.abspath(__file__)), "../out"))).encode())
        if why:
            sys.exit(f"refused: {why.decode()}")
        entry, r9, self.heap, self.low, self.top, self.data = out
        top = self.top
        uc = self.uc = Uc(UC_ARCH_ARM, UC_MODE_THUMB | UC_MODE_MCLASS)
        uc.ctl_set_cpu_model(A.UC_CPU_ARM_CORTEX_M33)
        uc.mem_map(BASE, self.arena_size + room)
        uc.mem_write(BASE, bytes(arena))
        first, self.shut, self.asked = (self.heap + 31 & ~31) + CLEAR_MORE, None, 0
        if first < self.low & ~31 and not os.environ.get("SOS_OLD"):
            self.shut = first, self.low & ~31
            uc.mem_write(first, b"\xa5" * (self.shut[1] - first))
            self.protect(UC_PROT_NONE)
        at, table_words = top + 4 * words, []
        for group in (strings, env):
            for s in group:
                table_words.append(at)
                at += len(s.encode()) + 1
            table_words.append(0)
        uc.mem_write(top, struct.pack(f"<{words}I", *table_words) + block)
        uc.reg_write(A.UC_ARM_REG_CPACR if hasattr(A, "UC_ARM_REG_CPACR") else A.UC_ARM_REG_FPEXC, 0xF << 20)
        self.dcp = dcp.Coprocessor() if os.environ.get("DCP") else None
        for reg, value in ((A.UC_ARM_REG_R0, len(strings)), (A.UC_ARM_REG_R1, top),
                           (A.UC_ARM_REG_R2, top + 4 * (len(strings) + 1)), (A.UC_ARM_REG_R3, int(self.dcp is not None)), (A.UC_ARM_REG_R9, r9),
                           (A.UC_ARM_REG_SP, top), (A.UC_ARM_REG_LR, 0xFFFFFFFF)):
            uc.reg_write(reg, value)
        uc.hook_add(UC_HOOK_INTR, self.trap)
        for m in re.finditer(rb"[\x40-\x4f\xc0-\xcf]\xe8", bytes(uc.mem_read(BASE, SIZE))):     # strex, or data that looks like one
            if not m.start() & 1:
                uc.hook_add(UC_HOOK_CODE, self.strex, begin=BASE + m.start(), end=BASE + m.start())
        self.code = 0
        if os.environ.get("COUNT"):         # bytes of code run: about 3 an instruction. Slow.
            uc.hook_add(UC_HOOK_BLOCK, self.count)
        if os.environ.get("PLACES"):        # what a model of the cache says, for places.py. Slow.
            import places
            places.watch(self, BASE, os.path.basename(argv[0]), args)
        self.entry = entry
        keys = os.environ.get("KEYS")
        self.keys = None if keys is None else [w for k in keys.split() for w in self.repeat(k)]
        self.piped = bool(os.environ.get("PIPED"))
        self.together = False
        self.size = tuple(int(v) for v in os.environ.get("SIZE", "80x24").split("x"))[::-1]
        self.rows, self.clock, self.frames = None, int(os.environ.get("CLOCK", 1_000_000_000)) * 1_000_000, 0
        net = os.environ.get("NET")         # <port> of this PC: every connection goes there, TLS or not
        first, *others = (net or "0").split()
        self.net, self.conns, self.began = int(first), {}, time.monotonic()
        self.nets = {int(theirs): int(ours) for theirs, _, ours in (w.partition("=") for w in others)}
        self.pause = None
        self.lines = "LINES_RUN" in os.environ       # the program's command lines are run, by this PC's sh
        self.may_run = struct.unpack_from("<I", image, image.index(b"\1\0\0\0SOS\0") + 16)[0] & 0x20000000 if b"\1\0\0\0SOS\0" in image else 0
        self.line, self.stopped = None, False
        self.secrets = dict(w.split("=", 1) for w in os.environ.get("SECRETS", "").split())

    NAMED = {"backspace": 0x7f, "space": 32, "home": 0x104, "end": 0x105, "enter": 13, "tab": 9, "delete": 0x107, "up": 0x100, "down": 0x101, "right": 0x102, "left": 0x103, "pgup": 0x108, "pgdn": 0x109, "ctrl-c": 3, "ctrl-o": 15, "ctrl-q": 17, "ctrl-r": 18, "ctrl-s": 19,
             "ctrl-g": 7, "ctrl-k": 11, "ctrl-n": 14, "ctrl-u": 21, "ctrl-w": 23, "ctrl-y": 25, "ctrl-end": 0x10f, "shift-down": 0x111}

    @staticmethod
    def repeat(word):
        key, star, n = word.rpartition("*")
        return [key] * int(n) if star and key else [word]

    def key_code(self, k):
        return self.NAMED.get(k) or (ord(k) if ord(k) < 128 else 0x01000000 + ord(k))

    def resize(self, k, a):
        self.size = tuple(int(v) for v in k.split("x"))[::-1]
        self.rows = {r: d for r, d in self.rows.items() if r < self.size[0]}
        self.put(a[0], struct.pack("<HHI", *self.size, 0x02000000))
        return 1

    def print_screen(self, marks=False):
        for r in range(max(self.rows, default=-1) + 1):
            print(self.text(self.rows.get(r, b""), marks).rstrip())

    # Whether the program may hand over these bytes; for an answer, not in its code.
    def inside(self, at, n, answer):
        return (self.data if answer else BASE) <= at and at + n <= BASE + self.arena_size + (0 if answer else self.room)

    def screen(self, n, a):
        if n in (37, 38, 39) and not self.inside(a[0], min(a[1], 4) if n == 37 else a[1], n != 38):
            return -14
        if n == 37 and (a[1] < 4 or self.rows is not None):
            return -22 if a[1] < 4 else -16
        if n == 37:
            self.rows = {}
            return self.put(a[0], struct.pack("<HH", *self.size)) * 0
        if n == 40 and self.rows is None:
            return 0
        if self.rows is None:
            return -22
        if n == 40:
            self.print_screen()
            print(f"({self.frames} frames)", flush=True)
            self.rows = None
            return 0
        if n == 38:
            d, at = bytes(self.uc.mem_read(a[0], a[1])), 5
            if not 5 <= len(d) <= 4096 or d[0] & ~3:
                return -22
            while at < len(d):
                r, size = struct.unpack_from("<HH", d, at)
                if at + 4 + size > len(d):
                    return -22
                self.rows[r] = d[at + 4:at + 4 + size]
                at += 4 + size
            self.frames += d[0] & 1
            return 0
        if a[1] < 8:
            return -22
        ms, size = a[2], struct.pack("<HH", *self.size)
        real = self.net or self.piped or self.lines     # time passes as it does
        if real and not self.key_ready():
            if self.keys or ms == 0:
                self.stuck()
                return self.put(a[0], size) * 0
        elif real:
            k = self.keys.pop(0)
            if k == "show":
                self.print_screen()
                return self.screen(n, a)
            if k[0].isdigit() and "x" in k:
                return self.resize(k, a)
            self.put(a[0], size + struct.pack("<I", self.key_code(k)))
            return 1
        if self.together or self.keys[:1] == ["["]:     # `[ a b c ]`: all there at once, and some answers' worth if many
            if not self.together:
                self.keys.pop(0)
            codes = []
            while self.keys[0] != "]" and len(codes) < min(64, a[1] // 4 - 1):
                codes.append(self.key_code(self.keys.pop(0)))
            self.together = self.keys[0] != "]"
            if not self.together:
                self.keys.pop(0)
            self.put(a[0], size + struct.pack(f"<{len(codes)}I", *codes))
            return len(codes)
        if not self.keys:
            print("^\\")
            self.status = 131
            return self.uc.emu_stop() or 0
        k = self.keys[0]
        if len(k) > 1 and k[0] == ".":      # no key for so long
            left = int(k[1:])
            if left > ms:
                self.keys[0] = f".{left - ms}"
                self.clock += ms * 1000
                return self.put(a[0], size) * 0
            self.clock += left * 1000
            self.keys.pop(0)
            return self.screen(n, [a[0], a[1], 0xFFFFFFFF if ms == 0xFFFFFFFF else ms - left])
        if k[0] == "!" and len(k) > 1:
            k = k[1:]
        elif ms == 0:
            return self.put(a[0], size) * 0
        self.keys.pop(0)
        if k in ("show", "marks"):
            self.print_screen(k == "marks")
            return self.screen(n, a)
        if k == "do":                       # somebody else's change to the files meanwhile
            self.meanwhile()
            return self.screen(n, a)
        if k == "card":
            self.card += 1
            return self.screen(n, a)
        if k[0].isdigit() and "x" in k:
            return self.resize(k, a)
        self.put(a[0], size + struct.pack("<I", self.key_code(k)))
        return 1

    # A command line (native/abi.h, docs/design/program-lines.md). "refused <why>" and "nomem" are SOS's own answers.
    def line_ready(self):
        if self.line["state"] != 1:
            return True
        if self.line.get("through"):
            return self.through_ready()
        p = self.line["of"]
        while select.select([p.stdout], [], [], 0)[0]:
            b = os.read(p.stdout.fileno(), 4096)
            self.line["text"] += b
            if not b or len(self.line["text"]) >= self.line["keep"]:
                full = len(self.line["text"]) >= self.line["keep"]
                if full:
                    os.killpg(p.pid, signal.SIGKILL)
                failed = p.wait() != 0 and not full
                self.line.update(state=2, flags=failed | full << 1, text=self.line["text"][:self.line["keep"]])
                return True
        return False

    # Its output is the program's. "asks <why>": SOS ends it then; "stopped <command>": Ctrl-C comes when the command is done, and no
    # other line runs after it.
    def run_through(self, raw, line):
        sys.stdout.flush()
        self.line = {"state": 1, "flags": 0, "keep": 0, "text": b"", "why": "", "at": 0, "through": True}
        for word, state, flags in ("refused ", 3, 4), ("asks ", 3, 0):
            if line.startswith(word):
                self.line.update(state=state, flags=flags, why=line.partition(" ")[2])
                return 96
        self.stopped = line.startswith(("stopped ", "leaves "))
        self.line["cut"] = line.startswith("stopped ")
        self.line["of"] = subprocess.Popen(["sh", "-c", raw.removeprefix(b"stopped ").removeprefix(b"leaves ")], cwd=self.root + os.environ.get("IN", ""), stdin=subprocess.DEVNULL, start_new_session=True)
        return 96

    def through_ready(self):
        status = self.line["of"].poll()
        if status is None:
            return False
        self.line.update(state=5 if self.line["cut"] else 2, flags=0 if self.line["cut"] else int(status != 0), why="stopped" if self.line["cut"] else "")
        return True

    def end_line(self):
        if self.line and self.line["state"] == 1:
            os.killpg(self.line["of"].pid, signal.SIGKILL)
            self.line["of"].wait()
        self.line = None

    def run_line(self, n, a):
        if n == 50:
            if not self.inside(a[0], a[1], False):
                return -14
            if not self.may_run:
                return -13
            through = self.uc.mem_read(a[0] + 4, 4)[0] & 1 if a[1] >= 8 else 0
            if through and self.stopped or not through and self.rows is None:
                return -25
            if self.line or self.piped and not through or through and self.rows is not None:
                return -16
            if through and "IN_A_LINE" in os.environ:
                return -1
            size, flags, keep, line = struct.unpack("<III260s", self.uc.mem_read(a[0], 272))
            line, _, rest = line.partition(b"\0")
            if size != 272 or a[1] != 272 or flags & ~1 or keep > 16384 or bool(keep) == bool(flags) or flags and not line or len(line) > 256 or rest.strip(b"\0") or any(c < 32 for c in line):
                return -22
            raw, line = line, line.decode(errors="replace")
            if through:
                return self.run_through(raw, line)
            print(f"(runs: {line}; keeps {keep})", flush=True)
            self.line = {"state": 1, "flags": 0, "keep": keep, "text": b"", "why": "", "at": 0}
            if line.startswith("refused ") or line == "nomem":
                self.line.update(state=4 if line == "nomem" else 3, why=line.partition(" ")[2])
            else:
                self.line["of"] = subprocess.Popen(["sh", "-c", raw], cwd=self.root, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, start_new_session=True)
            return 96
        if not self.line:
            return -9
        over = self.line_ready()
        if n == 51:
            return self.put(a[1], struct.pack("<IHHI128s", 140, self.line["state"], self.line["flags"], len(self.line["text"]) if over else 0,
                                              self.line["why"].encode())) if a[2] >= 140 else -22
        if n == 2:
            if self.line.get("through") and not over:
                return -16
            self.end_line()
            return 0
        if not over:
            return -11
        part = self.line["text"][self.line["at"]:][:min(a[2], 4096)]
        self.line["at"] += len(part)
        return self.put(a[1], part)

    # Connections (net/progconn_abi.h), each a socket. "TLS" is only noted: a secret isn't sent without it. While there
    # are keys, `?some_words` among them waits until a row shows "some words".
    def key_ready(self):
        while self.keys and len(self.keys[0]) > 1 and self.keys[0][0] in "?.":
            if self.keys[0][0] == ".":
                self.pause = self.pause or time.monotonic() + int(self.keys[0][1:]) / 1000
                if time.monotonic() < self.pause:
                    return False
                self.pause = None
                self.keys.pop(0)
                continue
            words = self.keys[0][1:].replace("_", " ")
            if not any(words in self.text(r) for r in (self.rows or {}).values()):
                return False
            self.keys.pop(0)
        return bool(self.keys)

    def stuck(self):
        if time.monotonic() - self.began > 30:
            if self.rows is not None:
                self.print_screen()
            sys.exit(f"30 s, and still waiting: {(self.keys or [])[:1]}")

    def refuses(self, handle):          # every other write: a program has to try again
        c = self.conns[handle]
        c[5] = not c[5]
        return not c[5]

    def connection(self, n, a):
        if n == 41:
            if not self.inside(a[0], a[1], False):
                return -14
            size, port, flags, ms, host = struct.unpack("<IHHI64s", self.uc.mem_read(a[0], 76))
            free = [h for h in (64, 65) if h not in self.conns]
            if size != 76 or a[1] != 76 or not port or not 1 <= flags <= 3 or not ms or not host.rstrip(b"\0"):
                return -22
            if not free:
                return -24
            s = socket.socket()
            failed = s.connect_ex(("127.0.0.1", self.nets.get(port, self.net))) != 0
            s.setblocking(False)
            # The socket, TLS, its secret sent, waits it takes to open, failed, whether the next write is refused once, still to
            # start TLS.
            self.conns[free[0]] = [s, flags == 1, False, 2, failed, True, flags == 2, port]
            return free[0]
        if n == 46:
            return self.put(a[0], os.urandom(min(a[1], 256)))
        if n == 44:
            want = [list(struct.unpack("<iHH", self.uc.mem_read(a[0] + 8 * i, 8))) for i in range(a[1])]
            if any(h not in self.conns and (h != -1 or self.rows is None) and (h != 0 or not self.piped) and (h != 96 or not self.line) for h, _, _ in want):
                return -9
            if any(h in (-1, 0, 96) and w != 1 for h, w, _ in want):
                return -22
            start = time.monotonic()
            until = start + a[2] / 1000
            while True:
                for w in want:
                    if w[0] == -1:
                        w[2] = int(self.key_ready())
                    elif w[0] == 96:
                        w[2] = int(self.line_ready())
                    elif w[0] == 0:
                        w[2] = int(bool(select.select([0], [], [], 0)[0]))
                    elif self.conns[w[0]][3]:
                        self.conns[w[0]][3] -= 1
                        w[2] = 0
                    elif self.conns[w[0]][4]:
                        w[2] = w[1] | 4
                    else:
                        r, o, _ = select.select([self.conns[w[0]][0]] if w[1] & 1 else [], [self.conns[w[0]][0]] if w[1] & 2 else [], [], 0)
                        w[2] = bool(r) | bool(o) << 1
                count = sum(bool(w[2]) for w in want)
                if count or time.monotonic() >= until:
                    break
                time.sleep(0.002)
            self.clock += int((time.monotonic() - start) * 1e6)
            self.stuck()
            self.put(a[0], b"".join(struct.pack("<iHH", *w) for w in want))
            return count
        if n == 45:
            size, handle, form, name, before, after, text = struct.unpack("<IiI32sHH512s", self.uc.mem_read(a[0], 560))
            if handle not in self.conns:
                return -9
            s, tls, sent = self.conns[handle][:3]
            name = name.rstrip(b"\0").decode()
            mine = next((k for k in self.secrets if k.partition("@")[0] == name), None)
            other = mine and "@" in mine and int(mine.partition("@")[2]) != self.conns[handle][7]
            if not tls or sent or not mine or other:
                return -13 if not tls or other else -16 if sent else -2
            if self.refuses(handle):
                return -11
            line = text[:before] + self.secrets[mine].encode() + text[before:before + after]
            self.conns[handle][2] = True
            s.sendall(base64.b64encode(line) if form == 2 else line)
            return 0
        if a[0] not in self.conns:
            return -9
        s = self.conns[a[0]][0]
        if n == 42:                         # as the firmware: nothing may be unread
            c = self.conns[a[0]]
            if a[1] or a[2] or not c[6] or c[3] or c[4]:
                return -22
            c[1], c[3], c[6] = True, 2, False
            c[4] = bool(select.select([s], [], [], 0)[0])
            return 0
        if n == 43:
            c = self.conns[a[0]]
            state, error = (1, b"") if c[3] else (6, os.environ.get("NET_ERROR", "connection refused").encode()) if c[4] else (2 if c[6] else 4, b"")
            issuer = os.environ.get("NET_ISSUER", "").encode()
            return self.put(a[1], struct.pack("<IHH128s192xqII128s", min(a[2], 472), state, 8 if issuer and state == 6 else 0, error,
                                              0, 0, 0, issuer)[:a[2]])
        if n == 2:
            self.conns.pop(a[0])[0].close()
            return 0
        try:
            if n == 3:
                return self.put(a[1], s.recv(min(a[2], 4096)))
            if self.refuses(a[0]):
                return -11
            return s.send(bytes(self.uc.mem_read(a[1], min(a[2], 4096))))
        except BlockingIOError:
            return -11

    @staticmethod
    def text(row, marks=False):
        out, at, back = b"", 0, 0
        while at < len(row):
            if row[at] == 0:
                back = 0 if marks else row[at + 2] & 15
                out += b"<%x>" % struct.unpack_from("<H", row, at + 1) if marks else b""
                at += 3
            else:
                out += b" krgybmcw"[back:back + 1] if back and row[at] == 32 else row[at:at + 1]
                at += 1
        return out.decode(errors="replace")

    def run(self):
        try:
            self.uc.emu_start(self.entry | 1, 0xFFFFFFFE)
        except UcError as e:
            sys.stdout.flush()
            sys.exit(f"{e} at {self.uc.reg_read(A.UC_ARM_REG_PC) - BASE:#x} of the arena")
        sys.stdout.flush()
        if os.environ.get("MEM_SHOW"):
            self.show()
        return self.status

    def protect(self, how):
        at, end = self.shut[0] + 4095 & ~4095, self.shut[1] & ~4095
        if at < end:
            self.uc.mem_protect(at, end - at, how)

    # Cleared up to `to` at least, in steps of 64 KB, and where it ends then.
    def opened(self, to):
        if self.shut and to > self.shut[0]:
            self.protect(UC_PROT_ALL)
            at, end = self.shut
            new = min(end, at + (to - at + 65535 & ~65535))
            self.uc.mem_write(at, bytes(new - at))
            self.shut = (new, end) if new < end else None
            if self.shut:
                self.protect(UC_PROT_NONE)
        return self.shut[0] if self.shut else self.low

    def count(self, uc, at, size, data):
        self.code += size

    # What isn't zero any more: the highest byte of the heap, the lowest of the stack.
    def show(self):
        room = bytes(self.uc.mem_read(self.heap, (self.shut[0] if self.shut else self.low) - self.heap)).rstrip(b"\0")
        stack = bytes(self.uc.mem_read(self.low, self.top - self.low)).lstrip(b"\0")
        print(f"memory: program {self.heap - BASE - self.apart}, heap {len(room)}, stack {len(stack)} of {self.top - self.low}, "
              f"files open at once {self.most}, calls {self.calls}"
              + (f", {self.code / 1e6:.1f} MB of code run" if self.code else ""), file=sys.stderr)
        if self.use:                    # what it tells SOS for `ps` and `time`
            now, most, to = struct.unpack("<III", self.uc.mem_read(self.use, 12))
            print(f"it says: {now} in use, {most} at most, heap {to - self.heap}", file=sys.stderr)
            print(f"it asked for more {self.asked} times", file=sys.stderr)
        if self.refused:
            print(f"it was refused memory: {self.refused} bytes more than it has", file=sys.stderr)

    def strex(self, uc, at, size, _):
        """A program's data is in PSRAM on a board, and there strex never stores (RP2350 datasheet, 2.1.6)."""
        one, two = struct.unpack("<HH", uc.mem_read(at, 4))
        if one & 0xFFF0 == 0xE840 and two >> 12 != 15:                      # the word; with 15 there it is tt
            to = two >> 8 & 15
        elif one & 0xFFF0 == 0xE8C0 and two >> 4 & 15 in (4, 5, 7, 12, 13, 14, 15):
            to = two & 15
        else:
            return
        uc.reg_write(REGS[to], 1)
        uc.reg_write(A.UC_ARM_REG_PC, at + 4 | 1)

    def trap(self, uc, number, _):
        pc = uc.reg_read(A.UC_ARM_REG_PC)
        if number == 17 and self.dcp:   # "no such coprocessor"
            h1, h2 = struct.unpack("<HH", uc.mem_read(pc, 4))
            if self.dcp.run(h1, h2, lambda r: uc.reg_read(REGS[r]), lambda r, v: uc.reg_write(REGS[r], v)):
                uc.reg_write(A.UC_ARM_REG_PC, pc + 4 | 1)
                return None
        if number != 2:                 # not a call: a fault
            print(f"exception {number} at {uc.reg_read(A.UC_ARM_REG_PC) - BASE:#x} of the arena", file=sys.stderr)
            self.status = 139
            return uc.emu_stop()
        a = [uc.reg_read(r) for r in (A.UC_ARM_REG_R0, A.UC_ARM_REG_R1, A.UC_ARM_REG_R2, A.UC_ARM_REG_R3)]
        self.calls += 1
        try:
            r = self.serve(uc.reg_read(A.UC_ARM_REG_R12), a)
        except OSError as e:
            r = -e.errno
        uc.reg_write(A.UC_ARM_REG_R0, r & 0xFFFFFFFF)

    def path(self, at, n):
        if not n:
            raise OSError(2, "")
        p = os.path.normpath("/" + bytes(self.uc.mem_read(at, n)).decode())
        return self.root + p

    def put(self, at, data):
        self.uc.mem_write(at, data)
        return len(data)

    @staticmethod
    def same(fd, path):
        return os.path.exists(path) and os.path.samestat(os.fstat(fd), os.stat(path))

    def fd(self, n):
        if n not in self.files:
            raise OSError(9, "")
        return self.files[n]

    def here(self):
        found = {os.stat(self.root).st_ino: "."}
        for at, dirs, files in os.walk(self.root):
            for path in (os.path.join(at, name) for name in dirs + files):
                found[os.lstat(path).st_ino] = os.path.relpath(path, self.root)
        return found

    def meanwhile(self):
        before = self.here()
        subprocess.run(["sh", "-c", os.environ["DO"]], cwd=self.root, check=True)
        if self.owned is not None:
            now = self.here().keys()
            self.owned = self.owned & now | now - before.keys()

    def owner(self, s):
        if self.owned is not None:
            return (1001, 1001) if s.st_ino in self.owned else (0, 0)
        return int(os.environ.get("OWNER", s.st_uid)), s.st_gid

    def stat(self, s, at, room):
        self.put(at, struct.pack("<IIQqIIIIII", min(room, 48), s.st_mode, s.st_size, s.st_mtime_ns // 10**9, s.st_ino & 0xFFFFFFFF, 0,
                                 *self.owner(s), s.st_mtime_ns % 10**9, self.card)[:room])
        return 0

    def marks(self):                    # the unfinished files that are still there
        self.marked = {i: p for i, p in self.marked.items() if os.path.exists(p) and os.stat(p).st_ino == i}
        return self.marked

    def serve(self, n, a):
        name = "1w" if n == 1 and a[2] & 3 else str(n)
        self.served[name] = self.served.get(name, 0) + 1
        for which, nth, err in (f.split(":") for f in os.environ.get("FAIL", "").split()):
            if which == name and nth in ("*", str(self.served[name])):
                if err != "do":
                    return -int(err)
                self.meanwhile()
        if name == "1w" or n in (9, 10, 11, 12, 13, 15, 16, 17, 18, 19, 23, 24, 25) or n == 4 and a[0] > 2:
            self.changes += 1
            if self.changes == int(os.environ.get("CUT", 0)):
                print("the power is cut before call", name, flush=True)
                self.end_line()
                os._exit(99)                # nothing is tidied up, as on a board
        put, path = self.put, self.path
        signed = lambda v: v - (1 << 32) if v >> 31 else v
        if n in (50, 51) or n in (2, 3) and a[0] == 96:
            return self.run_line(n, a)
        if n == 44 and (self.piped or self.lines) or self.net and (41 <= n <= 46 or (2 <= n <= 4 and 64 <= a[0] <= 65)):
            return self.connection(n, a)
        if n == 30 or n == self.EXIT:
            self.status = a[0] & 255
            self.uc.emu_stop()
            return 0
        if n == 1:
            if a[2] & ~(O_KNOWN | O_UNFINISHED) or (a[2] & O_UNFINISHED and a[2] & 0o300 != 0o300):
                return -22
            unfinished = a[2] & O_UNFINISHED
            if unfinished and len(self.marks()) == 4:
                return -23
            # Who writes a file has it alone, as in the firmware (fs/fs_table.c).
            name, writes = path(a[0], a[1]), a[2] & 3 != 0
            if any((writes or fcntl.fcntl(fd, fcntl.F_GETFL) & 3) and self.same(fd, name) for fd in self.files.values()):
                return -16
            if os.path.isdir(name):
                return -21
            fd = os.open(name, a[2] & O_KNOWN, a[3])
            m = next((i for i in range(3, 9) if i not in self.files), None)      # 6 files, as the firmware
            if m is None:
                os.close(fd)
                return -24
            self.files[m] = fd
            if unfinished:
                self.marked[os.fstat(fd).st_ino] = name
                if self.owned is not None:          # the PC may give a removed file's number again
                    self.owned.discard(os.fstat(fd).st_ino)
            self.most = max(self.most, len(self.files))
            return m
        if n == 2:
            os.close(self.fd(a[0]))
            del self.files[a[0]]
            return 0
        if n == 3 and a[0] == 0 and self.rows is not None and not self.piped:
            return -16
        if n == 3:
            sys.stdout.flush()
            return put(a[1], os.read(0 if a[0] == 0 else self.fd(a[0]), min(a[2], 4096)))
        if n == 4:
            data = bytes(self.uc.mem_read(a[1], min(a[2], 4096)))
            if a[0] in (1, 2):
                if a[0] == 1:
                    sys.stdout.buffer.write(data)
                else:
                    sys.stdout.flush()      # in the order in which it was written
                    sys.stderr.buffer.write(data)
                    sys.stderr.flush()
                return len(data)
            return os.write(self.fd(a[0]), data)
        if n == 5 and a[0] == int(os.environ.get("TAKEN", 0)):
            return -5
        if n == 5:
            at = struct.unpack("<q", self.uc.mem_read(a[1], 8))[0]
            put(a[1], struct.pack("<q", os.lseek(self.fd(a[0]), at, a[2])))
            return 0
        if n == 7:
            return self.stat(os.stat(path(a[0], a[1])), a[2], a[3])
        if n == 6:
            return self.stat(os.fstat(self.fd(a[0])), a[1], a[2])
        if n == 14:
            os.fsync(self.fd(a[0]))
            return 0
        if n in (15, 16):               # a date; an open file's mode and date
            sec, nsec = a[2:4]
            if nsec not in (0x3fffffff, 0x3ffffffe) and (nsec > 999999999 or sec > 0x7fffffff):
                return -22
            at = path(a[0], a[1]) if n == 15 else self.fd(a[0])
            if n == 16 and fcntl.fcntl(at, fcntl.F_GETFL) & 3 == os.O_RDONLY:
                return -13
            if n == 16 and a[1] != 0xffffffff:
                os.fchmod(at, a[1] & 0o777)     # as SOS: no set-uid, set-gid or sticky
            if nsec != 0x3ffffffe:
                os.utime(at, ns=(time.time_ns() if nsec == 0x3fffffff else sec * 10**9 + nsec,) * 2)
            return 0
        if n == 8:
            os.stat(path(a[0], a[1]))
            return 0 if os.access(path(a[0], a[1]), a[2]) else -13
        if n in (9, 11, 12, 13):
            if n == 9 and any(self.same(fd, path(a[0], a[1])) for fd in self.files.values()):
                return -16              # SOS removes no file that is open
            {9: os.unlink, 11: lambda p: os.mkdir(p, a[2]), 12: os.rmdir, 13: lambda p: os.chmod(p, a[2])}[n](path(a[0], a[1]))
            return 0
        if n in (10, 18):
            flags = a[3] & ~0xffff if n == 18 else 0
            old, new = path(a[0], a[1]), path(a[2], a[3] - flags)
            like = bytes(self.uc.mem_read(a[2] + a[3] - flags, flags >> 24)).decode()
            if flags & 0xffffff & ~0x30000 or "/" in like or like in (".", ".."):
                return -22
            ino = os.stat(old).st_ino
            if flags & 0x20000 and ino not in self.marks():
                return -116
            if flags & 0x10000 and os.path.exists(new):
                return -17
            if any(self.same(fd, new) and not self.same(fd, old) for fd in self.files.values()):
                return -16              # nor replaces one
            if like:                    # the mode of a file beside the new name (the owner is the same here)
                was = os.lstat(os.path.join(os.path.dirname(new), like)).st_mode
                if not stat.S_ISREG(was) or not stat.S_ISREG(os.lstat(old).st_mode):
                    return -21 if stat.S_ISDIR(was) or os.path.isdir(old) else -22
                os.chmod(old, was & 0o777)
            os.rename(old, new)
            self.marked.pop(ino, None)
            return 0
        if n == 17:                     # an unfinished file is done, or goes
            at = path(a[0], a[1])
            ino = os.stat(at).st_ino
            if a[2] > 1 or ino not in self.marks():
                return -22 if a[2] > 1 else -116
            if a[2]:
                os.unlink(at)
            del self.marked[ino]
            return 0
        if n == 19:                     # a date and a mode, if it is still that one
            ino, gen, card, mode, sec, nsec, flags = struct.unpack("<7I", self.uc.mem_read(a[2], 28)) if a[3] == 28 else (0,) * 7
            if not card or flags & ~1 or (flags and mode == 0xffffffff):
                return -22
            at = path(a[0], a[1])
            s = os.stat(at)
            if (ino, gen, card) != (s.st_ino & 0xffffffff, 0, self.card):
                return -116
            if nsec != 0x3ffffffe:
                os.utime(at, ns=(time.time_ns() if nsec == 0x3fffffff else sec * 10**9 + nsec,) * 2)
            if mode != 0xffffffff:
                os.chmod(at, mode & (s.st_mode if flags else 0o777) & 0o777)
            return 0
        if n in (24, 25) and os.environ.get("SOS_OLD"):
            return -38
        if n == 25 and a[3] & ~1:
            return -22
        if n == 25:                     # an unfinished file takes an open one's mode, and its owner with THEIRS
            mode = os.fstat(self.fd(a[2])).st_mode
            if os.stat(path(a[0], a[1])).st_ino not in self.marks():
                return -116
            if any(self.same(fd, path(a[0], a[1])) for fd in self.files.values()):
                return -16
            os.chmod(path(a[0], a[1]), mode & (0o777 if a[3] & 1 else 0o755))
            if self.owned is not None:
                was, ino = os.fstat(self.fd(a[2])).st_ino, os.stat(path(a[0], a[1])).st_ino
                (self.owned.add if was in self.owned else self.owned.discard)(ino)
            return 0
        if n == 24:                     # a file goes, if it is still that one
            at = path(a[0], a[1])
            if a[3] not in (12, 32):
                return -22
            ino, gen, card = struct.unpack("<3I", self.uc.mem_read(a[2], 12))
            if not card:
                return -22
            if (ino, gen, card) != (os.stat(at).st_ino & 0xffffffff, 0, self.card):
                return -116
            if a[3] == 32:              # and as it was
                nsec, sec, size = struct.unpack("<IqQ", self.uc.mem_read(a[2] + 12, 20))
                if (sec * 10**9 + nsec, size) != (os.stat(at).st_mtime_ns, os.stat(at).st_size):
                    return -116
            if os.path.isdir(at):
                return -21
            if any(self.same(fd, at) for fd in self.files.values()):
                return -16
            os.unlink(at)
            return 0
        if n == 23:
            os.mkdir(path(a[0], a[1]), a[2] & 0xffff)
            self.stat(os.stat(path(a[0], a[1])), a[3], a[2] >> 16)
            return min(a[2] >> 16, 48)
        if n == 47:                     # nobody watches
            return -25
        if n == 20:
            if len(self.dirs) == 2:
                return -24
            m = next(i for i in range(2) if i not in self.dirs)
            self.dirs[m] = sorted(os.scandir(path(a[0], a[1])), key=lambda e: e.name)
            return m
        if n == 21:
            left, out = self.dirs[a[0]], b""
            while left:
                name = left[0].name.encode() + b"\0"
                size = (4 + len(name) + 3) & ~3
                if len(out) + size > a[2]:
                    break
                out += struct.pack("<HBB", size, 4, 4 if left[0].is_dir() else 8) + name.ljust(size - 4, b"\0")
                left.pop(0)
            return put(a[1], out)
        if n == 22:
            del self.dirs[a[0]]
            return 0
        if n == 31:
            if a[0] == 0 and self.keys is not None:      # with a screen there is a person, or a pipe
                return int(not self.piped)
            return int(a[0] < 3 and os.isatty(a[0]))
        if n == 32:
            here = os.environ.get("IN", "/").encode() + b"\0"
            return put(a[0], here) if a[1] >= len(here) else -34
        if self.keys is None and n == 37:
            return -25                          # no terminal to open it on
        if self.keys is not None:
            if 37 <= n <= 40:
                return self.screen(n, a)
            if n == 33 and os.environ.get("NO_TIME"):
                return -11
            if n in (33, 34):
                return put(a[0], struct.pack("<q", self.clock)) * 0
            if n == 35:
                self.clock += a[1] << 32 | a[0]
                return 0
        if n == 33:
            put(a[0], struct.pack("<q", time.time_ns() // 1000))
            return 0
        if n == 34:
            put(a[0], struct.pack("<q", time.monotonic_ns() // 1000))
            return 0
        if n == 35:
            time.sleep((a[1] << 32 | a[0]) / 1e6)
            return 0
        if n == 36:
            put(a[0], struct.pack("<II", self.heap, self.low))
            self.use = a[1] if a[2] == 12 else 0
            if os.environ.get("SOS_OLD"):
                return 0
            return self.opened(0) if a[3] == HEAP_ASKS else self.opened(self.low) * 0
        if n == 48 and not os.environ.get("SOS_OLD"):
            if a[0] & 0xFFFFFFFF > self.low:
                self.refused = max(self.refused, (a[0] & 0xFFFFFFFF) - self.low)
                return -12
            self.asked += 1
            return self.opened(a[0])
        if n == 53 and not os.environ.get("SOS_OLD"):
            if not 1 <= a[1] <= 200:
                return -22
            print("log:", bytes(self.uc.mem_read(a[0], a[1])).decode(errors="replace"), file=sys.stderr, flush=True)
            return 0
        if n == 52 and not os.environ.get("SOS_OLD"):       # for a key; FAIL=52:1:5 is a board whose check failed
            return put(a[0], os.urandom(min(a[1], 256)))
        if n == 49 and not os.environ.get("SOS_OLD"):       # its output is cut: said at the end
            self.cut_output = True
            return 0
        return -38

    EXIT = 30


if __name__ == "__main__":
    if len(sys.argv) < 4:
        sys.exit(__doc__)
    program = Program(sys.argv[1], sys.argv[2], sys.argv[3:])
    if program.lines:                   # only then: a program that never makes a call doesn't let Python get to it
        signal.signal(signal.SIGTERM, lambda *_: sys.exit(143))
    try:
        ended = program.run()
    finally:
        program.end_line()
    for unfinished in program.marks().values():
        os.unlink(unfinished)
    if ended and program.cut_output:
        print("its output is cut", file=sys.stderr)
    if program.owned is not None:
        print("theirs:", *sorted(name for ino, name in program.here().items() if ino in program.owned), file=sys.stderr)
    if program.dcp:
        print(f"{program.dcp.used} instructions for the coprocessor", file=sys.stderr)
    sys.exit(ended)
