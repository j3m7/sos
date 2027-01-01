// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/python/py_files.c, open() and `os` in Python, with the real interpreter, over src/script/script_files.c
// and the calls it serves, with the file layer's card in memory. Only the mailbox between them is not there.

#include <pthread.h>
#include <stdlib.h>

#include "fs/fs_mem.h"
#include "python/py_run.h"
#include "script/script_core1.h"
#include "script/script_files.h"

#include "holds_count.h"
#include "test.h"

#define STACK (512 * 1024)

static openfiles_t *files;               // the script's

static fs_cred_t ANN = {.uid = 1000, .gid = 1000};
static unsigned leave_at;                      // she becomes somebody else at that call; 0: never
static char out[8192], err[4096];
static size_t out_len, err_len;
static uint8_t payload[SCRIPT_REQ_DATA];
static unsigned calls[SOS_CALL_CLOSEDIR + 1];
static unsigned stop_at, asked;                 // Ctrl-C at that call; 0: never
static bool stop;
static bool cut;                                // at the prompt: this line is aborted at its first READDIR

static script_told_t told = {.job = {.data = payload, .cwd = "/home"}};
script_told_t *script_me = &told;
static const char *why;

static bool at_end;
static uint32_t wrote, uneven;                 // bytes written since the start, and pieces that ended off a sector

bool script_call_at_end(void) { return at_end; }
const char *script_error(void) { return why; }

bool script_path_to(char to[SCRIPT_REQ_PATH_MAX], const char *p) {
    int n = snprintf(to, SCRIPT_REQ_PATH_MAX, "%s%s", *p == '/' ? "" : "/home/", p);
    return n > 0 && n < SCRIPT_REQ_PATH_MAX;
}

script_result_t script_call(const script_call_t *c, const void *data, size_t len, int32_t *value,
                            const uint8_t **got, uint32_t *got_len) {
    CHECK(len <= SCRIPT_REQ_DATA && c->number < sizeof(calls) / sizeof(calls[0]));
    calls[c->number]++;
    if (++asked == stop_at || (cut && c->number == SOS_CALL_READDIR))
        stop = true;
    if (asked == leave_at)
        ANN.uid = ANN.gid = 1001;
    if (data != payload)
        memcpy(payload, data, len);
    openfiles_req_t q = {.number = c->number, .len = (uint32_t)len};
    memcpy(q.arg, c->arg, sizeof(q.arg));
    openfiles_ans_t a;
    while (!script_files_serve(&files, &ANN, &q, payload, &a, &why, NULL, NULL)) {}
    CHECK(a.value >= 0 || why);
    *got = payload;
    *got_len = a.len;
    at_end = a.end;
    if (c->number == SOS_CALL_WRITE && a.value > 0) {
        wrote += (uint32_t)a.value;
        uneven += wrote % 512 != 0;
    }
    *value = a.value < 0 ? -a.value : a.value;
    return a.value < 0 ? SCRIPT_FAILED : SCRIPT_OK;
}

// --- running a script --------------------------------------------------------------------------------

static void write_text(void *ctx, const char *s, size_t len, py_text_t what) {
    const bool error = what == PY_REPORT;
    (void)ctx;
    char *to = error ? err : out;
    size_t *n = error ? &err_len : &out_len, cap = error ? sizeof(err) : sizeof(out);
    if (len < cap - *n) {
        memcpy(to + *n, s, len);
        *n += len;
    }
    to[*n] = '\0';
}

static py_stop_t poll(void *ctx) {
    (void)ctx;
    return !stop ? PY_GO : cut ? PY_ABORT : PY_INTERRUPT;
}

static uint32_t seed(void *ctx) {
    (void)ctx;
    return 1;
}

static const char *stat_file(void *ctx, const char *path, py_kind_t *kind) {
    (void)ctx;
    (void)path;
    *kind = PY_IS_NOTHING;
    return NULL;
}

// The prompt's lines, if that is what runs; after each, how many files are open is printed. CUT in front of one: `cut`.
#define CUT "\x01"
static const char *const *typed;

static py_next_t next_line(void *ctx, const char **text, bool *reset) {
    (void)ctx;
    (void)reset;
    const char *s = *typed++;
    if (!s)
        return PY_QUIT;
    cut = *s == *CUT;
    stop = false;
    *text = s + cut;
    return PY_LINE;
}

static void line_done(void *ctx, bool more) {
    (void)more;
    char n[16];
    write_text(ctx, n, (size_t)snprintf(n, sizeof(n), "<%d>", (int)fs_mem_open_files()), PY_OUT);
}

static const py_prompt_t prompt = {next_line, line_done, NULL, NULL};

typedef struct {
    const char *src;
    size_t heap_len;
    py_result_t result;
} job_t;

static void *job(void *arg) {
    job_t *j = arg;
    static const py_ops_t ops = {write_text, poll, NULL, stat_file, seed, NULL};
    char *heap = malloc(j->heap_len);
    j->result = py_run(&(py_script_t){.name = "t.py", .code = j->src, .code_len = strlen(j->src),
                                      .prompt = typed ? &prompt : NULL}, heap,
                       j->heap_len, STACK, &ops, NULL);
    free(heap);
    return NULL;
}

static unsigned left_open;                      // files core 0 closed after the script
static char close_why[64];

// As script_host.c's files_end().
static void end(void) {
    const char *w;
    left_open = 0;
    close_why[0] = '\0';
    while (script_files_close_one(&files, &w)) {
        left_open++;
        if (w)
            snprintf(close_why, sizeof(close_why), "%s", w);
    }
    CHECK(!files && holds_out == 0 && fs_mem_open_files() == 0);
}

static py_result_t run_in(const char *src, size_t heap_len) {
    out_len = err_len = 0;
    out[0] = err[0] = '\0';
    memset(calls, 0, sizeof(calls));
    stop = false;
    asked = 0;
    job_t j = {src, heap_len, PY_FAILED};
    pthread_attr_t attr;
    pthread_t thread;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 2 * STACK);
    if (pthread_create(&thread, &attr, job, &j) || pthread_join(thread, NULL))
        abort();
    pthread_attr_destroy(&attr);
    end();
    return j.result;
}

static py_result_t run(const char *src) { return run_in(src, 256 * 1024); }

static void check_str(const char *actual, const char *expected, int line) {
    test_checks++;
    if (strcmp(actual, expected)) {
        test_failures++;
        printf("%d: %s: got \"%s\", expected \"%s\"\n", line, test_current, actual, expected);
    }
}
#define CHECK_STR(a, b) check_str(a, b, __LINE__)
#define PRINTS(src, text) do { \
        CHECK_EQ(run(src), PY_DONE); CHECK_STR(err, ""); CHECK_STR(out, text); } while (0)
#define FAILS(src, why) do { \
        CHECK_EQ(run(src), PY_FAILED); \
        if (!strstr(err, why)) CHECK_STR(err, why); else test_checks++; } while (0)

static void setup(void) {
    holds_out = 0;
    stop_at = 0;
    fs_mem_reset();
    fs_init(&fs_mem_backend);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/", 0755), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/home"), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/home", 1000, 1000), FS_OK);
    CHECK_EQ(fs_mem_put("/secret", "x", 1), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/secret", 0600), FS_OK);
}

static void has(const char *path, const char *text, int line) {
    static char b[65536];
    size_t n = 0;
    CHECK_EQ(fs_mem_get(path, b, sizeof(b) - 1, &n), FS_OK);
    b[n < sizeof(b) ? n : 0] = '\0';
    check_str(b, text, line);
}
#define HAS(path, text) has(path, text, __LINE__)

// --- tests -------------------------------------------------------------------------------------------------

TEST(write_and_read) {
    setup();
    PRINTS("with open('a', 'w') as f:\n print(f.write('one\\ntwo\\n'), f.write('gr\\xfcn'))\nprint(f)\n"
           "with open('/home/a') as f:\n print(f.read(5), f.tell(), f.readline(), f.read())\n"
           "print([l for l in open('a')], open('a').readlines())",
           "8 5\n<closed file 'a'>\none\nt 5 wo\n gr\xc3\xbcn\n"
           "['one\\n', 'two\\n', 'gr\xc3\xbcn'] ['one\\n', 'two\\n', 'gr\xc3\xbcn']\n");
    HAS("/home/a", "one\ntwo\ngr\xc3\xbcn");
    PRINTS("f = open('b', 'wb')\nf.write(bytes(range(256)) * 20)\nf.close()\nf.close()\nf = open('b', 'rb')\n"
           "d = f.read()\nprint(len(d), d == bytes(range(256)) * 20, f.read(), f.read(3))\n"
           "b = bytearray(4)\nf.seek(254)\nprint(f.readinto(b), b, f.seek(-2, 2), f.read())",
           "5120 True b'' b''\n4 bytearray(b'\\xfe\\xff\\x00\\x01') 5118 b'\\xfe\\xff'\n");
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_SYSTEM, "/home/b", &st), FS_OK);
    CHECK(st.mode == 0644 && st.uid == 1000);
}

TEST(modes) {
    setup();
    PRINTS("f = open('a', 'w'); f.write('abc'); f.close()\nf = open('a', 'a'); f.write('d'); f.close()\n"
           "f = open('a', 'r+'); f.write('X'); print(f.read()); f.write('e'); f.seek(1); print(f.read(1));"
           " f.write('Y'); f.seek(0); print(f.read()); f.close()\n"
           "f = open('a', mode='w+t', encoding='utf-8'); f.write('new'); f.seek(0); print(f.read())\n"
           "f = open('c', 'xb'); f.write(b'1'); f.close()", "bcd\nb\nXbYde\nnew\n");
    HAS("/home/a", "new");
    FAILS("open('c', 'x')", "EEXIST: c: ");
    static const char *const bad[] = {"", "rw", "+", "b", "r++", "rbt", "q", "rbb"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        char src[64];
        snprintf(src, sizeof(src), "open('a', '%s')", bad[i]);
        FAILS(src, "ValueError: invalid mode '");
    }
    CHECK_EQ(calls[SOS_CALL_OPEN], 0);
    FAILS("open('a').write('x')", "EBADF");
    FAILS("open('a', 'a').read()", "EBADF");
    FAILS("f = open('a')\nf.close()\nf.read()", "ValueError: the file is closed");
    FAILS("f = open('a')\nf.close()\nf.seek(0)", "ValueError: the file is closed");
    // Places up to 4 GiB: one past that is refused, and the file stays where it was.
    PRINTS("f = open('a', 'rb')\nprint(f.seek(0x7fffffff), f.seek(0x7fffffff, 1), f.tell())\n"
           "for by in (1, 2, 0x7fffffff):\n try: print(f.seek(by, 1))\n except OverflowError as e: print(e)\n"
           "print(f.tell(), f.seek(-1, 1), f.seek(3), f.tell())",
           "2147483647 4294967294 4294967294\nthe file's place is past 4 GiB\nthe file's place is past 4 GiB\n"
           "the file's place is past 4 GiB\n4294967294 4294967293 3 3\n");
    FAILS("open()", "TypeError");
    FAILS("open(5)", "TypeError");
}

TEST(refusals) {
    setup();
    PRINTS("import os\ntry: open('no')\nexcept OSError as e: print(e.errno, e.args)\n"
           "try: open('/secret')\nexcept OSError as e: print(e.errno)\n"
           "try: open('/new', 'w')\nexcept OSError as e: print(e.errno)\n"
           "try: open('/home')\nexcept OSError as e: print(e.errno)\n"
           "try: open('')\nexcept OSError as e: print(e.errno)\n"
           "try: open('x' * 300)\nexcept OSError as e: print(e.errno)",
           "2 (2, 'no: no such file')\n13\n13\n21\n2\n36\n");
    FAILS("open('a\\0b')", "ValueError: the path contains a NUL byte");
}

// Few calls for many small pieces, and what is written is there when it must be.
TEST(buffer) {
    setup();
    PRINTS("f = open('a', 'w')\nfor i in range(1000): f.write('0123456789')\nf.close()\n"
           "n = 0\nfor l in open('a', 'rb'): n += len(l)\nprint(n)", "10000\n");
    CHECK(calls[SOS_CALL_WRITE] <= 5 && calls[SOS_CALL_READ] <= 5);
    // One the script still writes to is nobody else's; one it lost hold of is closed for the next.
    PRINTS("f = open('b', 'w')\nf.write('x')\ntry: open('b')\nexcept OSError as e: print(e.errno)\n"
           "f = None\nprint(open('b').read())", "16\nx\n");
    // In place of what was read ahead, at the script's own position.
    PRINTS("f = open('a', 'r+b'); f.read(3); f.write(b'AB'); print(f.tell(), f.read(2)); f.close()",
           "5 b'56'\n");
    char b[8] = "";
    size_t n;
    CHECK_EQ(fs_mem_get("/home/a", b, 7, &n), FS_OK);
    CHECK_STR(b, "012AB56");
    PRINTS("f = open('c', 'wb'); f.write(b'a'); f.write(bytes(9000)); f.write(b'z'); f.close()\n"
           "d = open('c', 'rb').read(); print(len(d), d[0], d[-1], sum(d))", "9002 97 122 219\n");
}

// Every piece ends where a sector does, but the last; and no request only to learn that there is no more.
TEST(pieces) {
    static const unsigned lengths[] = {1, 100, 128, 1000, 1023, 1025, 3000, 4096, 5000};
    char src[200], size[16];
    for (unsigned i = 0; i < sizeof(lengths) / sizeof(lengths[0]); i++) {
        unsigned n = lengths[i], times = 30000 / n + 1;
        setup();
        wrote = uneven = 0;
        snprintf(src, sizeof(src), "b = b'x' * %u\nwith open('a', 'wb') as f:\n for i in range(%u): f.write(b)\n"
                 "print(open('a').seek(0, 2))", n, times);
        snprintf(size, sizeof(size), "%u\n", n * times);
        PRINTS(src, size);
        CHECK(uneven <= 1);
        CHECK(calls[SOS_CALL_WRITE] <= 30000 / 4096 + 6);
    }
    setup();
    CHECK_EQ(fs_mem_put("/home/a", "0123456789", 10), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/home/a", 1000, 1000), FS_OK);
    PRINTS("with open('a', 'a') as f: f.write('ab')", "");
    CHECK_EQ(calls[SOS_CALL_LSEEK], 0);
    PRINTS("with open('a', 'ab') as f:\n for i in range(200): f.write(b'y' * 100)\nprint(open('a').seek(0, 2))", "20012\n");
    CHECK_EQ(calls[SOS_CALL_LSEEK], 2);
    PRINTS("f = open('a', 'a+b')\nf.seek(0)\nprint(len(f.read()), f.read())\nf.write(b'end')\nf.seek(-4, 2)\n"
           "print(f.read(), f.read())", "20012 b''\nb'yend' b''\n");
    setup();
    CHECK_EQ(fs_mem_put("/home/a", "one\ntwo\n", 8), FS_OK);
    PRINTS("print(len([l for l in open('a')]))", "2\n");
    CHECK_EQ(calls[SOS_CALL_READ], 1);
}

// Written right after all that was read ahead has been used.
TEST(write_after_reading) {
    setup();
    CHECK_EQ(fs_mem_put("/home/a", "abc\n", 4), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/home/a", 1000, 1000), FS_OK);
    PRINTS("f = open('a', 'r+')\nf.readline()\nprint(f.write('XY'), f.tell())\nf.seek(0)\n"
           "print(repr(f.read()))", "2 6\n'abc\\nXY'\n");
    PRINTS("f = open('b', 'w+b')\nf.write(bytes(1024))\nf.seek(0)\n"
           "for i in range(1024): f.read(1)\n"
           "f.write(b'y' * 1023)\nf.write(b'zz')\nf.close()\nd = open('b', 'rb').read()\n"
           "print(len(d), d[1023:1026], d[-3:])", "2049 b'\\x00yy' b'yzz'\n");
    // Any mix, against the same in memory.
    PRINTS("import io, random\nrandom.seed(7)\nf = open('c', 'w+b')\nm = io.BytesIO()\nok = True\n"
           "for i in range(3000):\n k = random.randrange(5); "
           "n = random.choice((0, 1, 5, 700, 1023, 1024, 1025, 3000))\n"
           " if k < 2: ok = ok and f.read(n) == m.read(n)\n"
           " elif k < 4:\n  b = bytes([i & 255]) * n\n  if m.tell() < 40000: f.write(b); m.write(b)\n"
           " else: p = random.randrange(len(m.getvalue()) + 1); f.seek(p); m.seek(p)\n"
           " if i % 10 == 0: ok = ok and f.tell() == m.tell()\n"
           "f.close()\nprint(ok, open('c', 'rb').read() == m.getvalue())", "True True\n");
}

// Never closed by the script.
TEST(forgotten) {
    setup();
    PRINTS("f = open('a', 'w')\nf.write('kept')", "");
    HAS("/home/a", "kept");
    CHECK_EQ(left_open, 1);
    CHECK_EQ(run("f = open('a', 'w')\nf.write('also')\n1/0"), PY_FAILED);
    HAS("/home/a", "also");
    CHECK_EQ(run("import sys\nf = open('a', 'w')\nf.write('exit')\nsys.exit()"), PY_DONE);
    HAS("/home/a", "exit");
    // More of them than can be open at once: the lost ones are closed.
    PRINTS("for i in range(50): open('f%d' % (i % 9), 'w').write(str(i))\n"
           "print(sum(int(open('f%d' % i).read()) for i in range(9)))", "405\n");
    // ... but not those in use.
    FAILS("l = [open('a') for i in range(20)]", "OSError: (24, 'a: too many open files')");
    PRINTS("l = [open('f%d' % i, 'a') for i in range(6)]\nfor f in l: f.write('!')\n"
           "try: open('a')\nexcept OSError as e: print(e.errno)\nfor f in l: f.write('?'); f.close()\n"
           "print(open('f0').read(), len(l))", "24\n45!? 6\n");
    // A collection at any time takes none that is in use.
    PRINTS("import gc\nf = open('a')\nfor i in range(20):\n gc.collect()\n x = open('f1').read()\n"
           "print(f.read())", "exit\n");
}

TEST(card_troubles) {
    setup();
    fs_mem_set_capacity(5000);
    FAILS("f = open('a', 'wb')\nf.write(bytes(20000))", "OSError: (28, 'a: ");
    FAILS("f = open('a', 'wb')\nfor i in range(20000): f.write(b'0123')", "OSError: (28, 'a: ");
    fs_mem_set_capacity(100);
    FAILS("f = open('a', 'wb')\nf.write(bytes(900))", "OSError: (28, 'a: ");     // written at the end only
    setup();
    fs_mem_fail_from(FS_MEM_READ, 1, FS_IO);
    CHECK_EQ(fs_mem_put("/home/a", "abc", 3), FS_OK);
    FAILS("open('a').read()", "EIO: a: ");
    setup();
    fs_mem_fail(FS_MEM_CLOSE, 1, FS_IO);
    CHECK_EQ(run("f = open('a', 'w')"), PY_DONE);
    CHECK(close_why[0]);                        // core 0 says so
    setup();
    fs_mem_fail(FS_MEM_CLOSE, 1, FS_IO);
    FAILS("f = open('a', 'w')\nf.close()", "EIO: a: ");
}

// Lost from deep in an expression: what the interpreter's own frame still has above its stack is no use of it.
TEST(forgotten_deep) {
    setup();
    PRINTS("import os\nwith open('a', 'w') as f:\n    for i in range(1000): f.write('line %d\\n' % i)\n"
           "print('A', os.stat('a')[6], sum(1 for l in open('a')), open('a').readline())\n"
           "f = open('a', 'r+')\nf.readline()\nprint(f.tell())\nf.close()", "A 8890 1000 line 0\n\n7\n");
    // ... from a loop, a call that failed, and calls with * and **. (The loop has its own function: without the
    // optimizer the interpreter's local variables keep what they last had until its frame is gone.)
    PRINTS("def r(*a, **k): return a[-1].readline()\nk = {'x': 1}\n"
           "def w():\n f = open('a', 'r+')\n f.close()\n print('ok')\n"
           "def loop():\n for l in open('a'): pass\nloop()\nw()\n"
           "print(1, 2, [l for l in open('a')][0] == 'line 0\\n')\nw()\n"
           "try: print(1, 2, 3, r(4, open('a'), 5))\nexcept AttributeError: pass\nw()\n"
           "print(1, 2, 3, len(r(*[4, open('a')], **k)))\nw()\n"
           "print(1, 2, 3, len(''.join(*[open('a')])))\nw()\n",
           "ok\n1 2 True\nok\nok\n1 2 3 7\nok\n1 2 3 8890\nok\n");
}

TEST(fsync) {
    setup();
    PRINTS("import os\nf = open('a', 'w')\nf.write('x')\nos.fsync(f)\nos.fsync(f)\nf.close()", "");
    CHECK(calls[SOS_CALL_WRITE] == 1 && calls[SOS_CALL_FSYNC] == 2 && fs_mem_calls(FS_MEM_SYNC) >= 2);
    FAILS("import os\nos.fsync(3)", "TypeError: fsync needs an open file");
    FAILS("import os\nf = open('a')\nf.close()\nos.fsync(f)", "ValueError: the file is closed");
    fs_mem_fail(FS_MEM_SYNC, 1, FS_IO);
    FAILS("import os\nf = open('a', 'w')\nf.write('x')\nos.fsync(f)", "EIO: a: ");
}

// Rights taken from the script's user while it runs are gone for the next call.
TEST(rights_change) {
    setup();
    leave_at = 3;
    PRINTS("open('a', 'w').close()\ntry: open('b', 'w')\nexcept OSError as e: print(e.errno)", "13\n");
    leave_at = 0;
    ANN.uid = ANN.gid = 1000;
}

// The first file's write fails at the end, the second's is still made.
TEST(all_written_at_the_end) {
    setup();
    fs_mem_fail(FS_MEM_WRITE, 1, FS_IO);
    FAILS("a = open('a', 'w')\nb = open('b', 'w')\nb.write('b')\na.write('a')", "EIO: a: ");
    HAS("/home/b", "b");
}

TEST(os_module) {
    setup();
    PRINTS("import os\nprint(os.getcwd(), os.listdir())\nos.mkdir('d')\nopen('d/x', 'w').write('12345')\n"
           "os.rename('d/x', 'd/y')\nprint(os.listdir('d'), sorted(os.listdir()), os.stat('d/y')[6])\n"
           "print(oct(os.stat('d')[0]), oct(os.stat('/home/d/y')[0]), os.stat('d/y')[4])\n"
           "try: os.rmdir('d')\nexcept OSError as e: print(e.errno)\nos.remove('d/y')\nos.rmdir('d')\n"
           "try: os.stat('d')\nexcept OSError as e: print(e)\nprint(os.listdir())",
           "/home []\n['y'] ['d'] 5\n0o40755 0o100644 1000\n39\n[Errno 2] ENOENT: d: no such file\n[]\n");
    // One it reads is renamed and read on; one it writes isn't.
    PRINTS("import os\nf = open('r', 'w')\nf.write('hello')\n"
           "try: os.rename('r', 's')\nexcept OSError as e: print(e.errno)\nf.close()\n"
           "f = open('r')\na = f.read(2)\nos.rename('r', 's')\nprint(a, f.read(), os.listdir())\nf.close()\nos.remove('s')",
           "16\nhe llo ['s']\n");
    PRINTS("import os\nfor i in range(50): open('a_long_enough_name_%d_' % i + 'x' * 100, 'w').close()\n"
           "l = os.listdir('.')\nprint(len(l), len(set(l)))", "50 50\n");
    CHECK(calls[SOS_CALL_READDIR] > 2);
    FAILS("import os\nos.listdir('no')", "ENOENT: no: ");
    FAILS("import os\nos.remove('/secret')", "EACCES: /secret: ");
    FAILS("import os\nos.mkdir('/x/y')", "ENOENT: /x/y: ");
    CHECK_EQ(run_in("import os\nos.listdir()", 9 * 1024), PY_FAILED);      // no memory for the names
}

// Ctrl-C at each call of a script that does a bit of everything.
TEST(stopped) {
    for (unsigned at = 1; at < 40; at++) {
        setup();
        stop_at = at;
        py_result_t r = run("import os\nf = open('a', 'w+')\nf.write('x' * 3000)\nf.seek(0)\n"
                            "for i in range(3): open('b%d' % i, 'w').write('y')\n"
                            "print(len(f.read()))\nos.listdir()\nf.close()\nos.remove('a')\n"
                            "for i in range(9): pass\nprint('end')\nundefined");
        CHECK(r == PY_STOPPED || r == PY_FAILED);
        CHECK(!stop || r == PY_STOPPED || strstr(out, "end"));
    }
}

// No memory at any allocation: an error, and every file closed.
TEST(memory_runs_out) {
    unsigned done = 0, failed = 0;
    for (size_t size = 4 * 1024; size < 32 * 1024; size += 64) {
        setup();
        py_result_t r = run_in("import os\nf = open('a', 'w')\nf.write('x' * 700)\ng = open('b', 'w')\n"
                               "g.write('y')\nf.close()\nos.listdir()\nprint(len(open('a').read()))", size);
        done += r == PY_DONE;
        failed += r != PY_DONE;
    }
    CHECK(done > 20 && failed > 20);
}

// At the prompt: what a line wrote is on the card after it, and a file nobody can use any more is closed.
TEST(at_the_prompt) {
    setup();
    static const char *const lines[] = {
        "open('a', 'w').write('abc')", "import os; os.stat('a')[6]",
        "f = open('b', 'w')", "f.write('12')", "os.stat('b')[6]", "f.write('3')", "os.stat('b')[6]",
        "f = None", "0", "with open('a') as g: g.read()", "", "1", NULL,
    };
    typed = lines;
    CHECK_EQ(run(""), PY_DONE);
    typed = NULL;
    CHECK_STR(err, "");
    CHECK_STR(out, "3\n<0>3\n<0><1>2\n<1>2\n<1>1\n<1>3\n<1><0>0\n<0><0>'abc'\n<0>1\n<0>");
}

// Each file that can't be written says so after the line that wrote it, and the others are written.
TEST(a_full_card_at_the_prompt) {
    setup();
    fs_mem_set_capacity(300);
    static const char *const lines[] = {
        "import os; a, b, c, d = [open(n, 'w') for n in 'abcd']",
        "a.write('x' * 200); b.write('x' * 200); c.write('x' * 200); d.write('12')", "a = b = c = 0", "'on'", NULL,
    };
    typed = lines;
    CHECK_EQ(run(""), PY_DONE);
    typed = NULL;
    CHECK_STR(err, "");
    unsigned errors = 0;
    const char *over = strstr(out, "<4>") ? strstr(strstr(out, "<4>") + 3, "<4>") : NULL;     // after the second line
    for (const char *at = out; (at = strstr(at, "OSError: (28, ")) != NULL; at++) {
        errors++;
        CHECK(over && at < over);
    }
    CHECK_EQ(errors, 2);
    CHECK(over && !strcmp(over, "<4><1>'on'\n<1>"));
}

// A listing that is aborted closes its directory: there are places for two.
TEST(aborted_listings) {
    setup();
    static const char *const lines[] = {
        "import os; open('a', 'w').close()", CUT "os.listdir()", CUT "os.listdir()", CUT "os.listdir()", "os.listdir()", NULL,
    };
    typed = lines;
    CHECK_EQ(run(""), PY_DONE);
    typed = NULL;
    cut = false;
    CHECK_STR(err, "");
    CHECK_STR(out, "<0><0><0><0>['a']\n<0>");
    CHECK_EQ(calls[SOS_CALL_OPENDIR], 4);
    CHECK_EQ(calls[SOS_CALL_CLOSEDIR], 4);
}

TEST_MAIN(RUN(write_and_read); RUN(modes); RUN(refusals); RUN(buffer); RUN(pieces); RUN(write_after_reading); RUN(forgotten);
          RUN(forgotten_deep); RUN(card_troubles); RUN(fsync); RUN(rights_change); RUN(all_written_at_the_end);
          RUN(os_module); RUN(stopped); RUN(memory_runs_out); RUN(at_the_prompt);
          RUN(aborted_listings); RUN(a_full_card_at_the_prompt);)
