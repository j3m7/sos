// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/python/py_core1.c, a Python script as a task on core 1, with the real interpreter: how a job ends,
// what error text it leaves, the script's file, and the two stages of a stop
// (docs/design/micropython.md §5). script/script_core1.h's functions are stand-ins here.

#include <pthread.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

#include "pico/stdlib.h"

#include "core/core1.h"
#include "core/core1_tick.h"
#include "python/py_lang.h"
#include "script/script_core1.h"
#include "script/script_host.h"
#include "test.h"

static script_own_t own;
static script_told_t told = {.own = &own};
script_told_t *script_me = &told;
core1_task_t core1_task;
core1_pulse_t core1_pulse;

static char out[4096], error[sizeof(((script_left_t *)0)->error)];
static size_t out_len;
static bool ended, end_ok;
static uint64_t now;
static const char *file, *file_error;
static unsigned file_marks;                 // pieces asked for with the mark of the one before
static unsigned stop_after_print;           // this many prints, then core 0 asks for a stop; 0: never
static unsigned prints;

uint64_t time_us_64(void) { return now += 10; }                     // each look takes 10 us
uint64_t script_now_us(void) { return time_us_64(); }
void core1_tick_nothing(void) {}
const char *script_error(void) { return file_error; }
const char *script_host_name(void) { return ""; }
void script_job_begin(void) { error[0] = '\0'; }
char *script_job_error(size_t *cap) { *cap = sizeof(error); return error; }

void script_job_end(bool ok, uint32_t mem_peak, uint32_t run_ms) {
    (void)run_ms;
    CHECK(!ended && mem_peak < script_job.mem->arena_len);
    ended = true;
    end_ok = ok;
}

void script_print(const char *s, size_t len) {
    if (len < sizeof(out) - out_len) {
        memcpy(out + out_len, s, len);
        out_len += len;
    }
    out[out_len] = '\0';
    if (memchr(s, '\n', len) && ++prints == stop_after_print)
        told.stop = true;
    if (script_job.repl && memchr(s, '!', len))     // at the prompt a '!' is the person's Ctrl-C
        told.stop = true;
}

static char err_out[512];           // what went to stderr, which is in `out` too, where it came
void script_print_err(const char *s, size_t len) {
    size_t n = strlen(err_out);
    snprintf(err_out + n, sizeof(err_out) - n, "%.*s", (int)len, s);
    script_print(s, len);
}

script_result_t script_read_to_run(const char *path, uint32_t offset, script_file_mark_t *mark,
                                   const uint8_t **data, uint32_t *len) {
    CHECK(!strcmp(path, "/home/ann/f.py"));
    unsigned char *m = (unsigned char *)mark;
    CHECK_EQ(m[0], offset ? 7 : 0);
    file_marks += offset != 0;
    m[0] = 7;
    size_t left = strlen(file + offset);
    if (file_error && !left)
        return SCRIPT_FAILED;
    *data = (const uint8_t *)file + offset;
    *len = left > 16 ? 16 : (uint32_t)left;
    return SCRIPT_OK;
}

// The one module of the card, in the user's lib. Its text can change under the reader, as the script's can.
static const char *module_text;

const char *script_path(const char *p) { return strlen(p) < 200 ? p : NULL; }

script_result_t script_stat(const char *path, script_stat_t *st) {
    if (!strncmp(path, "/home/bob/", 10))
        return SCRIPT_REFUSED;
    if (!strncmp(path, "/broken/", 8)) {
        file_error = "card error";
        return SCRIPT_FAILED;
    }
    *st = (script_stat_t){.dir = !strcmp(path, "/home/ann/lib")};
    return st->dir || (module_text && !strcmp(path, "/home/ann/lib/m.py")) ? SCRIPT_OK : SCRIPT_NOT_FOUND;
}

script_result_t script_read_module(const char *path, uint32_t offset, script_file_mark_t *mark,
                                   const uint8_t **data, uint32_t *len) {
    CHECK(!strcmp(path, "/home/ann/lib/m.py"));
    if (!offset)
        *mark = (script_file_mark_t){0};    // the first piece compares nothing, whatever the caller's holds
    const char *whole = file;
    file = module_text;
    script_result_t r = script_read_to_run("/home/ann/f.py", offset, mark, data, len);
    file = whole;
    return r;
}

script_result_t script_random(void *p, size_t len) {
    memset(p, 3, len);
    return SCRIPT_OK;
}

// The prompt: what core 0 hands over, one after the other; a '\t' in front makes it a Tab's name. What came
// of each is in `out`: "|" after a line, "+" after one that goes on, and a Tab's names in brackets.
static const char *const *typed;
static unsigned reset_at;                   // the line (from 1) that comes after a Ctrl-C
static unsigned taken;
static uint64_t stop_taken_us[32];           // how long the lines' code was asked to stop
static uint64_t line_from;
static char names[256];

script_prompt_t script_prompt_next(void) {
    CHECK(py_kind.line != NULL);            // else the runner knows no wait for a line, and ends the script
    if (!typed[taken])
        return SCRIPT_PROMPT_QUIT;
    told.stop = false;                      // core 0 takes the stop back with the next line
    const char *s = typed[taken++];
    script_job.repl_reset = taken == reset_at;
    line_from = now;
    snprintf(script_job.repl_line, sizeof(script_job.repl_line), "%s", s + (*s == '\t'));
    return *s == '\t' ? SCRIPT_PROMPT_TAB : SCRIPT_PROMPT_LINE;
}

static void mark(const char *s) {
    snprintf(out + out_len, sizeof(out) - out_len, "%s", s);
    out_len += strlen(out + out_len);
}

void script_prompt_done(bool incomplete) {
    stop_taken_us[taken] = now - line_from;
    mark(incomplete ? "+" : "|");
}

char *script_prompt_names(size_t *cap) { *cap = sizeof(names); return names; }

void script_prompt_tab_done(size_t len) {
    for (size_t at = 0; at < len; at += strlen(names + at) + 1) {
        mark("[");
        mark(names + at);
        mark("]");
    }
}

static void *entry(void *arg) {
    py_kind.entry(arg);
    return NULL;
}

// Core 0 clears Python's statics before each start. On a host they are ordinary ones, which nothing clears:
// each script runs in a process of its own.
static int in_child(void (*test)(void)) {
    fflush(NULL);
    pid_t child = fork();
    if (!child) {
        test_failures = 0;
        test();
        fflush(NULL);
        _exit(test_failures ? 1 : 0);
    }
    int status = 0;
    CHECK(child > 0 && waitpid(child, &status, 0) == child);
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static void run(const char *code, size_t heap) {
    static core1_mem_t mem;
    mem = (core1_mem_t){.arena = malloc(heap), .arena_len = heap};
    script_job.mem = &mem;
    script_job.code = code;
    script_job.code_len = code ? strlen(code) : 0;
    snprintf(script_job.path, sizeof(script_job.path), "/home/ann/f.py");
    pthread_attr_t attr;
    pthread_t thread;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 1024 * 1024);
    if (pthread_create(&thread, &attr, entry, NULL) || pthread_join(thread, NULL))
        abort();
    pthread_attr_destroy(&attr);
    free(mem.arena);
    CHECK(ended);
}

#define CHECK_STR(actual, expected) CHECK_STR_(__LINE__, actual, expected)
static void CHECK_STR_(int line, const char *actual, const char *expected) {
    test_checks++;
    if (strcmp(actual, expected)) {
        test_failures++;
        printf("%d: %s: got \"%s\", expected \"%s\"\n", line, test_current, actual, expected);
    }
}

#define HEAP (256 * 1024)

static void a_good_script(void) {
    run("import sys\nprint('hi', sys.argv)", HEAP);
    CHECK(end_ok);
    CHECK_STR(out, "hi ['-e']\n");
    CHECK_STR(error, "");
    CHECK(own.beats > 0);
}

static void a_file_with_words(void) {
    static const char words[] = "a\0b c";
    script_job.args = words;
    script_job.args_len = sizeof(words);
    file = "#!/sys/bin/python\nimport sys\nprint(sys.argv)\n";
    run(NULL, HEAP);
    CHECK(end_ok && file_marks == 3);
    CHECK_STR(out, "['/home/ann/f.py', 'a', 'b c']\n");
}

static void a_file_that_changes(void) {
    file = "print('half')\n";
    file_error = "the file changed while it was read";
    run(NULL, HEAP);
    CHECK(!end_ok);
    CHECK_STR(out, "");
    CHECK_STR(error, "OSError: the file changed while it was read");
}

static void a_module_of_the_users(void) {
    strcpy(script_job.home, "/home/ann");
    module_text = "v = 'a module of two pieces'\n";
    file = "import m, sys\nprint(m.v, sys.path)\n";
    run(NULL, HEAP);
    CHECK_STR(error, "");
    CHECK(end_ok);
    CHECK_STR(out, "a module of two pieces ['/home/ann', '/home/ann/lib', '/var/python/lib']\n");
}

// A script that isn't in its user's own home finds none of theirs.
static void no_home_no_lib(void) {
    module_text = "v = 1\n";
    file = "import sys\nprint(sys.path)\nimport m\n";
    run(NULL, HEAP);
    CHECK(!end_ok && strstr(error, "no module named 'm'"));
    CHECK_STR(out, "['/home/ann', '/var/python/lib']\n");
}

// A place that is somebody else's is passed over; a card error isn't.
static void places_that_cant_be_looked_in(void) {
    module_text = "v = 'mine'\n";
    run("import sys\nsys.path = ['/home/bob/lib', '/home/ann/lib']\nimport m\nprint(m.v)\n"
        "del sys.modules['m']\nsys.path[0] = '/broken'\nimport m", HEAP);
    CHECK_STR(out, "mine\n");
    CHECK(!end_ok && strstr(error, "OSError: /broken/m: card error"));
}

static void a_path_too_long(void) {
    run("import sys\nsys.path = ['/' + 'x' * 210]\nimport m", HEAP);
    CHECK(!end_ok && strstr(error, "no module named 'm'"));
}

static void an_error(void) {
    run("1/0", HEAP);
    CHECK(!end_ok);
    CHECK_STR(error, "Traceback (most recent call last):\n  File \"-e\", line 1, in <module>\n"
                     "ZeroDivisionError: divide by zero");
}

// The last line says what happened, so the front is what goes.
static void a_long_traceback(void) {
    run("def f(n):\n return f(n - 1) if n else 1/0\nf(30)", HEAP);
    CHECK(!end_ok && strlen(error) >= sizeof(error) - 2);
    static const char last[] = "\nZeroDivisionError: divide by zero";
    CHECK_STR(error + strlen(error) - (sizeof(last) - 1), last);
}

static void one_long_line(void) {
    run("raise ValueError('x' * 1000 + 'end')", HEAP);
    CHECK(!end_ok && strlen(error) >= sizeof(error) - 2);
    CHECK_STR(error + strlen(error) - 4, "xend");
}

static void too_little_memory(void) {
    run("print(1)", 4096);
    CHECK(!end_ok);
    CHECK_STR(error, "not enough memory to start");
}

// Asked to stop, a script still runs its `finally`.
static void a_stop_runs_finally(void) {
    stop_after_print = 1;
    run("try:\n print('on')\n while True: pass\nfinally:\n print('closed')", HEAP);
    CHECK(!end_ok);
    CHECK_STR(out, "on\nclosed\n");
    CHECK(strstr(error, "KeyboardInterrupt"));
    CHECK(now < 1000000);
}

// One that catches it is ended 2 s later, and nothing more of it runs.
static void a_stop_that_is_caught(void) {
    stop_after_print = 1;
    run("print('on')\nwhile True:\n try:\n  while True: pass\n except: print('no')\n finally: x = 1", HEAP);
    CHECK(!end_ok);
    CHECK_STR(out, "on\nno\n");
    CHECK_STR(error, "interrupted");
    CHECK(now >= 2000000 && now < 2100000);
}

static void prompt(const char *const *lines) {
    typed = lines;
    script_job.repl = true;
    run(NULL, HEAP);
}

static void a_prompt(void) {
    prompt((const char *const[]){"import sys; sys.argv", "abc = 3", "\tab", "def f(n):", "  return n * abc", "", "f(2)",
                                 "1/0", "abc", NULL});
    CHECK(end_ok);
    CHECK_STR(error, "");
    CHECK_STR(out, "['']\n||[abc][abs]++|6\n|Traceback (most recent call last):\n  File \"<stdin>\", line 1, in <module>\n"
                   "ZeroDivisionError: divide by zero\n|3\n|");
}

static void a_prompt_left_by_exit(void) {
    prompt((const char *const[]){"exit()", "print('no')", NULL});
    CHECK(end_ok && taken == 1);
    CHECK_STR(out, "");
}

static void a_prompt_left_with_words(void) {
    prompt((const char *const[]){"exit('why')", "print('no')", NULL});
    CHECK(!end_ok && taken == 1);
    CHECK_STR(error, "why");
}

static void a_prompts_unfinished_statement_is_dropped(void) {
    reset_at = 2;
    prompt((const char *const[]){"if True:", "5", NULL});
    CHECK_STR(out, "+5\n|");
}

// Each line has both stages of a stop, from its own start: the second isn't aborted by the first one's stop.
static void a_prompts_lines_are_stopped_each(void) {
    prompt((const char *const[]){"def f():", " while True:", "  try:", "   print('!')", "   while True: pass",
                                 "  except: pass", "", "f()", "print('a')", "try:", " print('b!')", " while True: pass",
                                 "finally: print('c')", "", "4", NULL});
    CHECK(end_ok);
    CHECK_STR(error, "");
    CHECK(stop_taken_us[8] >= 2000000 && stop_taken_us[8] < 2100000);
    CHECK(stop_taken_us[14] < 1000000);
    const char *end = strstr(out, "|a\n|");
    CHECK(end && !strncmp(end, "|a\n|++++b!\nc\nTraceback", 22));
    CHECK(strstr(out, "KeyboardInterrupt"));
    CHECK_STR(out + strlen(out) - 3, "4\n|");
}

#define CHILD(test) TEST(test##_) { CHECK_EQ(in_child(test), 0); }
CHILD(a_good_script)
CHILD(a_file_with_words)
CHILD(a_file_that_changes)
CHILD(a_module_of_the_users)
CHILD(no_home_no_lib)
CHILD(a_path_too_long)
CHILD(places_that_cant_be_looked_in)
CHILD(an_error)
CHILD(a_long_traceback)
CHILD(one_long_line)
CHILD(too_little_memory)
CHILD(a_stop_runs_finally)
CHILD(a_stop_that_is_caught)
CHILD(a_prompt)
CHILD(a_prompt_left_by_exit)
CHILD(a_prompt_left_with_words)
CHILD(a_prompts_unfinished_statement_is_dropped)
CHILD(a_prompts_lines_are_stopped_each)

TEST_MAIN(RUN(a_good_script_); RUN(a_file_with_words_); RUN(a_file_that_changes_); RUN(an_error_);
          RUN(a_long_traceback_); RUN(one_long_line_); RUN(too_little_memory_); RUN(a_stop_runs_finally_);
          RUN(a_stop_that_is_caught_); RUN(a_module_of_the_users_); RUN(no_home_no_lib_);
          RUN(a_path_too_long_); RUN(places_that_cant_be_looked_in_);
          RUN(a_prompt_);
          RUN(a_prompt_left_by_exit_);
          RUN(a_prompt_left_with_words_);
          RUN(a_prompts_unfinished_statement_is_dropped_);
          RUN(a_prompts_lines_are_stopped_each_);)
