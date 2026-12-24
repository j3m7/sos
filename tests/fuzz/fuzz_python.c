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
// Input: [mode][when], then the source text.
//   mode, bits 0-1: the heap, 16 to 128 KB
//         bit 2:    collect at almost every allocation (gc.threshold()), for a missed root
//         bits 3-4: at the when-th poll nothing, KeyboardInterrupt or an abort
// Every script is aborted after POLLS_MAX polls. FPY_DEBUG=1 prints the script's output.

#include <pthread.h>
#include <semaphore.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fuzz.h"
#include "python/py_run.h"

#define POLLS_MAX 4000ul
#define STACK (128 * 1024)              // for 24 KB on the board: the sanitizers' frames are larger
#define STACK_SPARE (256 * 1024)        // what C may use past the limit: more is a missing check
#define STRESS "import gc\ngc.threshold(64)\n"

typedef struct {
    char *src, *heap;
    size_t len, heap_len;
    unsigned long polls, stop_at;
    py_stop_t stop;
    unsigned sum;
    bool debug;
} job_t;

static void write_text(void *ctx, const char *s, size_t len, bool err) {
    job_t *j = ctx;
    (void)err;
    for (size_t i = 0; i < len; i++) {              // the text must be readable
        j->sum += (unsigned char)s[i];
    }
    if (j->debug) {
        fwrite(s, 1, len, stdout);
    }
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
    const py_ops_t ops = {write_text, poll, j};
    py_result_t r = py_run(j->src, j->len, "f.py", j->heap, j->heap_len, STACK, &ops);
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

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    unsigned mode = fuzz_byte(&data, &size), when = fuzz_byte(&data, &size);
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
// Mutations of text: half are libFuzzer's own, half put a word of Python somewhere, repeat a line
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
    if (size < 4 || seed & 1) {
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
