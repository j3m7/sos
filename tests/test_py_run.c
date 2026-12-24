// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/python/py_run.c with the real MicroPython (docs/design/micropython.md §5, §6): what a script
// prints and how it ends, that a stop gets through, that nothing carries over, that running out of
// memory or stack is an error and not a crash, and that §6's list can't be reached.

#include <stdint.h>
#include <stdlib.h>

#include "python/py_run.h"
#include "test.h"

#define HEAP (4 * 1024 * 1024)
#if defined(__SANITIZE_ADDRESS__) || (defined(__has_feature) && __has_feature(address_sanitizer))
#define STACK (256 * 1024)          // the sanitizers' frames are several times the usual
#else
#define STACK (32 * 1024)
#endif

static char out[4096], err[4096];
static size_t out_len, err_len;
static unsigned long polls, interrupt_at, abort_at;     // which poll asks for it; 0: never

static void write_text(void *ctx, const char *s, size_t len, bool is_err) {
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

static const py_ops_t ops = {write_text, poll, NULL};

static py_result_t run_in(const char *src, size_t heap_len) {
    out_len = err_len = 0;
    out[0] = err[0] = '\0';
    polls = 0;
    char *heap = malloc(heap_len);      // its own block, so ASan sees a byte past either end
    memset(heap, 0xa5, heap_len);
    py_result_t r = py_run(src, strlen(src), "t.py", heap, heap_len, STACK, &ops);
    free(heap);
    return r;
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
    PRINTS("import sys\nprint(sys.platform, sys.implementation.name)", "sos micropython\n");
    // The version is the copy's, not SOS's repository's nor today's (py/makeversionhdr.py).
    PRINTS("import sys\nprint(sys.version.split('; ')[1])", "MicroPython v1.29.0 on 2026-08-24\n");
    PRINTS("", "");
}

TEST(endings) {
    FAILS("open('/etc/passwd')", "OSError: open: no files in this build");
    FAILS("x = 1\nx.y", "AttributeError: ");
    CHECK(strstr(err, "File \"t.py\", line 2"));
    FAILS("def f(:\n", "SyntaxError: ");
    PRINTS("import sys\nprint('a')\nsys.exit()\nprint('b')", "a\n");
    PRINTS("raise SystemExit(0)", "");
    CHECK_EQ(run("raise SystemExit(3)"), PY_FAILED);
    CHECK_STR(err, "");
    CHECK_EQ(run("raise SystemExit('no such host')"), PY_FAILED);
    CHECK_STR(err, "no such host\n");
    // An exception whose own text raises, and one whose text loops until the abort.
    CHECK_EQ(run("class E(Exception):\n def __repr__(s): raise ValueError\nraise E"), PY_FAILED);
    abort_at = 1000;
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
    PRINTS("print('next')", "next\n");
}

TEST(nothing_carries_over) {
    PRINTS("import json\nx = 1", "");
    FAILS("print(x)", "NameError: ");
    PRINTS("import sys\nprint(len(sys.modules), sys.argv, sys.path)", "0 [] ['']\n");
}

TEST(memory_runs_out) {
    interrupt_at = abort_at = 0;
    FAILS("a = []\nwhile True: a.append(bytearray(1000))", "MemoryError: ");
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
    PRINTS("a = [[[1, (2, {3: 4})]]]\nprint(a == [[[1, (2, {3: 4})]]], a < [[[2]]], hash((1, (2,))) == hash((1, (2,))))",
           "True True True\n");
}

// §6's list, from inside a script.
TEST(raw_memory_is_out_of_reach) {
    static const char *const modules[] = {"uctypes", "machine", "marshal", "_thread", "ctypes",
                                          "rp2", "gc_raw", "asyncio"};
    for (size_t i = 0; i < sizeof(modules) / sizeof(modules[0]); i++) {
        char src[64];
        snprintf(src, sizeof(src), "import %s", modules[i]);
        FAILS(src, "ImportError: ");
    }
    static const char *const names[] = {"memoryview", "compile", "execfile"};
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        FAILS(names[i], "NameError: ");
    }
    PRINTS("import micropython as m\n"
           "print([n for n in ('schedule', 'RingIO', 'viper', 'native', 'asm_thumb') if hasattr(m, n)])", "[]\n");
    PRINTS("import sys\nprint(hasattr(sys, 'settrace'), hasattr((lambda: 0), '__code__'))", "False False\n");
    FAILS("import micropython\n@micropython.native\ndef f(): pass", "");
    FAILS("import micropython\n@micropython.viper\ndef f(): return ptr32(0)[0]", "");
    static const char codes[] = "OPS";
    for (size_t i = 0; codes[i]; i++) {
        char src[96];
        snprintf(src, sizeof(src), "import struct\nstruct.unpack('%c', bytes(8))", codes[i]);
        FAILS(src, "");
        snprintf(src, sizeof(src), "import array\narray.array('%c', bytes(8))", codes[i]);
        FAILS(src, "");
    }
}

TEST_MAIN(RUN(scripts_run); RUN(endings); RUN(a_stop_gets_through); RUN(nothing_carries_over);
          RUN(memory_runs_out); RUN(the_stack_runs_out); RUN(nesting_is_an_error);
          RUN(raw_memory_is_out_of_reach);)
