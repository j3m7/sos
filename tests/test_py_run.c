// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/python/py_run.c with the real MicroPython (docs/design/micropython.md §5, §6): what a script
// prints and how it ends, that a stop gets through, that nothing carries over, that running out of
// memory or stack is an error and not a crash, and that §6's list can't be reached. Each script runs
// on a stack a little larger than its limit, as on core 1, so a missing check overflows it.

#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>

#include "python/py_run.h"
#include "test.h"

#define HEAP (4 * 1024 * 1024)
#if defined(__SANITIZE_ADDRESS__) || (defined(__has_feature) && __has_feature(address_sanitizer))
#define STACK (256 * 1024)          // the sanitizers' frames are several times the usual
#define STACK_SPARE (256 * 1024)
#else
#define STACK (24 * 1024)
#define STACK_SPARE (24 * 1024)     // the host's libc wants some of it
#endif

static char out[65536], err[65536];         // a deep traceback is long
static size_t out_len, err_len;
static unsigned long polls, interrupt_at, abort_at;     // which poll asks for it; 0: never

static void write_text(void *ctx, const char *s, size_t len, py_text_t what) {
    const bool is_err = what == PY_REPORT;
    (void)ctx;
    char *to = is_err ? err : out;
    size_t *n = is_err ? &err_len : &out_len;
    size_t room = sizeof(out) - 1 - *n;
    if (len > room) {
        len = room;
    }
    memcpy(to + *n, s, len);
    *n += len;
    to[*n] = '\0';
}

static py_stop_t poll(void *ctx) {
    (void)ctx;
    polls++;
    if (abort_at && polls >= abort_at) {
        return PY_ABORT;
    }
    return interrupt_at && polls >= interrupt_at ? PY_INTERRUPT : PY_GO;
}

// The script as a file: `file` in pieces of file_piece bytes, failing at file_fails_at if that isn't 0.
// A module's comes from `modules`: no text is a directory, "!" one that can't be looked at.
static const struct { const char *path, *text; } *modules;
static const char *reading;                 // the module's text being read
static unsigned looks;                      // calls of stat
static const char *file;
static size_t file_at, file_piece, file_fails_at;

static const char *stat_file(void *ctx, const char *path, py_kind_t *kind) {
    (void)ctx;
    looks++;
    *kind = PY_IS_NOTHING;
    for (size_t i = 0; modules && modules[i].path; i++) {
        if (!strcmp(modules[i].path, path)) {
            reading = modules[i].text;
            if (reading && !strcmp(reading, "!")) {
                return "not permitted";
            }
            *kind = reading ? PY_IS_FILE : PY_IS_DIR;
        }
    }
    return NULL;
}

static const char *read_file(void *ctx, const char *path, uint32_t offset, const unsigned char **data,
                             size_t *len) {
    (void)ctx;
    static unsigned char piece[64];             // as the mailbox's payload: overwritten by the next one
    memset(piece, '?', sizeof(piece));
    if (path) {
        CHECK(offset <= strlen(reading));
        *len = strnlen(reading + offset, 7);
        memcpy(piece, reading + offset, *len);
        *data = piece;
        return NULL;
    }
    CHECK_EQ(offset, file_at);
    if (file_fails_at && file_at >= file_fails_at) {
        return "card error";
    }
    *len = strlen(file + file_at);
    if (*len > file_piece) {
        *len = file_piece;
    }
    memcpy(piece, file + file_at, *len);
    file_at += *len;
    *data = piece;
    return NULL;
}

static uint32_t seed_value = 1;
static uint32_t seed(void *ctx) {
    (void)ctx;
    return seed_value;
}

static const py_ops_t ops = {write_text, poll, read_file, stat_file, seed, NULL};
static const char *args;                        // sys.argv[1..]
static size_t args_len, heap_used;
static const char *script_name = "t.py";

typedef struct {
    const char *src;
    char *heap;
    size_t heap_len;
    py_result_t result;
} job_t;

static void *job(void *arg) {
    job_t *j = arg;
    j->result = py_run(&(py_script_t){script_name, j->src, j->src ? strlen(j->src) : 0, args, args_len,
                                      {"/home/ann/lib", "/var/python/lib"}, NULL},
                       j->heap, j->heap_len, STACK, &ops, &heap_used);
    return NULL;
}

static py_result_t run_in(const char *src, size_t heap_len) {
    out_len = err_len = 0;
    out[0] = err[0] = '\0';
    polls = 0;
    char *heap = malloc(heap_len);      // its own block, so ASan sees a byte past either end
    memset(heap, 0xa5, heap_len);
    job_t j = {src, heap, heap_len, PY_FAILED};
    pthread_attr_t attr;
    pthread_t thread;
    if (pthread_attr_init(&attr) || pthread_attr_setstacksize(&attr, STACK + STACK_SPARE) ||
        pthread_create(&thread, &attr, job, &j) || pthread_join(thread, NULL)) {
        abort();
    }
    pthread_attr_destroy(&attr);
    free(heap);
    return j.result;
}

static py_result_t run(const char *src) {
    interrupt_at = abort_at = 0;
    return run_in(src, HEAP);
}

#define CHECK_STR(actual, expected) do {                                                    \
    test_checks++;                                                                          \
    if (strcmp(actual, expected)) {                                                         \
        test_failures++;                                                                    \
        printf("%s:%d: %s: got \"%s\", expected \"%s\"\n", __FILE__, __LINE__, test_current,  \
               actual, expected);                                                           \
    }                                                                                       \
} while (0)
#define PRINTS(src, text) do { CHECK_EQ(run(src), PY_DONE); CHECK_STR(out, text); CHECK_STR(err, ""); } while (0)
// The script fails, and the report's last line starts with `what`.
#define FAILS(src, what) do { CHECK_EQ(run(src), PY_FAILED); CHECK(strstr(err, "\n" what)); } while (0)

TEST(scripts_run) {
    PRINTS("print('hello', 1 + 2)", "hello 3\n");
    PRINTS("print(0.1 + 0.2, 2 ** 100)", "0.30000000000000004 1267650600228229401496703205376\n");
    PRINTS("class A:\n def __init__(s, x): s.x = x\n"
           "print(sum(a.x for a in [A(1), A(2)]))", "3\n");
    PRINTS("import json, re, binascii, heapq, math, struct\n"
           "print(json.loads('{\"a\": [1, null]}'), re.match('a(b+)', 'abbc').group(1),\n"
           "      binascii.hexlify(b'\\x01\\xff'), math.floor(2.5), struct.pack('<H', 258))",
           "{'a': [1, None]} bb b'01ff' 2 b'\\x02\\x01'\n");
    PRINTS("import math\nprint(math.lgamma(1.0), round(math.lgamma(10.0), 6))", "0.0 12.801827\n");
    PRINTS("import sys\nprint(sys.platform, sys.implementation.name)", "sos micropython\n");
    // The version is the copy's, not SOS's repository's nor today's (py/makeversionhdr.py).
    PRINTS("import sys\nprint(sys.version.split('; ')[1])", "MicroPython v1.29.0 on 2026-08-24\n");
    PRINTS("", "");
}

static py_result_t run_file(const char *text, size_t piece, size_t fails_at) {
    file = text;
    file_at = 0;
    file_piece = piece;
    file_fails_at = fails_at;
    return run(NULL);
}

TEST(a_file_comes_in_pieces) {
    const char *text = "#!/sys/bin/python\nx = 'pieces'\nfor i in range(2):\n    print(x, i)";
    for (size_t piece = 1; piece <= 64; piece += 7) {
        CHECK_EQ(run_file(text, piece, 0), PY_DONE);
        CHECK_STR(out, "pieces 0\npieces 1\n");
    }
    CHECK_EQ(run_file("", 8, 0), PY_DONE);
    // A file that can't be read to its end doesn't run, though what came is a whole program.
    CHECK_EQ(run_file("print('no')\nprint('more')\n", 12, 12), PY_FAILED);
    CHECK_STR(out, "");
    CHECK(strstr(err, "OSError: card error"));
    // A stop gets through between two pieces.
    file = text;
    file_at = file_fails_at = 0;
    file_piece = 1;
    interrupt_at = 5;
    CHECK_EQ(run_in(NULL, HEAP), PY_STOPPED);
    CHECK(file_at < 10);
}

TEST(modules_are_found) {
    static const __typeof__(*modules) card[] = {
        {"/a/one.py", "print('one', __name__, __file__)\nimport two\nx = two.y + 1\n"},
        {"/home/ann/lib/two.py", "y = 41"},                     // no newline at its end
        {"/var/python/lib/two.py", "y = 0"},                    // hidden by the user's
        {"/var/python/lib/pack", NULL},
        {"/var/python/lib/pack/__init__.py", "from . import sub\nfrom .sub import f\n"},
        {"/var/python/lib/pack/sub.py", "def f(): return 'sub'\n"},
        {"/a/bare", NULL}, {"/a/bare/m.py", "v = 5\n"},
        {"/a/json.py", "print('not this one')\n"}, {"/a/math.py", "print('nor this')\n"},
        {"/a/ring.py", "import ring2\nz = 1\n"}, {"/a/ring2.py", "import ring\nw = 2\n"},
        {"/a/bad.py", "x = = 1\n"}, {"/a/fails.py", "n = 1\n1/0\n"}, {"/a/shut.py", "!"},
        {"//here.py", "h = 1"}, {"wd.py", "h = 2"},
        {NULL, NULL},
    };
    modules = card;
    script_name = "/a/f.py";
    const char *ok = "import one, one, pack, bare.m, json, math, ring, sys\n"
                     "print(one.x, pack.f(), pack.sub.__name__, bare.m.v, json.dumps([1]), ring.ring2.w)\n"
                     "print(sys.path)";
    CHECK_EQ(run_file(ok, 9, 0), PY_DONE);
    CHECK_STR(err, "");
    CHECK_STR(out, "one one /a/one.py\n42 sub pack.sub 5 [1] 2\n['/a', '/home/ann/lib', '/var/python/lib']\n");
    // A failure says where, and the module isn't left half made.
    CHECK_EQ(run_file("try: import fails\nexcept ZeroDivisionError: pass\nimport sys\n"
                      "print('fails' in sys.modules)\nimport bad", 9, 0), PY_FAILED);
    CHECK_STR(out, "False\n");
    CHECK(strstr(err, "File \"/a/bad.py\", line 1") && strstr(err, "SyntaxError"));
    CHECK_EQ(run_file("import nothing", 9, 0), PY_FAILED);
    CHECK(strstr(err, "ImportError: no module named 'nothing'"));
    CHECK_EQ(run_file("import shut", 9, 0), PY_FAILED);
    CHECK(strstr(err, "OSError: /a/shut.py: not permitted"));
    // A built-in module doesn't ask the card.
    looks = 0;
    CHECK_EQ(run_file("import json, re, sys, gc", 9, 0), PY_DONE);
    CHECK_EQ(looks, 0);
    // The root's directory; and for code, the working directory.
    script_name = "/f.py";
    CHECK_EQ(run_file("import here", 9, 0), PY_DONE);
    script_name = "-e";
    PRINTS("import wd, sys\nprint(wd.h, sys.path[-1] == '')", "2 True\n");
    FAILS("import sys\nsys.path = ['/a/one.py\\0']\nimport x", "ImportError: ");
    // A stop gets through a long search.
    interrupt_at = 50;
    looks = 0;
    CHECK_EQ(run_in("import sys\nsys.path = ['/x'] * 5000\nimport x", HEAP), PY_STOPPED);
    CHECK(looks < 100);
    interrupt_at = 0;
    script_name = "t.py";
    modules = NULL;
}

TEST(argv_and_the_heap_used) {
    static const char words[] = "one\0two words\0";
    args = words;
    args_len = sizeof(words);                   // the last, empty one too
    PRINTS("import sys\nprint(sys.argv)", "['t.py', 'one', 'two words', '']\n");
    args_len = 0;
    PRINTS("import sys\nprint(sys.argv)", "['t.py']\n");
    CHECK(heap_used > 0 && heap_used < 100000);
    PRINTS("x = bytearray(1000000)", "");
    CHECK(heap_used >= 1000000 && heap_used < 1100000);
}

TEST(more_objects_than_the_collector_has_room_for) {
    // Its stack has 256 entries: wide, and deep.
    PRINTS("import gc\nx = [[i, [i]] for i in range(3000)]\ny = []\nfor i in range(3000): y = [y, i]\n"
           "for i in range(3): gc.collect(); z = [bytearray(50) for i in range(500)]\n"
           "print(sum(a[0] + a[1][0] for a in x) == 2999 * 3000)\nn = 0\nwhile y: y = y[0]; n += 1\nprint(n)", "True\n3000\n");
}

TEST(random_is_seeded_on_import) {
    // (Its state outlives a run here; on the board it is cleared with core 1's statics.)
    PRINTS("import random\nrandom.seed(5)\na = random.random()\nrandom.seed(5)\nprint(a == random.random())", "True\n");
    PRINTS("import random\nrandom.seed()\nprint(0 <= random.random() < 1)", "True\n");
}

TEST(endings) {
    FAILS("open('/etc/passwd')", "OSError: open: no files in this build");
    FAILS("x = 1\nx.y", "AttributeError: ");
    CHECK(strstr(err, "File \"t.py\", line 2"));
    FAILS("def f(:\n", "SyntaxError: ");
    PRINTS("import sys\nprint('a')\nsys.exit()\nprint('b')", "a\n");
    PRINTS("raise SystemExit(0)", "");
    PRINTS("raise SystemExit(False)", "");
    PRINTS("raise SystemExit((1 << 100) - (1 << 100))", "");
    CHECK_EQ(run("raise SystemExit(3)"), PY_FAILED);
    CHECK_STR(err, "exit status 3\n");
    CHECK_EQ(run("raise SystemExit('no such host')"), PY_FAILED);
    CHECK_STR(err, "no such host\n");
    // An exception whose own text raises, and one whose text loops until the abort.
    CHECK_EQ(run("class E(Exception):\n def __repr__(s): raise ValueError\nraise E"), PY_FAILED);
    abort_at = 1000;
    CHECK_EQ(run_in("class E(Exception):\n def __repr__(s):\n  while True: pass\nraise E", HEAP), PY_STOPPED);
    // Interrupted while the text is made: stopped, not failed.
    abort_at = 0;
    interrupt_at = 1000;
    CHECK_EQ(run_in("class E(Exception):\n def __repr__(s):\n  while True: pass\nraise E", HEAP), PY_STOPPED);
}

TEST(a_stop_gets_through) {
    abort_at = 0;
    interrupt_at = 1000;
    CHECK_EQ(run_in("while True: pass", HEAP), PY_STOPPED);
    CHECK(strstr(err, "KeyboardInterrupt: "));
    CHECK_EQ(run_in("try:\n while True: pass\nfinally: print('closed')", HEAP), PY_STOPPED);
    CHECK_STR(out, "closed\n");
    // Caught: it's raised once, and the script goes on to its end.
    CHECK_EQ(run_in("try:\n while True: pass\nexcept KeyboardInterrupt: print('caught')\n"
                    "for i in range(5000): pass\nprint('end')", HEAP), PY_DONE);
    CHECK_STR(out, "caught\nend\n");
    // One that swallows everything: only the abort ends it.
    abort_at = 5000;
    CHECK_EQ(run_in("while True:\n try:\n  while True: pass\n except BaseException: print('no')", HEAP),
             PY_STOPPED);
    CHECK_STR(out, "no\n");
    CHECK_STR(err, "");
    // In a finally, and in a function called from C.
    CHECK_EQ(run_in("try: pass\nfinally:\n while True: pass", HEAP), PY_STOPPED);
    CHECK_EQ(run_in("def f(x):\n while True: pass\nsorted([2, 1], key=f)", HEAP), PY_STOPPED);
    // No loop anywhere: ten calls of ten calls, and so on.
    interrupt_at = 1000;
    abort_at = 0;
    CHECK_EQ(run_in("def f0(): pass\nfor i in range(9): exec('def f%d():' % (i + 1) + ' f%d();' % i * 10)\nf9()",
                    HEAP), PY_STOPPED);
    CHECK(strstr(err, "KeyboardInterrupt: "));
    PRINTS("print('next')", "next\n");
}

TEST(nothing_carries_over) {
    PRINTS("import json\nx = 1", "");
    FAILS("print(x)", "NameError: ");
    PRINTS("import sys\nprint(len(sys.modules), sys.argv, sys.path)", "0 ['t.py'] ['/home/ann/lib', '/var/python/lib', '']\n");
}

TEST(memory_runs_out) {
    interrupt_at = abort_at = 0;
    CHECK_EQ(run("a = []\nwhile True: a.append(bytearray(1000))"), PY_FAILED);
    CHECK(strstr(err, "MemoryError: "));        // perhaps with no memory left for the lines above it
    CHECK_EQ(run_in("print(1)", PY_HEAP_MIN - 1), PY_NO_HEAP);
    // Every heap size from the smallest: it ends, one way or the other.
    unsigned done = 0, failed = 0;
    for (size_t n = PY_HEAP_MIN; n < 40 * 1024; n += 96) {
        py_result_t r = run_in("import json\nclass A: pass\n"
                               "l = [json.dumps({'k': [i, str(i) * 3]}) for i in range(60)]\n"
                               "d = {}\nfor s in l: d[s] = json.loads(s)\nprint(len(d))", n);
        CHECK(r == PY_DONE || r == PY_FAILED);
        if (r == PY_DONE) {
            CHECK_STR(out, "60\n");
        }
        done += r == PY_DONE;
        failed += r == PY_FAILED;
    }
    CHECK(done > 0 && failed > 0);
}

TEST(the_stack_runs_out) {
    FAILS("def f(n): return f(n + 1)\nf(0)", "RuntimeError: ");
    FAILS("class A:\n def __repr__(s): return repr(s)\nrepr(A())", "RuntimeError: ");
    FAILS("import re\nre.match('(a|b)*', 'ab' * 20000)", "RuntimeError: ");
    PRINTS("def f(n): return f(n + 1)\ntry: f(0)\nexcept RuntimeError: print('ok')", "ok\n");
}

// The collector runs while the compiler holds the parse tree, at many heap sizes.
TEST(the_parse_tree_is_kept) {
    static char src[16 * 1024];
    size_t n = 0;
    for (int i = 0; i < 300; i++) {
        n += (size_t)snprintf(src + n, sizeof(src) - n, "def f%d(a, b=%d): return a + b\n", i, i);
    }
    snprintf(src + n, sizeof(src) - n, "print(f299(1))\n");
    interrupt_at = abort_at = 0;
    for (size_t heap = 60 * 1024; heap < 200 * 1024; heap += 4096) {
        if (run_in(src, heap) == PY_DONE) {
            CHECK_STR(out, "300\n");
        } else {
            CHECK(strstr(err, "MemoryError: "));
        }
    }
}

// Nesting that C code walks by recursion (lib/micropython/SOS-CHANGES.md). Without the
// checks each of these overflows the stack.
TEST(nesting_is_an_error) {
#define N "5000"
    FAILS("eval('[' * " N " + ']' * " N ")", "RuntimeError: ");
    FAILS("import re\nre.compile('(' * " N " + 'a' + ')' * " N ")", "RuntimeError: ");
#define NEST(start, step, use) "a = " start "\nb = " start "\nfor i in range(5000):\n a = " step("a") "\n b = " step("b") "\n" use
#define LIST(x) "[" x "]"
#define TUPLE(x) "(" x ",)"
#define DICT(x) "{1: " x "}"
    FAILS(NEST("[]", LIST, "a == b"), "RuntimeError: ");
    FAILS(NEST("[1]", LIST, "a < b"), "RuntimeError: ");
    FAILS(NEST("()", TUPLE, "hash(a)"), "RuntimeError: ");
    FAILS(NEST("()", TUPLE, "a > b"), "RuntimeError: ");
    FAILS(NEST("{}", DICT, "a == b"), "RuntimeError: ");
    FAILS("class A: pass\nclass B: pass\nfor i in range(5000):\n class A(A, B): pass\n"
          "isinstance(A(), int)", "RuntimeError: ");
    FAILS("exec('if ' + '(' * 9000 + 'x' + ' or y)' * 9000 + ': pass')", "RuntimeError: ");
    FAILS("exec('[' * 9000 + 'a' + ']' * 9000 + ' = 1')", "RuntimeError: ");
    FAILS("exec('del ' + '(' * 9000 + 'a' + ',)' * 9000)", "RuntimeError: ");
    FAILS("t = '(' * 9000 + '1' + ',)' * 9000\nexec('a = ' + t + '\\nb = ' + t)", "RuntimeError: ");
    FAILS("a = frozenset()\nfor i in range(5000): a = frozenset([a])\nhash(a)", "RuntimeError: ");
    FAILS("class C: pass\nC.__call__ = C()\nC()()", "RuntimeError: ");
    FAILS("class C: pass\nC.__new__ = C\nC()", "RuntimeError: ");
    PRINTS("a = [[[1, (2, {3: 4})]]]\nprint(a == [[[1, (2, {3: 4})]]], a < [[[2]]], hash((1, (2,))) == hash((1, (2,))))",
           "True True True\n");
}

// Sizes that only just wrap: the board's are 32 bits, the PC's usually 64.
#if UINTPTR_MAX > UINT32_MAX
#define BITS(on64, on32) on64
#else
#define BITS(on64, on32) on32
#endif

TEST(sizes_that_do_not_fit) {
    FAILS("[1, 2] * ((1 << " BITS("60", "29") ") + 1)", "MemoryError: ");
    FAILS("(1, 2) * ((1 << " BITS("60", "29") ") + 1)", "MemoryError: ");
    FAILS("(b'x' * 65536) * ((1 << " BITS("48", "16") ") + 1)", "MemoryError: ");
    FAILS("from collections import deque\ndeque((), 1 << " BITS("61", "30") ")", "MemoryError: ");
    FAILS("import io\ns = io.BytesIO(b'abc')\ns.seek((1 << " BITS("63", "31") ") - 1)\ns.write(b'A' * 100)", "MemoryError: ");
    FAILS("import struct\nstruct.pack_into('" BITS("4000000000000000000x4000000000000000000x", "1000000000x1000000000x1000000000x") "', bytearray(8), 0)",
          "ValueError: ");
    FAILS("import struct\nstruct.unpack_from('i', bytes(8), 1 << " BITS("61", "30") ")", "ValueError: ");
    FAILS("'%999999999999d' % 1", "ValueError: ");
    PRINTS("import struct\nb = bytearray(8)\nstruct.pack_into('>Hx3sB', b, 1, 258, b'ab', 9)\n"
           "print(b, struct.unpack('>Hx3sB', b[1:]), struct.calcsize('b2i3h'), struct.calcsize('<bi'))",
           "bytearray(b'\\x00\\x01\\x02\\x00ab\\x00\\t') (258, b'ab\\x00', 9) 18 5\n");
    PRINTS("print(range(9)[2:7:2], range(9, 0, -3)[1:], range(5)[-1], list(range(9)[::3]), range(0)[:])",
           "range(2, 7, 2) range(6, 0, -3) 4 [0, 3, 6] range(0, 0)\n");
    PRINTS("print(len(range(5)), len(range(5, 0, -2)), len(range(3, 3)), len(range(0, 7, 3)))", "5 3 0 3\n");
}

// __len__ says one thing and the iterator does another.
TEST(lengths_are_only_hints) {
#define LEN(n, items) "class L:\n def __len__(s): return " n "\n def __iter__(s): return iter([65] * " items ")\n"
    PRINTS(LEN("1", "1000") "print(len(bytearray(L())), bytearray(L())[999])", "1000 65\n");
    PRINTS(LEN("9", "2") "import array\nprint(bytearray(L()), array.array('i', L()))", "bytearray(b'AA') array('i', [65, 65])\n");
    PRINTS("def f(*a): print(len(a))\n" LEN("-390", "60") "f(*L(), *[1] * 400)", "460\n");
    PRINTS("class G:\n def keys(s): return ['k%d' % i for i in range(15)]\n def __getitem__(s, k): return 1\n"
           "def f(**k): print(len(k))\nf(**G(), **{'z%d' % i: i for i in range(500)})\nf(**G(), x=1, y=2)", "515\n17\n");
}

// A container changed by the code of its own items, while C is walking it.
TEST(containers_change_in_use) {
#define CLEARS(op, more) "class K:\n def __hash__(s): return 1\n def " op "(s, o): c.clear(); return " more "\n"
    FAILS(CLEARS("__eq__", "False") "c = {}\nfor i in range(20): c[K()] = i", "RuntimeError: ");
    FAILS(CLEARS("__eq__", "False") "c = set()\nfor i in range(20): c.add(K())", "RuntimeError: ");
    PRINTS(CLEARS("__eq__", "False") "c = [K() for i in range(99)]\nprint(c == [1] * 99, c.count(1))", "False 0\n");
    PRINTS(CLEARS("__eq__", "True") "c = [K() for i in range(99)]\nprint(c.count(1))", "1\n");
    FAILS("import heapq\n" CLEARS("__lt__", "True") "c = [K() for i in range(99)]\nheapq.heapify(c)", "RuntimeError: ");
    PRINTS("c = [5, 3, 1, 4] * 100\ndef k(x):\n c.append(0)\n return x\n"
           "c.sort(key=k)\nprint(len(c), c[0], c[-1])", "400 1 5\n");
    PRINTS("c = [2, 1]\ntry: c.sort(key=lambda x: x.y)\nexcept AttributeError: print(c)", "[2, 1]\n");
    PRINTS("class H:\n def __hash__(s): c.clear(); return 1\nc = {i: [i] for i in range(50)}\n"
           "c[H()] = 1\nprint(len(c))", "1\n");
}

// Only int() and float() call them, as in CPython for __int__.
TEST(no_code_inside_a_conversion) {
#define NUM "class I:\n def __int__(s): return 1\n def __float__(s): return 2.5\n"
    PRINTS(NUM "print(int(I()), float(I()))", "1 2.5\n");
    FAILS(NUM "[1, 2][I()]", "TypeError: ");
    FAILS(NUM "bytearray(4).append(I())", "TypeError: ");
    FAILS(NUM "import struct\nstruct.pack('f', I())", "TypeError: ");
    PRINTS("class S(int): pass\nclass F(float): pass\nimport math\n"
           "print([1, 2][S(1)], 'ab' * S(2), math.sqrt(F(4.0)))", "2 abab 2.0\n");
}

// An instance of a script's class is never taken for its C base.
TEST(classes_of_builtin_types) {
    FAILS("import io, json\nclass S(io.StringIO): pass\njson.load(S('[1]'))", "OSError: ");
    PRINTS("import io\nclass S(io.StringIO): pass\ns = S('abc')\nprint(s.getvalue())", "abc\n");
    FAILS("class S(int): pass\nlen(S(5))", "TypeError: ");
    FAILS("class T(tuple):\n def __init__(s, x): (1, 2) < s\nT((1, 2))", "TypeError: ");
    FAILS("import io\ns = io.BytesIO(b'a')\ns.close()\ns.seek(0, 2)", "ValueError: ");
    FAILS("import micropython\nmicropython.heap_unlock()", "RuntimeError: ");
}

// Reported to MicroPython by others, and fixed here before a release of theirs has it.
TEST(known_upstream) {
    PRINTS("import re\nk = []\ndef f(m): k.append(m); return 'x'\nre.sub('a(b)', f, 'abab')\n"
           "def g(n): return n and g(n - 1)\ng(5)\nprint(k[0].group(1), re.sub('a(b)', r'\\1', 'abab'))", "None bb\n");
    FAILS("eval('a\\\\\\n')", "SyntaxError: ");
    FAILS("eval('1\\\\\\n')", "SyntaxError: ");
    PRINTS("print(eval('1'), eval('2 + 3 # x'), eval('4,\\n\\n'), eval('(5,\\n6)'))", "1 5 (4,) (5, 6)\n");
    PRINTS("print(__build_class__(lambda: 1, 'C'))", "<class 'C'>\n");
    PRINTS("print('abc'.center(-5), 'a,b,c'.rsplit(',', 1 << " BITS("61", "30") "), 'a,b,c'.rsplit(',', 1), ''.rsplit(','))",
           "abc ['a', 'b', 'c'] ['a,b', 'c'] ['']\n");
    FAILS("import sys\nclass M: pass\nm = M()\nm.__dict__ = 5\nsys.modules['mm'] = m\nfrom mm import *", "TypeError: ");
    PRINTS("import sys\nclass M: pass\nm = M()\nm.__all__ = ['a', 'b']\nm.a = 1\nm.b = 2\nsys.modules['mm'] = m\n"
           "from mm import *\nprint(a, b)", "1 2\n");
    FAILS("import io\nclass F(io.StringIO):\n def __init__(self, n):\n  self = n\n  super().__init__('a')\nF(3)", "TypeError: ");
    FAILS("import io\nclass F(io.StringIO):\n def __init__(self): self.i = super().__init__\nF.__init__(3)", "TypeError: ");
    PRINTS("l = [1, 2, 3, 4, 5]\nl[4:] = l\nb = bytearray(b'abcd')\nb[1:2] = b\nprint(l, b)",
           "[1, 2, 3, 4, 1, 2, 3, 4, 5] bytearray(b'aabcdcd')\n");
    PRINTS("print('a\\nb\\r'.splitlines(), divmod(-(1 << 62), -1), b'x\\xe2'.decode('utf-8', 'ignore')[:1], '\u00e9a'[0])",
           "['a', 'b'] (4611686018427387904, 0) x \u00e9\n");
    FAILS("class T(str): pass\nT.upper([])", "TypeError: ");
    PRINTS("class T(str): pass\nprint(T.upper(T('ab')), T('a b').split())", "AB ['a', 'b']\n");
    PRINTS("class P:\n @classmethod\n def n(c): return c.__name__\n def m(s): return 1\n"
           "class Q(P):\n @classmethod\n def n(c): return super().n() + '!'\n def m(s): return super().m() + 1\n"
           "print(Q.n(), Q().m())", "Q! 2\n");
}

// §6's list, from inside a script.
TEST(raw_memory_is_out_of_reach) {
    static const char *const absent[] = {"uctypes", "machine", "marshal", "_thread", "asyncio",
                                         "select"};
    for (size_t i = 0; i < sizeof(absent) / sizeof(absent[0]); i++) {
        char src[64];
        snprintf(src, sizeof(src), "import %s", absent[i]);
        FAILS(src, "ImportError: ");
    }
    static const char *const names[] = {"memoryview", "compile", "execfile"};
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        FAILS(names[i], "NameError: ");
    }
    PRINTS("import micropython as m\n"
           "print([n for n in ('schedule', 'RingIO', 'viper', 'native', 'asm_thumb') if hasattr(m, n)])", "[]\n");
    PRINTS("import sys\nprint(hasattr(sys, 'settrace'), hasattr((lambda: 0), '__code__'))", "False False\n");
    FAILS("import micropython\n@micropython.native\ndef f(): pass", "SyntaxError: ");
    FAILS("import micropython\n@micropython.viper\ndef f(): return ptr32(0)[0]", "SyntaxError: ");
    static const char codes[] = "OPS";
    for (size_t i = 0; codes[i]; i++) {
        char src[96];
        snprintf(src, sizeof(src), "import struct\nstruct.unpack('%c', bytes(8))", codes[i]);
        FAILS(src, "ValueError: ");
        snprintf(src, sizeof(src), "import array\narray.array('%c', bytes(8))", codes[i]);
        FAILS(src, "ValueError: ");
    }
}

TEST_MAIN(RUN(scripts_run); RUN(a_file_comes_in_pieces); RUN(modules_are_found);
          RUN(argv_and_the_heap_used);
          RUN(random_is_seeded_on_import); RUN(more_objects_than_the_collector_has_room_for);
          RUN(endings); RUN(a_stop_gets_through); RUN(nothing_carries_over);
          RUN(memory_runs_out); RUN(the_stack_runs_out); RUN(the_parse_tree_is_kept);
          RUN(nesting_is_an_error); RUN(sizes_that_do_not_fit); RUN(lengths_are_only_hints);
          RUN(containers_change_in_use); RUN(no_code_inside_a_conversion); RUN(classes_of_builtin_types);
          RUN(known_upstream);
          RUN(raw_memory_is_out_of_reach);)
