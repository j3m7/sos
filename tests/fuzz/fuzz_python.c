// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Any Python script, through src/python/py_run.c with the real MicroPython (lib/micropython) and
// SOS's configuration: the lexer, the parser, the compiler, the interpreter and its modules (json,
// re, struct, heapq, ...) on a small heap and a small C stack, as on core 1, with a stop at a
// chosen moment.
//
// The sanitizers and MicroPython's asserts are the oracle. Under ASan the collector poisons what
// is free or past an object's size (py/gc.c, SOS-CHANGES.md), so an access from one object into
// the next is seen too. A script may end in any way but these.
//
// Input: [mode][when], then the source text, or with bit 5 of mode a program: bytes that choose
// statements over eight variables (make_program() below). There an object's own methods change the
// containers while C code is using them, which text changed at random hardly ever does.
//   mode, bits 0-1: the heap, 16 to 128 KB
//         bit 2:    collect at almost every allocation (gc.threshold()), for a missed root
//         bits 3-4: at the when-th poll nothing, KeyboardInterrupt or an abort
// Every script is aborted after POLLS_MAX polls. FPY_DEBUG=1 prints the script and its output.

#include <pthread.h>
#include <semaphore.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fuzz.h"
#include "python/py_run.h"

#define POLLS_MAX 16000ul
#define STACK (128 * 1024)              // for 24 KB on the board: the sanitizers' frames are larger
#define STACK_SPARE (256 * 1024)        // what C may use past the limit: more is a missing check
#define PROGRAM_MAX 16384u
#define STRESS "import gc\ngc.threshold(64)\n"

typedef struct {
    char *src, *heap;
    size_t len, heap_len;
    unsigned long polls, stop_at;
    py_stop_t stop;
    unsigned sum;
    bool debug;
} job_t;

static void write_text(void *ctx, const char *s, size_t len, py_text_t err) {
    job_t *j = ctx;
    (void)err;
    for (size_t i = 0; i < len; i++) {              // the text must be readable
        j->sum += (unsigned char)s[i];
    }
    if (j->debug) {
        fwrite(s, 1, len, stdout);
    }
}

// `import` finds no file.
static const char *no_file(void *ctx, const char *path, py_kind_t *kind) {
    (void)ctx;
    (void)path;
    *kind = PY_IS_NOTHING;
    return NULL;
}

static uint32_t seed(void *ctx) {
    (void)ctx;
    return 1;
}

static py_stop_t poll(void *ctx) {
    job_t *j = ctx;
    if (++j->polls >= POLLS_MAX) {
        return PY_ABORT;
    }
    return j->stop_at && j->polls >= j->stop_at ? j->stop : PY_GO;
}

static job_t *next;                     // the scripts' thread's: it lives on, since making one takes
static sem_t go, done;                  // longer than a short script

static void run(job_t *j) {
    const py_ops_t ops = {write_text, poll, NULL, no_file, seed, j};
    py_result_t r = py_run(&(py_script_t){.name = "f.py", .code = j->src, .code_len = j->len}, j->heap, j->heap_len, STACK, &ops, NULL);
    if (j->debug) {
        printf("[result %d, %lu polls]\n", r, j->polls);
    }
}

static void *scripts(void *arg) {
    (void)arg;
    for (;;) {
        if (sem_wait(&go) == 0) {
            run(next);
            sem_post(&done);
        }
    }
    return NULL;
}

static void start(void) {
    pthread_attr_t attr;
    pthread_t thread;
    if (sem_init(&go, 0, 0) || sem_init(&done, 0, 0) || pthread_attr_init(&attr) ||
        pthread_attr_setstacksize(&attr, STACK + STACK_SPARE) ||
        pthread_create(&thread, &attr, scripts, NULL) || pthread_detach(thread)) {
        abort();
    }
    pthread_attr_destroy(&attr);
}

// A program's fixed start. X's methods each run the next entry of `acts` (once each), then answer.
static const char prelude[] =
    "import array, heapq, io, json, math, re, struct\n"
    "from collections import deque, OrderedDict, namedtuple\n"
    "acts = []\n"
    "def act(r):\n"
    " if acts:\n"
    "  f = acts.pop()\n"
    "  try: f()\n"
    "  except Exception: pass\n"
    " return r\n"
    "class X:\n"
    " def __init__(s, n=0): s.n = n\n"
    " def __eq__(s, o): return act(s.n & 1)\n"
    " def __lt__(s, o): return act(s.n & 1)\n"
    " def __gt__(s, o): return act(s.n & 1)\n"
    " def __hash__(s): return act(s.n & 3)\n"
    " def __bool__(s): return act(True)\n"
    " def __len__(s): return act(s.n)\n"
    " def __iter__(s): return iter(act([s.n, 1, 2] * 9))\n"
    " def __getitem__(s, i): return act(i)\n"
    " def __contains__(s, i): return act(True)\n"
    " def __int__(s): return act(s.n)\n"
    " def __float__(s): return act(1.5)\n"
    " def __repr__(s): return act('X')\n"
    " def __str__(s): return act('x')\n"
    " def __add__(s, o): return act(o)\n"
    " def __radd__(s, o): return act(o)\n"
    " def __call__(s, *a, **k): return act(a[0] if a else s.n)\n"
    " def keys(s): return act(['a', 'b%d' % s.n])\n"
    " def __enter__(s): return act(s)\n"
    " def __exit__(s, *a): act(0)\n"
    "class L(list): pass\n"
    "class T(tuple):\n def __init__(s, *a): act(0); s.x = s\n"
    "class I(int): pass\n"
    "class S(io.StringIO): pass\n"
    "class D(dict):\n def __getattr__(s, n): return act(n)\n"
    "class C:\n def __del__(s): act(0)\n"
    "def f(*a, **k): return act(len(a) + len(k))\n"
    "def g(n):\n for i in range(n): yield act(i)\n"
    "a = [X(i) for i in range(9)]; b = {X(i): [i] for i in range(9)}; c = bytearray(40); d = X(2)\n"
    "e = {X(1), 2, 'k'}; h = deque([1, X(3)], 9); i = array.array('H', range(9)); j = io.BytesIO(b'abc')\n";

// $: one of the variables; #: a number; @: one of the types and functions of `callables`.
static const char *const makes[] = {
    "[$, $, $]", "[X(#) for z in range(20)]", "{X(#): $, X(#): $, 'a': $}", "{X(#), X(#), 1}", "($, $)",
    "bytearray(#)", "bytearray(range(99))", "array.array('H', [1, 2, 3] * 9)", "array.array('d', 5)",
    "deque($, #)", "deque((), 5)", "OrderedDict([($, $), ('q', 1)])", "X(#)", "io.StringIO('abc\\nd')",
    "io.BytesIO(b'abc')", "T($)", "I(#)", "S('[1, 2]')", "D(a=1)", "C()", "L($)", "'abc' * 9", "b'ab' * 9",
    "g(#)", "iter($)", "frozenset($)", "range(#, #, #)", "{'a%d' % z: z for z in range(30)}", "f", "slice(#, #)",
    "namedtuple('N', 'a b')($, $)", "re.compile('(a|b)*?c')", "#", "1.5", "$", "@", "super(T, $)", "$.__class__",
    "enumerate($)", "zip($, $)", "map(@, $)", "filter(@, $)", "reversed($)", "dict($)", "$.items()", "$.keys()",
};
static const char *const uses[] = {
    "$ == $", "$ < $", "$ > $", "$ in $", "$ + $", "$ * #", "$ | $", "$ & $", "$ - $", "$ ^ $", "$ % $", "-$", "~$",
    "len($)", "hash($)", "repr($)", "str($)", "bool($)", "int($)", "float($)", "list($)", "tuple($)", "set($)",
    "dict($)", "bytes($)", "sum($)", "min($)", "max($, key=$)", "sorted($, key=$)", "any($)", "all($)", "next($)",
    "isinstance($, @)", "divmod($, $)", "abs($)", "round($, #)", "@($)", "@($, $)", "$[#]", "$[$]", "$[#:#]",
    "$[#:#:#]", "$.append($)", "$.extend($)", "$.insert(#, $)", "$.pop()", "$.pop(#)", "$.pop($)", "$.popitem()",
    "$.popleft()", "$.appendleft($)", "$.clear()", "$.sort()", "$.sort(key=$)", "$.sort(reverse=$)", "$.reverse()",
    "$.index($)", "$.index($, #)", "$.count($)", "$.remove($)", "$.copy()", "$.update($)", "$.get($)",
    "$.setdefault($, $)", "$.add($)", "$.discard($)", "$.union($)", "$.intersection($)", "$.difference_update($)",
    "$.issubset($)", "$.join($)", "$.split($, #)", "$.rsplit($, #)", "$.replace($, $)", "$.find($, #)", "$.format($, $)",
    "$.center(#)", "$.encode()", "$.decode()", "$.splitlines()", "$.startswith($, #)", "$.partition($)", "$.strip($)",
    "$.read(#)", "$.write($)", "$.seek(#)", "$.seek(#, #)", "$.readinto($, #)", "$.getvalue()", "$.close()",
    "$.readline()", "$.flush()", "$.to_bytes(#, 'big')", "int.from_bytes($, 'little')", "$.send($)", "$.throw($)",
    "f(*$, *$)", "f(**$, **$)", "f(*$, **$, z=$)", "f(*$, *[1] * 40)", "heapq.heapify($)", "heapq.heappush($, $)",
    "heapq.heappop($)", "json.dumps($)", "json.loads($)", "json.load($)", "struct.pack('H3sf', $, $, $)",
    "struct.pack_into('HH', $, #, $, $)", "struct.unpack_from('HH', $, #)", "struct.unpack('4H', $)",
    "re.sub('(a)', $, 'abca')", "re.match('(a|b)*', $)", "$.match($)", "$.sub($, $)", "'%5s%r%d' % ($, $, $)",
    "'%#d'.format($)", "'{:>{}}'.format($, #)", "'{0!r:<9}'.format($)", "math.floor($)", "math.isclose($, $)",
    "pow($, $, $)", "getattr($, 'a')", "setattr($, 'n', $)", "delattr($, 'n')", "dir($)", "type('N', ($,), $)",
    "type($)($)", "dict.fromkeys($, $)", "D.fromkeys($)", "exec($)", "eval($)", "$($)", "$($, k=$)", "print($)",
    "T.__init__($)", "list.append($, $)", "str.upper($)", "dict.update($, $)", "bytearray.extend($, $)",
};
static const char *const changes[] = {
    "$[#] = $", "$[$] = $", "$[#:#] = $", "$[#:] = $", "del $[#]", "del $[#:#]", "del $[$]", "$ += $", "$ *= #", "$ |= $",
    "$ -= $", "$ &= $", "$.n = $", "del $.n", "$.__class__ = @", "X.__eq__ = $", "T.__call__ = $", "X.__new__ = $",
    "for z in $: act(0)", "for z in $: $.append(z)", "for z in range(1500): $ = [$]", "for z in range(1500): $ = ($,)",
    "for z in range(700): $ = {1: $}", "z, *y = $", "z, y = $", "with $ as z: $", "acts.append(lambda: $.clear())",
    "raise $", "import gc; gc.collect()", "z = [[] for y in range(200)]",
};
static const char *const callables[] = {
    "list", "tuple", "dict", "set", "frozenset", "bytes", "bytearray", "str", "int", "float", "bool", "type", "object",
    "deque", "OrderedDict", "X", "L", "T", "I", "D", "f", "len", "iter", "repr", "hash", "sum", "max", "sorted", "enumerate",
    "reversed", "range", "slice", "property", "staticmethod", "io.StringIO", "io.BytesIO", "super", "next", "abs", "id",
};
// The largest are where this build's sizes end: the board's are 32 bits.
#if UINTPTR_MAX > UINT32_MAX
#define BITS(on64, on32) on64
#else
#define BITS(on64, on32) on32
#endif
static const char *const numbers[] = {
    "0", "1", "2", "3", "5", "9", "17", "40", "200", "5000", "-1", "-2", "-9", "255", "65535", "1 << 30", "1 << 31", "1 << 32",
    BITS("1 << 61", "1 << 29"), BITS("(1 << 61) - 1", "(1 << 29) - 1"), BITS("(1 << 62) - 1", "(1 << 30) - 1"),
    BITS("1 << 62", "1 << 28"), BITS("(1 << 63) - 1", "(1 << 31) - 1"), "1 << 63", "1 << 64",
    BITS("-1 << 62", "-1 << 30"), BITS("-1 << 63", "-1 << 31"),
    "None", "True", "1.5",
};
#define PICK(table) table[fuzz_byte(data, size) % (sizeof(table) / sizeof(table[0]))]

typedef struct {
    char *text;
    size_t len;
} text_t;

static void put(text_t *t, const char *s) {
    size_t n = strlen(s);
    if (t->len + n < PROGRAM_MAX) {
        memcpy(t->text + t->len, s, n);
        t->len += n;
    }
}

static void put_form(text_t *t, const char *form, const uint8_t **data, size_t *size) {
    char one[2] = "";
    for (; *form; form++) {
        if (*form == '$') {
            one[0] = "abcdehij"[fuzz_byte(data, size) & 7];
            put(t, one);
        } else if (*form == '#' && form[1] != 'd') {            // not in a format
            put(t, "(");
            put(t, PICK(numbers));
            put(t, ")");
        } else if (*form == '@') {
            put(t, PICK(callables));
        } else {
            one[0] = *form;
            put(t, one);
        }
    }
}

// Statements, each in its own try, between them entries for `acts`.
static void make_program(text_t *t, const uint8_t **data, size_t *size) {
    put(t, prelude);
    while (*size && t->len < PROGRAM_MAX - 512) {
        unsigned what = fuzz_byte(data, size);
        bool later = (what & 7) >= 5;                           // an act: what a method does then
        put(t, later ? "def z():\n global a, b, c, d, e, h, i, j\n " : "try:\n ");
        if ((what >> 3 & 3) == 0) {
            put_form(t, "$ = ", data, size);
            put_form(t, PICK(makes), data, size);
        } else if ((what >> 3 & 3) == 1) {
            put_form(t, PICK(changes), data, size);
        } else {
            put_form(t, PICK(uses), data, size);
        }
        put(t, later ? "\nacts.append(z)\n" : "\nexcept Exception: pass\n");
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    static char program[PROGRAM_MAX];
    unsigned mode = fuzz_byte(&data, &size), when = fuzz_byte(&data, &size);
    if (mode & 32) {
        text_t t = {program, 0};
        make_program(&t, &data, &size);
        data = (const uint8_t *)program;
        size = t.len;
    }
    size_t pre = mode & 4 ? sizeof(STRESS) - 1 : 0;
    job_t j = {
        .len = pre + size,
        .heap_len = (size_t)16384 << (mode & 3),
        .stop_at = (mode >> 3 & 3) == 0 ? 0 : 1 + when * (when / 16 + 1ul),
        .stop = mode & 8 ? PY_INTERRUPT : PY_ABORT,
        .debug = getenv("FPY_DEBUG") != NULL,
    };
    j.src = malloc(j.len + 1);                      // both their own blocks, so ASan sees the ends
    j.heap = malloc(j.heap_len);
    if (!j.src || !j.heap) {
        abort();
    }
    memcpy(j.src, STRESS, pre);
    if (size) {
        memcpy(j.src + pre, data, size);
    }
    memset(j.heap, 0xa5, j.heap_len);
    if (j.debug) {
        printf("%.*s\n----\n", (int)j.len, j.src);
        fflush(stdout);
    }

    if (!next) {
        start();
    }
    next = &j;
    sem_post(&go);
    while (sem_wait(&done)) {
    }
    free(j.src);
    free(j.heap);
    return 0;
}

#ifdef FUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION
// Mutations of text (a program's bytes are left to libFuzzer): half are libFuzzer's own, half put a word of Python somewhere, repeat a line
// or replace a word, since bytes changed at random are mostly syntax errors.
size_t LLVMFuzzerMutate(uint8_t *data, size_t size, size_t max);
size_t LLVMFuzzerCustomMutator(uint8_t *data, size_t size, size_t max, unsigned seed);

static const char *const words[] = {
    " and ", " as ", "\nassert ", " async ", " await ", "\nbreak\n", "\nclass A:\n ", "\nclass B(A):\n ",
    "\ncontinue\n", "\ndef f(*a, **k):\n ", "\ndel ", " else ", "\nelse:\n ", "\nexcept:\n ",
    "\nexcept Exception as e:\n ", "\nfinally:\n ", "\nfor x in ", " for x in ", "\nfrom x import *\n",
    "\nglobal x\n", "\nif ", " if ", " in ", " is ", "lambda x: ", "\nnonlocal x\n", " not ", " or ",
    "\npass\n", "\nraise ", "\nreturn ", "\ntry:\n ", "\nwhile ", "\nwith ", "yield ", "yield from ",
    " := ", "**", "//", "<<", ">>", "->", "*x", "@x\n", "f'{x!r:>{y}}'", "b'\\xff'", "'''", "\\\n",
    "[::-1]", "[1:]", "[-1]", "()", "[]", "{}", "(x,)", "{x: x}", "{x}", "[x for x in y]",
    "0", "1", "-1", "255", "65536", "1 << 30", "1 << 62", "1 << 63", "1 << 64", "1e308", "0.0",
    "float('nan')", "float('inf')", "None", "True", "...", "NotImplemented",
    "\n def __init__(s, *a):\n  ", "\n def __new__(c, *a):\n  ", "\n def __call__(s, *a):\n  ",
    "\n def __eq__(s, o):\n  ", "\n def __lt__(s, o):\n  ", "\n def __hash__(s):\n  ",
    "\n def __repr__(s):\n  ", "\n def __len__(s):\n  ", "\n def __iter__(s):\n  ",
    "\n def __next__(s):\n  ", "\n def __getitem__(s, i):\n  ", "\n def __setitem__(s, i, v):\n  ",
    "\n def __getattr__(s, n):\n  ", "\n def __setattr__(s, n, v):\n  ", "\n def __contains__(s, v):\n  ",
    "\n def __enter__(s):\n  ", "\n def __exit__(s, *a):\n  ", "\n def __add__(s, o):\n  ",
    "\n def __radd__(s, o):\n  ", "\n def __int__(s):\n  ", "\n def __bool__(s):\n  ",
    "\n def __del__(s):\n  ", "\n def __get__(s, *a):\n  ", "\n def __set__(s, *a):\n  ",
    "super()", "type(x)", "print(x)", "len(x)", "iter(x)", "next(x)", "list(x)", "tuple(x)", "dict(x)",
    "set(x)", "frozenset(x)", "sorted(x)", "reversed(x)", "enumerate(x)", "zip(x, y)", "map(f, x)",
    "filter(f, x)", "sum(x)", "min(x)", "max(x)", "any(x)", "all(x)", "range(9)", "slice(1, 9, 2)",
    "bytes(x)", "bytearray(9)", "str(x)", "repr(x)", "hash(x)", "int(x, 16)", "float(x)", "complex(1, 2)",
    "divmod(x, y)", "pow(2, 99, 7)", "round(x, 2)", "isinstance(x, A)", "issubclass(A, B)",
    "getattr(x, 'y', 1)", "setattr(x, 'y', 1)", "delattr(x, 'y')", "hasattr(x, 'y')", "dir(x)",
    "eval('x')", "exec('x = 1')", "globals()", "locals()", "property(f)", "classmethod(f)",
    "staticmethod(f)", "object()", ".append(x)", ".extend(x)", ".insert(1, x)", ".pop()", ".clear()",
    ".sort()", ".sort(key=f)", ".remove(x)", ".index(x)", ".count(x)", ".copy()", ".update(x)",
    ".items()", ".keys()", ".values()", ".setdefault(x, 1)", ".popitem()", ".fromkeys(x)", ".add(x)",
    ".discard(x)", ".join(x)", ".split(',', 2)", ".rsplit(',', 2)", ".replace('a', 'bb')",
    ".find('a')", ".format(x)", ".strip()", ".partition('a')", ".encode()", ".decode()", ".center(9)",
    ".to_bytes(9, 'big')", ".send(1)", ".throw(ValueError)", ".close()", ".__dict__", ".__class__",
    "\nimport array\n", "array.array('i', [1])", "\nimport struct\n", "struct.pack('<hI', 1, 2)",
    "struct.unpack('3sH', x)", "struct.pack_into('b', x, 1, 2)", "\nimport re\n", "re.compile('(a|b)*c')",
    "re.match('a+?', 'aab').group(0)", "re.sub('a', f, 'ab')", "\nimport json\n", "json.loads('[1]')",
    "json.dumps(x)", "\nimport io\n", "io.StringIO('a')", "io.BytesIO(b'a')", ".seek(9)", ".write(x)",
    ".read(9)", ".readline()", ".getvalue()", "\nimport heapq\n", "heapq.heappush(x, 1)",
    "heapq.heappop(x)", "heapq.heapify(x)", "\nimport math\n", "math.sqrt(x)", "\nimport random\n",
    "random.randrange(9)", "\nimport binascii\n", "binascii.a2b_base64(x)", "binascii.hexlify(x)",
    "\nfrom collections import *\n", "deque((), 9)", "namedtuple('N', 'a b')", "OrderedDict()",
    "\nimport gc\n", "gc.collect()", "\nimport sys\n", "sys.exit(1)", "sys.modules", "\nimport errno\n",
    "\nimport micropython\n", "micropython.const(1)", "micropython.heap_lock()", "micropython.opt_level(3)",
};

static bool is_word(uint8_t c) {
    return c == '_' || c >= 0x80 || (c >= '0' && c <= '9') || ((c | 32) >= 'a' && (c | 32) <= 'z');
}

static unsigned rnd(unsigned *seed, size_t below) {
    *seed = *seed * 1103515245u + 12345u;
    return (unsigned)((*seed >> 8) % below);
}

// Puts add[0..n) in place of data[at..at + cut).
static size_t splice(uint8_t *data, size_t size, size_t max, size_t at, size_t cut, const void *add, size_t n) {
    if (size - cut + n > max) {
        return size;
    }
    memmove(data + at + n, data + at + cut, size - at - cut);
    memcpy(data + at, add, n);
    return size - cut + n;
}

size_t LLVMFuzzerCustomMutator(uint8_t *data, size_t size, size_t max, unsigned seed) {
    if (size < 4 || seed & 1 || data[0] & 32) {
        return LLVMFuzzerMutate(data, size, max);
    }
    unsigned how = rnd(&seed, 4);
    size_t at = 2 + rnd(&seed, size - 1);           // past mode and when; size: the end
    const char *w = words[rnd(&seed, sizeof(words) / sizeof(words[0]))];
    if (how == 0) {
        return splice(data, size, max, at, 0, w, strlen(w));
    }
    if (how == 1) {                                 // the word at `at` becomes another
        size_t end = at;
        while (at > 2 && is_word(data[at - 1])) {
            at--;
        }
        while (end < size && is_word(data[end])) {
            end++;
        }
        return splice(data, size, max, at, end - at, w, strlen(w));
    }
    size_t from = 2 + rnd(&seed, size - 2), end = from;     // a line, copied elsewhere or to a word's place
    while (from > 2 && data[from - 1] != '\n') {
        from--;
    }
    while (end < size && data[end] != '\n') {
        end++;
    }
    uint8_t line[128];
    size_t n = end - from < sizeof(line) - 1 ? end - from : sizeof(line) - 1;
    memcpy(line, data + from, n);
    if (how == 2) {                                 // whole, at a line's start
        line[n++] = '\n';
        while (at > 2 && data[at - 1] != '\n') {
            at--;
        }
    }
    return splice(data, size, max, at, 0, line, n);
}
#endif
