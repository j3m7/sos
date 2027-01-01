// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The Python prompt: src/python/py_run.c's session and py_complete.c with the real MicroPython
// (docs/design/micropython.md §5, §7). Lines over one set of variables, statements over several lines, and that
// after an error, a Ctrl-C or an abort anywhere in a line the next lines run as if nothing had been.

#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>

#include "python/py_run.h"
#include "test.h"

#define HEAP (1024 * 1024)
#if defined(__SANITIZE_ADDRESS__) || (defined(__has_feature) && __has_feature(address_sanitizer))
#define STACK (256 * 1024)          // the sanitizers' frames are several times the usual
#define STACK_SPARE (256 * 1024)
#else
#define STACK (24 * 1024)
#define STACK_SPARE (24 * 1024)
#endif

// What is typed, one string a line. In front of a line: CTRL_C drops what is unfinished, TAB asks for names,
// STOP is the line that gets the stop of stop_at.
#define CTRL_C "\x03"
#define TAB "\t"
#define STOP "\x01"
static const char *const *typed;

static char out[65536], err[4096], names[4096];
static size_t out_len, err_len, names_room = sizeof(names);
static unsigned long polls, stop_at;        // the poll of the STOP line that asks for it; 0: never
static py_stop_t stop_is;                   // and what it asks for
static bool stopping, stopped;

static void put(char *to, size_t cap, size_t *n, const char *s, size_t len) {
    if (len > cap - 1 - *n) {
        len = cap - 1 - *n;
    }
    memcpy(to + *n, s, len);
    *n += len;
    to[*n] = '\0';
}

static void write_text(void *ctx, const char *s, size_t len, py_text_t what) {
    (void)ctx;
    if (what == PY_REPORT) {
        put(err, sizeof(err), &err_len, s, len);
    } else {
        put(out, sizeof(out), &out_len, s, len);
    }
}

static py_stop_t poll(void *ctx) {
    (void)ctx;
    if (!stopping || !stop_at || ++polls < stop_at) {
        return PY_GO;
    }
    stopped = true;
    return stop_is;
}

static const char *stat_file(void *ctx, const char *path, py_kind_t *kind) {
    (void)ctx;
    *kind = !strcmp(path, "slow.py") ? PY_IS_FILE : PY_IS_NOTHING;
    return NULL;
}

static const char *read_file(void *ctx, const char *path, uint32_t offset, const unsigned char **data,
                             size_t *len) {
    (void)ctx;
    (void)path;
    static const char text[] = "x = 'module'\ndef f(n):\n global x\n x = n\n return [i for i in range(n)]\nf(9)\n";
    *data = (const unsigned char *)text + offset;
    *len = strnlen(text + offset, 16);
    return NULL;
}

static uint32_t seed(void *ctx) {
    (void)ctx;
    return 1;
}

static py_next_t next(void *ctx, const char **text, bool *reset) {
    (void)ctx;
    const char *s = *typed;
    if (!s) {
        return PY_QUIT;
    }
    typed++;
    *reset = *s == *CTRL_C;
    stopping = *s == *STOP;
    *text = s + (*reset || stopping || *s == *TAB);
    return *s == *TAB ? PY_TAB : PY_LINE;
}

static void done(void *ctx, bool more) {
    (void)ctx;
    stopping = false;
    put(out, sizeof(out), &out_len, more ? "." : ">", 1);
}

static char *room(void *ctx, size_t *cap) {
    (void)ctx;
    *cap = names_room;
    return names;
}

static void named(void *ctx, size_t len) {
    (void)ctx;
    for (size_t at = 0; at < len; at += strlen(names + at) + 1) {
        put(out, sizeof(out), &out_len, names + at, strlen(names + at));
        put(out, sizeof(out), &out_len, " ", 1);
    }
}

static const py_ops_t ops = {write_text, poll, read_file, stat_file, seed, NULL};
static const py_prompt_t prompt = {next, done, room, named};

typedef struct {
    char *heap;
    size_t heap_len;
    py_result_t result;
} job_t;

static void *job(void *arg) {
    job_t *j = arg;
    j->result = py_run(&(py_script_t){.name = "", .code = "", .prompt = &prompt}, j->heap, j->heap_len, STACK, &ops,
                       NULL);
    return NULL;
}

static py_result_t type_in(const char *const *lines, size_t heap_len) {
    typed = lines;
    out_len = err_len = 0;
    out[0] = err[0] = '\0';
    polls = 0;
    stopping = stopped = false;
    char *heap = malloc(heap_len);      // its own block, so ASan sees a byte past either end
    memset(heap, 0xa5, heap_len);
    job_t j = {heap, heap_len, PY_FAILED};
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

#define CHECK_STR(actual, expected) do {                                                    \
    test_checks++;                                                                          \
    if (strcmp(actual, expected)) {                                                         \
        test_failures++;                                                                    \
        printf("%s:%d: %s: got \"%s\", expected \"%s\"\n", __FILE__, __LINE__, test_current,  \
               actual, expected);                                                           \
    }                                                                                       \
} while (0)
#define LINES(...) ((const char *const[]){__VA_ARGS__, NULL})
#define SHOWS(text, ...) do {                                                               \
    CHECK_EQ(type_in(LINES(__VA_ARGS__), HEAP), PY_DONE);                                   \
    CHECK_STR(out, text);                                                                   \
    CHECK_STR(err, "");                                                                     \
} while (0)

TEST(values_and_variables) {
    SHOWS(">42\n>'a\\x1bb'\n>>", "x = 41", "x + 1", "'a\\x1bb'", "None");
    SHOWS("3\n>6\n>", "1 + 2", "_ * 2");
    SHOWS("1\n2\n>", "1; 2");
    SHOWS(">>> >", "", "   ", "# nothing", "print(end=' ')");
    SHOWS(">[] ['']\n>", "import sys", "print(sys.path[:-1], sys.argv)");
    SHOWS(">[0, 1]\n>", "import slow", "slow.f(2)");
}

TEST(statements_over_lines) {
    SHOWS("...>3\n>", "def f(a):", "  b = a + 1", "  return b", "", "f(2)");
    SHOWS("..0\n1\n>", "for i in range(2):", "  i", "   ");
    SHOWS(".3\n>", "(1 +", "2)");
    SHOWS("..'a\\n  \\nb'\n>", "'''a", "  ", "b'''");
    SHOWS(".3\n>", "1 + \\", "2");
    SHOWS(">...>1\n>", "same = lambda f: f", "@same", "def g():", "  return 1", "", "g()");
    // What a comment holds doesn't count.
    SHOWS(">1\n>>", "x = 1 # (see", "x # it's \"\"\"", "# \\");
    SHOWS("..>7\n>", "def f(): # (", "  return 7 # [", "", "f()");
    SHOWS("'#('\n>", "'#('");
    // Ctrl-C drops it.
    SHOWS("..5\n>", "def f():", "  (", CTRL_C "5");
}

TEST(a_long_statement_is_dropped) {
    static char line[1001];
    static const char *lines[40];
    memset(line, '1', 1000);
    memcpy(line, "  ", 2);
    line[999] = ',';
    lines[0] = "x = [";
    for (int i = 1; i <= 17; i++) {
        lines[i] = line;
    }
    lines[18] = "5";
    lines[19] = NULL;
    CHECK_EQ(type_in(lines, HEAP), PY_DONE);
    CHECK(strstr(out, "RuntimeError: statement too long: dropped\n>"));
    CHECK(strstr(out, ">5\n>"));
}

TEST(errors_go_on) {
    CHECK_EQ(type_in(LINES("x = 1", "1 / 0", "x", "y", "x +", "  x", "raise ValueError('\\x07')", "x"), HEAP), PY_DONE);
    CHECK_STR(err, "");
    CHECK(strstr(out, ">Traceback (most recent call last):\n  File \"<stdin>\", line 1, in <module>\n"
                      "ZeroDivisionError: divide by zero\n>1\n>"));
    CHECK(strstr(out, "NameError: ") && strstr(out, "SyntaxError: ") && strstr(out, "IndentationError: "));
    CHECK(!strcmp(out + out_len - 4, ">1\n>"));
    // An exception whose text raises; the heap locked; the stack used up; an import that fails.
    CHECK_EQ(type_in(LINES("class E(Exception):", "  def __repr__(s): raise s", "", "raise E", "2"), HEAP), PY_DONE);
    CHECK(strstr(out, "in <module>\n>2\n>"));
    SHOWS(">>[1]\n>", "import micropython", "micropython.heap_lock()", "[1]");
    CHECK_EQ(type_in(LINES("def f(): f()", "", "f()", "import nope", "3"), HEAP), PY_DONE);
    CHECK(strstr(out, "RuntimeError: ") && strstr(out, "ImportError: ") && strstr(out, ">3\n>"));
}

TEST(leaving) {
    static const char *const ways[] = {"exit()", "quit()", "import sys; sys.exit()", "raise SystemExit"};
    for (size_t i = 0; i < 4; i++) {
        SHOWS("1\n>", "1", ways[i], "2");
    }
    CHECK_EQ(type_in(LINES("exit(3)", "2"), HEAP), PY_FAILED);
    CHECK_STR(out, "");
    CHECK_STR(err, "exit status 3\n");
    // Ctrl-C while the text of what it leaves with is made: the line ends, not the prompt.
    for (int kind = 0; kind < 2; kind++) {
        stop_is = kind ? PY_ABORT : PY_INTERRUPT;
        stop_at = 50;
        CHECK_EQ(type_in(LINES("class W:", "  def __str__(s):", "    while 1: pass", "", STOP "exit(W())", "'on'", "1/0"), HEAP), PY_DONE);
        CHECK(stopped && strstr(out, "'on'\n>") && strstr(out, "ZeroDivisionError"));
        CHECK_STR(err, "");
    }
    stop_at = 0;
}

TEST(memory_runs_out) {
    for (size_t heap = 24 * 1024; heap < 90 * 1024; heap += 1024) {
        CHECK_EQ(type_in(LINES("a = []", "while 1: a.append(bytearray(700))", "", "a = 0", "'still', 'here'"), heap),
                 PY_DONE);
        CHECK(strstr(out, "MemoryError: ") && strstr(out, ">('still', 'here')\n>"));
    }
}

// The unfinished statement is the session's own: collections while it waits don't take it.
TEST(an_unfinished_statement_is_kept) {
    SHOWS(".......[3, 3, 3]\n>", "[", "3,", "#", "3,", "", "", "3", "]");
    for (size_t heap = 20 * 1024; heap < 40 * 1024; heap += 512) {
        CHECK_EQ(type_in(LINES("for i in range(200): x = [i] * 50", "", "if x:", "  for i in range(200): y = [i] * 50",
                               "  'kept'", ""), heap), PY_DONE);
        CHECK(strstr(out, "'kept'\n>") || strstr(out, "MemoryError: "));
    }
}

// Each line stopped at every place where a stop is looked for, both ways; then lines that need the prompt's own
// variables, the heap, a function, an import and a statement over two lines.
TEST(a_stop_anywhere_in_a_line) {
    static const char *const slow[] = {
        "r = [k(i) for i in range(5)]",
        "import slow; slow.f(20); del sys.modules['slow']",
        "slow2.f(20)",                              // a function with other globals than the prompt's
        "exec('q = 1\\nfor i in range(9): q += i', {})",
        "s = sorted([3, 1, 2], key=k)",
        "try: k(9)\nfinally: k(9)",
        "while 1:\n try: k(3)\n except BaseException: pass",
        "gc.collect(); {str(i): [i] for i in range(20)}",
        "raise E",                                  // while its error is shown
        "str(list(range(40)))",
    };
    unsigned stops = 0;
    for (int kind = 0; kind < 2; kind++) {
        stop_is = kind ? PY_ABORT : PY_INTERRUPT;
        for (size_t i = 0; i < sizeof(slow) / sizeof(slow[0]); i++) {
            if (!kind && strstr(slow[i], "BaseException")) {
                continue;                           // only an abort ends it
            }
            char line[200];
            snprintf(line, sizeof(line), STOP "%s", slow[i]);
            bool more = strchr(slow[i], '\n') != NULL;
            for (stop_at = 1; stop_at < 400; stop_at += stop_at < 60 ? 1 : 7) {
                CHECK_EQ(type_in(LINES("import sys, gc, slow as slow2", "def k(n):", "  for i in range(n): pass", "  return -n", "",
                                       "class E(Exception):", "  def __repr__(s): return str(k(9))", "", "mine = 7",
                                       "del sys.modules['slow']",
                                       more ? "if 1: pass" : "1", CTRL_C "2", line, CTRL_C "'after'",
                                       "mine, k(2), [0] * 3, x if 'x' in globals() else 'none'",
                                       "if 'slow' in sys.modules: del sys.modules['slow']", "", "import slow", "slow.x", "if mine:", "  'end'", ""), HEAP), PY_DONE);
                const char *after = strstr(out, "'after'\n>");
                CHECK(after != NULL);
                if (!after) {
                    printf("  %s, stop %lu, kind %d: %s\n", slow[i], stop_at, kind, out);
                    break;
                }
                CHECK_STR(after, "'after'\n>(7, -2, [0, 0, 0], 'none')\n>.>>9\n>..'end'\n>");
                if (!stopped) {
                    break;                          // the line has fewer places
                }
                stops++;
            }
        }
    }
    stop_at = 0;
    CHECK(stops > 300);
}

TEST(tab_finds_names) {
    SHOWS(">json.dump json.dumps ", "import json", TAB "json.du");
    SHOWS(">mine ", "mine = yours = 1", TAB "min" "e");
    SHOWS("print ", TAB "prin");
    SHOWS("exit ", TAB "exi");
    SHOWS("", TAB "");
    SHOWS("", TAB ".");
    SHOWS("", TAB "nope.x");
    SHOWS("", TAB "print..x");
    SHOWS(">s.upper ", "s = 'a'", TAB "s.up");
    SHOWS("str.upper ", TAB "str.up");
    // An object's own names, its class's and the bases'; each once; '_' only when asked for.
    SHOWS("....>...>>a.one a.two a.zero ", "class Z:", "  def zero(s): pass", "  def one(s): pass", "  _z = 1", "",
          "class A(Z):", "  def two(s): pass", "  def one(s): pass", "", "a = A(); a.one = 1", TAB "a.");
    // None of the script's code runs.
    SHOWS(".....>>p.q ", "class P:", "  @property", "  def q(s): print('ran')", "  def __getattr__(s, n): print('ran')",
          "  __call__ = 1", "", "p = P()", TAB "p.q");
    SHOWS("....>>", "class P:", "  @property", "  def q(s): print('ran')", "  def __getattr__(s, n): print('ran')", "",
          "p = P()", TAB "p.q.x");
    // Names that aren't identifiers are never shown.
    SHOWS(".>>>o.ab ", "class O: pass", "", "o = O(); o.ab = 1", "setattr(o, 'a\\x1b[2J', 1); setattr(o, 'a b', 1)", TAB "o.a");
}

// Keys that are no names, in the prompt's own variables and in a class: a lookup that compared them would call their
// __eq__, which is the script's. It uses no variable itself: looking one up would bring it here again. It raises once
// bad[0] is set, so that the keys can be put in.
TEST(tab_compares_no_keys) {
#define ODD_KEY "class K:", "  def __init__(s, n, seen, bad): s.n = n; s.seen = seen; s.bad = bad", "  def __hash__(s): return s.n", \
                "  def __eq__(s, o):", "    s.seen.append(1)", "    if s.bad[0]: raise s.bad[1]", "    return False", "",            \
                "seen = []; bad = [0, ValueError('compared')]; abc = 1"
    CHECK_EQ(type_in(LINES(ODD_KEY, "for i in range(300): globals()[K(i, seen, bad)] = i", "", "n = seen[:]; bad[0] = 1",
                           TAB "ab", TAB "seen.app", TAB "nope.x", TAB "prin", "bad[0] = 0", "'on'"), HEAP), PY_DONE);
    CHECK(strstr(out, ">abc abs seen.append print ") != NULL);
    CHECK(strstr(out, "'on'\n>") != NULL);
    CHECK_EQ(type_in(LINES(ODD_KEY, "C = type('C', (), {K(i, seen, bad): i for i in range(50)})", "C.abc = 1; c = C()",
                           "n = len(seen); bad[0] = 1", TAB "c.ab", TAB "C.ab", TAB "c.nope.x", "bad[0] = 0", "len(seen) - n"), HEAP), PY_DONE);
    CHECK(strstr(out, ">c.abc C.abc >0\n>") != NULL);
}

// Only whole names, and not a byte past the room there is.
TEST(tab_has_room) {
    for (names_room = 0; names_room < 24; names_room++) {
        memset(names, '#', sizeof(names));
        SHOWS(names_room < 10 ? ">" : names_room < 21 ? ">json.dump " : ">json.dump json.dumps ", "import json",
              TAB "json.du");
        CHECK_EQ(names[names_room], '#');
    }
    names_room = sizeof(names);
}

// What ended the line is looked at too, which for a class with several bases takes a while.
TEST(a_stop_while_an_error_is_looked_at) {
    static const char *const bases[] = {"Exception", "A, Exception", "A, B, SystemExit"};
    // The last: an exit whose own text raises e, so that the look is at a second error, while the first is shown.
    static const char *const lines[] = {STOP "raise e", STOP "raise SystemExit(V())"};
    unsigned stops = 0;
    for (int kind = 0; kind < 2; kind++) {
        stop_is = kind ? PY_ABORT : PY_INTERRUPT;
        for (size_t i = 0; i < 4; i++) {
            char class[80];
            snprintf(class, sizeof(class), "class E(%s): pass", bases[i < 3 ? i : 1]);
            for (stop_at = 1; stop_at < 100; stop_at++) {
                py_result_t r = type_in(LINES("class A: pass", "", "class B(A): pass", "", class, "", "e = E()", "class V:",
                                              "  def __str__(s): raise e", "", lines[i == 3], CTRL_C "'after'"), HEAP);
                CHECK_EQ(r, !stopped && i == 3 ? PY_FAILED : PY_DONE);
                if (!stopped) {
                    break;
                }
                CHECK(strstr(out, "'after'\n>") != NULL);      // it didn't leave, E a SystemExit or not
                stops++;
            }
            CHECK(stop_at > 1 && stop_at < 100);
            CHECK_EQ(strstr(out, "'after'\n>") != NULL, i < 2);
        }
    }
    CHECK(stops > 60);
    // So deep that the look itself is an error: the prompt goes on.
    stop_at = 0;
    CHECK_EQ(type_in(LINES("class A: pass", "", "class E(Exception): pass", "",
                           "for i in range(3000): E = type('E', (E, A), {})", "", "e = E()", "raise e", "'after'"), HEAP), PY_DONE);
    CHECK(strstr(out, "'after'\n>") != NULL);
}

TEST_MAIN(RUN(values_and_variables); RUN(statements_over_lines); RUN(a_long_statement_is_dropped); RUN(errors_go_on);
          RUN(leaving); RUN(memory_runs_out); RUN(an_unfinished_statement_is_kept); RUN(a_stop_anywhere_in_a_line); RUN(a_stop_while_an_error_is_looked_at);
          RUN(tab_finds_names); RUN(tab_compares_no_keys); RUN(tab_has_room);)
