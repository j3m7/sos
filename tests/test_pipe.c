// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/shell/pipe.c: the line's grammar after the command, the filters grep, head,
// tail, wc and tee, and the redirect (a quiet tee). Built twice: as on a Pico 2 W (no PSRAM pool)
// and, as test_pipe_psram, over a pool (core/psheap.c over a buffer, docs/design/psram.md §7
// phase 3), where a chain's ring is HEAP_BULK's.

#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>

#include "core/heap.h"
#include "core/heaptag.h"
#ifdef SOS_PIPE_PSRAM
#include "core/psheap.h"
#endif
#include "shell/pipe.h"
#include "shell/shell.h"
#include "test.h"

// The heap's free bytes as core/heap.c would say (heap_alloc_reserved() asks): plenty, unless a
// test says otherwise (#541).
static size_t fake_heap_free = 1024 * 1024;
size_t heap_free(void) {
    return fake_heap_free;
}


#ifdef SOS_PIPE_PSRAM
#define POOL (256 * 1024)
static _Alignas(16) uint64_t region[POOL / sizeof(uint64_t)];

// Take all the pool will give but about `left` bytes, under HEAP_HEALTH; give it back with drain().
static void *fill[64];
static void fill_pool_but(size_t left) {
    for (int i = 0; i < 64 && psheap_largest_free() > left; i++)
        fill[i] = heap_alloc_in(HEAP_HEALTH, HEAP_BULK, psheap_largest_free() - left);
    CHECK(psheap_largest_free() <= left);
}

static void drain(void) {
    for (int i = 0; i < 64; i++) {
        heap_release(HEAP_HEALTH, fill[i]);
        fill[i] = NULL;
    }
}
#endif

// Only SRAM for the rings, as on a Pico 2 W: the pool, if any, is filled until sram_done().
static void sram_only(void) {
#ifdef SOS_PIPE_PSRAM
    fill_pool_but(0);
#endif
}

static void sram_done(void) {
#ifdef SOS_PIPE_PSRAM
    drain();
#endif
}

// --- fakes -----------------------------------------------------------------------------------

static shell_t sh;
static char said[512];          // what the stages printed (usage, errors)

void shell_printf(shell_t *s, const char *fmt, ...) {
    (void)s;
    size_t n = strlen(said);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(said + n, sizeof(said) - n, fmt, ap);
    va_end(ap);
}

static char out[16384];         // what reached the sink
static size_t out_len;

static void sink(shell_t *s, const char *buf, size_t len) {
    CHECK(s == &sh);
    CHECK(len > 0);
    CHECK(out_len + len < sizeof(out));
    if (out_len + len >= sizeof(out))
        return;
    memcpy(out + out_len, buf, len);
    out_len += len;
    out[out_len] = '\0';
}

// Messages (tee's errors and notes): the real shell sends them to the terminal, which in these
// tests is the sink.
void shell_eprintf(shell_t *s, const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > 0)
        sink(s, buf, (size_t)n < sizeof(buf) ? (size_t)n : sizeof(buf) - 1);
}

// The command tables pipe_find_commands() looks in: `rd` reads a pipe, `ls` doesn't.
static const shell_cmd_t t_cmds[] = {
    {"rd", NULL, NULL, NULL, SHELL_STDIN},
    {"ls", NULL, NULL, NULL, 0},
    {0},
};
static const shell_cmd_t *const t_tables[] = {t_cmds, NULL};

const shell_cmd_t *const *shell_command_tables(const shell_t *s) {
    (void)s;
    return t_tables;
}

const shell_cmd_t *const *shell_all_tables(void) {
    return t_tables;
}

// The scripts a name stands for (run-by-name.md): `app` is Lua, `tool` a shell script, `odd` is
// refused. Every word it is asked about is noted.
static char byname_asked[64];
static int byname_nwords;
byname_kind_t shell_byname(shell_t *s, const char *word, int nwords, char *path, size_t psize,
                           script_opts_t *opts, char *msg, size_t msize) {
    (void)s, (void)opts;
    snprintf(byname_asked, sizeof(byname_asked), "%s", word);
    byname_nwords = nwords;
    const char *base = strrchr(word, '/');
    base = base ? base + 1 : word;
    snprintf(path, psize, "/var/bin/%s", base);
    if (!strcmp(base, "app"))
        return BYNAME_LUA;
    if (!strcmp(base, "prog"))
        return BYNAME_NATIVE;
    if (!strcmp(base, "tool"))
        return nwords ? (snprintf(msg, msize, "%s: a shell script takes no words", base),
                         BYNAME_REFUSED)
                      : BYNAME_SH;
    if (!strcmp(base, "odd")) {
        snprintf(msg, msize, "odd: unknown interpreter '/x' (#!/sys/bin/lua runs Lua)");
        return BYNAME_REFUSED;
    }
    return BYNAME_NOT;
}

// The card behind tee: one file, in memory. `card_fail_at` makes the write that would pass that
// many bytes fail; `card_refuse` makes the open fail (as a protected path does).
static char card[1024];
static size_t card_len;
static char card_path[64];
static bool card_open, card_refuse;
static size_t card_fail_at;
static int card_opens, card_closes;
static int card_dummy;

bool pipe_file_check(shell_t *s, const char *name, char *path, size_t size, uint32_t *gen) {
    *gen = 1;
    if (card_refuse) {
        shell_printf(s, "tee: %s: not allowed to change this path (needs root)\n", name);
        return false;
    }
    snprintf(path, size, "%s", name);
    return true;
}

static const char *card_open_fails;         // the open fails with this text (NULL: it works)

pipe_file_t *pipe_file_open(shell_t *s, const char *path, bool append, uint32_t gen,
                            const char **why) {
    CHECK(s == &sh);                        // the line's shell: files.c opens as it
    CHECK_EQ(gen, 1);
    if (card_open_fails) {
        *why = card_open_fails;
        return NULL;
    }
    CHECK(!card_open);
    card_open = true;
    card_opens++;
    snprintf(card_path, sizeof(card_path), "%s", path);
    if (!append)
        card_len = 0;
    return (pipe_file_t *)&card_dummy;
}

const char *pipe_file_write(pipe_file_t *f, const char *buf, size_t len) {
    CHECK(f == (pipe_file_t *)&card_dummy && card_open);
    if (card_fail_at && card_len + len > card_fail_at)
        return "card full";
    CHECK(card_len + len <= sizeof(card));
    memcpy(card + card_len, buf, len);
    card_len += len;
    return NULL;
}

const char *pipe_file_close(pipe_file_t *f) {
    CHECK(f == (pipe_file_t *)&card_dummy && card_open);
    card_open = false;
    card_closes++;
    return NULL;
}

static void card_reset(void) {
    card_len = 0;
    card_open = card_refuse = false;
    card_open_fails = NULL;
    card_fail_at = 0;
    card_opens = card_closes = 0;
}

// --- helpers ---------------------------------------------------------------------------------

static pipeline_t p;

// Open what follows a command: `rest` starts with its first operator ("| grep x", "> f"), split
// into words as the shell splits a line.
static bool open_rest(const char *rest) {
    static char text[256];
    static words_t w;
    snprintf(text, sizeof(text), "%s", rest);
    said[0] = '\0';
    out_len = 0;
    out[0] = '\0';
    memset(&p, 0, sizeof(p));
    CHECK(words_split(text, &w) == NULL);
    if (!pipe_open(&sh, &p, &w, 0))
        return false;
    p.out = sink;
    return true;
}

// The stages after a command's first '|' ("grep x | more").
static bool open_stages(const char *stages) {
    char rest[256];
    snprintf(rest, sizeof(rest), "| %s", stages);
    return open_rest(rest);
}

// Run `stages` over in[0..len): in two writes split at `cut` (0 or len: one write), or one byte
// a write when `cut` is SIZE_MAX. Then end the chain. The output is in `out`; *done says the
// stream was shut.
static void run_cut(const char *stages, const char *in, size_t len, size_t cut, bool *done) {
    CHECK(open_stages(stages));
    if (cut == SIZE_MAX) {
        for (size_t i = 0; i < len; i++)
            pipe_write(&p, in + i, 1);
    } else {
        pipe_write(&p, in, cut);
        pipe_write(&p, in + cut, len - cut);
    }
    if (done)
        *done = p.done;
    pipe_end(&p);
    CHECK(p.first == NULL && !p.done);
}

// The output of `stages` over `in`, checked to be the same however the input is split: at every
// byte boundary, and a byte at a time.
static const char *run_n(const char *stages, const char *in, size_t len) {
    static char whole[sizeof(out)];
    size_t used = heap_tag_used(HEAP_EDIT);
    run_cut(stages, in, len, 0, NULL);
    memcpy(whole, out, out_len + 1);
    size_t whole_len = out_len;
    for (size_t cut = 1; cut <= len; cut++) {
        run_cut(stages, in, len, cut, NULL);
        if (out_len != whole_len || memcmp(out, whole, whole_len)) {
            fprintf(stderr, "  %s: split at %zu: got \"%s\", whole \"%s\"\n", stages, cut, out,
                    whole);
            CHECK(false);
            break;
        }
    }
    run_cut(stages, in, len, SIZE_MAX, NULL);
    CHECK(out_len == whole_len && !memcmp(out, whole, whole_len));
    CHECK_EQ(heap_tag_used(HEAP_EDIT), used);       // everything freed
    memcpy(out, whole, whole_len + 1);
    out_len = whole_len;
    return out;
}
#define run(stages, in) run_n((stages), (in), strlen(in))

#define CHECK_STR(got, want) do {                                                           \
        const char *g_ = (got), *w_ = (want);                                               \
        test_checks++;                                                                      \
        if (strcmp(g_, w_)) {                                                               \
            test_failures++;                                                                \
            fprintf(stderr, "%s:%d: %s:\n  got:      \"%s\"\n  expected: \"%s\"\n",          \
                    __FILE__, __LINE__, test_current, g_, w_);                              \
        }                                                                                   \
    } while (0)

// --- tests -----------------------------------------------------------------------------------

static const char *const text = "a fox\nno\nFox two\n\nthe last fox";

TEST(grep_passes_matching_lines) {
    CHECK_STR(run("grep fox", text), "a fox\nthe last fox\n");      // a newline added at the end
    CHECK_STR(run("grep -i fox", text), "a fox\nFox two\nthe last fox\n");
    CHECK_STR(run("grep -v fox", text), "no\nFox two\n\n");
    CHECK_STR(run("grep -n fox", text), "1:a fox\n5:the last fox\n");
    CHECK_STR(run("grep -vn -i fox", text), "2:no\n4:\n");
    CHECK_STR(run("grep -v -n -i fox", text), "2:no\n4:\n");
    CHECK_STR(run("grep zebra", text), "");
    CHECK_STR(run("grep FOX", text), "");                           // exact case without -i
    CHECK_STR(run("grep -i fOX", "x\nFOX\n"), "FOX\n");
}

TEST(grep_text_is_one_word_and_may_start_with_a_dash) {
    CHECK_STR(run("grep 'last fox'", text), "the last fox\n");      // spaces: quoted
    CHECK_STR(run("grep \"a  fox\"", text), "");                    // two spaces: not "a fox"
    CHECK_STR(run("grep a\\ fox", text), "a fox\n");
    CHECK_STR(run("grep -- -x", "a-x\nb\n"), "a-x\n");              // behind `--`: the text
    CHECK_STR(run("grep -- -v", "a-v\nb\n"), "a-v\n");
    CHECK_STR(run("grep fox -vn", text), "2:no\n3:Fox two\n4:\n");   // options behind it too
    CHECK(!open_stages("grep -x fox"));                             // one it doesn't have
    CHECK_STR(out, "grep: -x: unknown option (a text that starts with '-' goes behind '--')\n");
    CHECK(!open_stages("grep --color fox"));
    CHECK_STR(out, "grep: --color: unknown option (a text that starts with '-' goes behind '--')\n");
    CHECK_STR(run("grep -v -", "a-x\nb\n"), "b\n");
    CHECK_STR(run("grep -i -- '-N'", "a-n\nb\n"), "a-n\n");
    CHECK_STR(run("grep 'a|b'", "a|b\nab\n"), "a|b\n");             // a quoted '|' is text
    // More than one word (sh would take the rest for files): the usage, nothing opened.
    CHECK(!open_stages("grep last fox"));
    CHECK_STR(out, "usage: <command> | grep [-vinq] <text>\n");
    CHECK(!open_stages("grep ''"));                                 // an empty text
    CHECK_STR(out, "usage: <command> | grep [-vinq] <text>\n");
}

// -q shows nothing and has enough with the first line that would be shown.
TEST(grep_q_is_quiet_and_stops_early) {
    CHECK_STR(run("grep -q fox", text), "");
    CHECK(open_stages("grep -q fox"));
    pipe_write(&p, "no\nstill no\n", 12);
    CHECK(!p.done);
    pipe_write(&p, "a fox\nmore\n", 11);
    CHECK(p.done);
    pipe_end(&p);
    CHECK_STR(out, "");
    CHECK(open_stages("grep -qv fox"));
    pipe_write(&p, "a fox\nno\n", 9);
    CHECK(p.done);
    pipe_end(&p);
    card_reset();
    CHECK(open_stages("tee /g | grep -q fox"));     // the file gets it all
    pipe_write(&p, "a fox\n", 6);
    CHECK(!p.done);
    pipe_write(&p, "more\n", 5);
    pipe_end(&p);
    CHECK_EQ(card_len, 11);
}

TEST(grep_cuts_long_lines_into_pieces) {
    char in[1400];
    memset(in, 'a', 1200);
    memcpy(in + 600, "fox", 3);             // in the second piece (bytes 512-1023)
    in[1200] = '\n';
    strcpy(in + 1201, "fox\n");
    const char *got = run("grep fox", in);
    CHECK_EQ(strlen(got), 512 + 1 + 4);
    CHECK(!memcmp(got + 600 - 512, "fox", 3));
    CHECK(!strcmp(got + 513, "fox\n"));
    // Pieces of one line share its number.
    got = run("grep -n a", in);
    CHECK(!strncmp(got, "1:aaa", 5));
    CHECK_EQ(strlen(got), 3 * 2 + 512 + 512 + 176 + 3);
    // A line of exactly PIPE_LINE_MAX bytes is one piece.
    memset(in, 'b', PIPE_LINE_MAX);
    strcpy(in + PIPE_LINE_MAX, "\nb\n");
    got = run("grep -n b", in);
    CHECK_EQ(strlen(got), 2 + PIPE_LINE_MAX + 1 + 4);
    CHECK(!strcmp(got + 2 + PIPE_LINE_MAX + 1, "2:b\n"));
    // ...and its '\n' doesn't make an empty second piece: -v shows no blank line for it.
    got = run("grep -vn fox", in);
    CHECK_EQ(strlen(got), 2 + PIPE_LINE_MAX + 1 + 4);
    CHECK(!strcmp(got + 2 + PIPE_LINE_MAX + 1, "2:b\n"));
    memset(in, 'c', 2 * PIPE_LINE_MAX);
    strcpy(in + 2 * PIPE_LINE_MAX, "\n");
    got = run("grep -v fox", in);
    CHECK_EQ(strlen(got), 2 * (PIPE_LINE_MAX + 1));
}

TEST(head_passes_the_first_lines_then_shuts) {
    CHECK_STR(run("head 2", "1\n2\n3\n4\n"), "1\n2\n");
    CHECK_STR(run("head", "1\n2\n3\n"), "1\n2\n3\n");
    CHECK_STR(run("head 3", "1\n2"), "1\n2");                       // as it came
    bool done;
    run_cut("head 2", "1\n2\n3\n", 6, 0, &done);
    CHECK(done);
    run_cut("head 2", "1\n2\n3\n", 6, 3, &done);
    CHECK(done);
    run_cut("head 4", "1\n2\n3\n", 6, 0, &done);
    CHECK(!done);
    // Once shut, what follows is dropped before any stage sees it.
    CHECK(open_stages("head 1 | wc"));
    pipe_write(&p, "a b\nc\n", 6);
    CHECK(p.done);
    pipe_write(&p, "more\n", 5);
    pipe_end(&p);
    CHECK_STR(out, "1 2 4\n");
}

TEST(tee_writes_the_file_and_passes_the_bytes_on) {
    card_reset();
    CHECK_STR(run("tee /f", "a\nb\nc"), "a\nb\nc");
    CHECK(card_len == 5 && !memcmp(card, "a\nb\nc", 5));
    CHECK_STR(card_path, "/f");
    CHECK(!card_open);
    // After a filter, it saves what that let through; before one, everything.
    CHECK_STR(run("grep a | tee /g | wc", "a\nb\na2\n"), "2 2 5\n");
    CHECK(card_len == 5 && !memcmp(card, "a\na2\n", 5));
    CHECK_STR(run("tee /g | grep a", "a\nb\na2\n"), "a\na2\n");
    CHECK(card_len == 7);
    CHECK(card_opens == card_closes);
}

TEST(tee_a_appends) {
    card_reset();
    CHECK_STR(run("tee /f", "one\n"), "one\n");
    run_cut("tee -a /f", "two\n", 4, 0, NULL);
    CHECK(card_len == 8 && !memcmp(card, "one\ntwo\n", 8));
    run_cut("tee -a  /f", "3\n", 2, 0, NULL);
    CHECK(card_len == 10);
    run_cut("tee /f", "new\n", 4, 0, NULL);          // without -a it is replaced
    CHECK(card_len == 4 && !memcmp(card, "new\n", 4));
}

TEST(tee_parses_its_arguments) {
    card_reset();
    CHECK(!open_stages("tee"));
    CHECK(strstr(said, "usage: <command> | tee [-a] <path>") != NULL);
    CHECK(!open_stages("tee -a"));
    CHECK(!open_stages("tee a b"));                 // one path: a name with spaces is quoted
    CHECK(!open_stages("tee -a a b"));
    CHECK(!open_stages("tee ''"));
    CHECK(card_opens == 0);
    CHECK(open_stages("tee -ax"));                  // a path that starts with a dash
    CHECK(card_opens == 0);                         // nothing opened until output arrives
    pipe_write(&p, "x", 1);
    CHECK_STR(card_path, "-ax");
    pipe_close(&p);
    // A later stage that doesn't parse leaves the file alone: it was never opened.
    card_reset();
    CHECK(!open_stages("tee /notes | head x"));
    CHECK(card_opens == 0 && !card_open);
    // No output at all still makes the file, empty, at the end.
    card_reset();
    CHECK(open_stages("tee /empty"));
    pipe_end(&p);
    CHECK(card_opens == 1 && card_closes == 1 && card_len == 0);
    // An open that fails on the first output is said at the sink, once, and the line ends; what
    // the write owed still passes (the grep sees "wifi" and keeps it).
    card_reset();
    card_open_fails = "no such directory";
    CHECK(open_stages("tee /nodir/x | grep wifi"));
    pipe_write(&p, "wifi up\n", 8);
    CHECK(p.done && card_opens == 0);
    CHECK_STR(out, "wifi up\ntee: /nodir/x: no such directory\n");
    pipe_end(&p);
    CHECK_STR(out, "wifi up\ntee: /nodir/x: no such directory\n");
    // ...and for an empty output, at the end.
    card_reset();
    card_open_fails = "no such directory";
    CHECK(open_stages("tee /nodir/y"));
    pipe_end(&p);
    CHECK_STR(out, "tee: /nodir/y: no such directory\n");
    card_open_fails = NULL;
    // An error reaches the sink even when a later filter would drop it.
    card_reset();
    card_fail_at = 2;
    CHECK(open_stages("tee /f | grep zzz"));
    pipe_write(&p, "abc\n", 4);
    CHECK(p.done);
    CHECK_STR(out, "tee: /f: card full\n");
    pipe_end(&p);
    // A refused path stops the line before the command runs, with the permission's message.
    card_refuse = true;
    CHECK(!open_stages("grep a | tee /certs/x"));
    CHECK_STR(said, "tee: /certs/x: not allowed to change this path (needs root)\n");
    CHECK(p.first == NULL);
}

TEST(tee_cancelled_leaves_a_partial_file_and_closes_it) {
    card_reset();
    CHECK(open_stages("tee /f | wc"));
    pipe_write(&p, "abc\n", 4);
    pipe_close(&p);                                 // Ctrl-C: no end()
    CHECK(card_len == 4 && !card_open && card_closes == 1);
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

TEST(tee_write_error_says_so_once_and_shuts) {
    card_reset();
    card_fail_at = 6;
    CHECK(open_stages("tee /f"));
    pipe_write(&p, "abc\n", 4);
    CHECK(!p.done && card_len == 4);
    pipe_write(&p, "defg\n", 5);                   // would pass 6: refused
    CHECK(p.done && !card_open);
    CHECK_STR(said, "");                            // the message goes down the line, not aside
    CHECK_STR(out, "abc\ndefg\ntee: /f: card full\n");    // after what this write owed
    pipe_write(&p, "more\n", 5);                   // dropped: the line is shut
    pipe_end(&p);
    CHECK(card_len == 4 && card_closes == 1);
    CHECK_STR(out, "abc\ndefg\ntee: /f: card full\n");    // not said again
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

TEST(tail_keeps_the_last_lines) {
    CHECK_STR(run("tail 2", "a\nb\nc\n"), "b\nc\n");
    CHECK_STR(run("tail 2", "a\nb\nc"), "b\nc");                    // a last line without '\n'
    CHECK_STR(run("tail 5", "a\nb\n"), "a\nb\n");
    CHECK_STR(run("tail", "1\n2\n3\n4\n5\n6\n7\n8\n9\n10\n11\n12\n"),
              "3\n4\n5\n6\n7\n8\n9\n10\n11\n12\n");
    CHECK_STR(run("tail 1", "\n\n\n"), "\n");
    CHECK_STR(run("tail 3", ""), "");
}

TEST(tail_evicts_whole_lines_at_the_ring_cap) {
    // 100 lines of 100 bytes: the ring (4 KB) holds 40 of them whole, whatever was asked.
    static char in[10001];
    for (int i = 0; i < 100; i++)
        snprintf(in + i * 100, 101, "line %03d %090d\n", i, 0);
    const char *got = run_n("tail 50", in, 10000);
    CHECK_EQ(strlen(got), 40 * 100);
    CHECK(!strncmp(got, "line 060 ", 9));
    CHECK(!strcmp(got + 3900, in + 9900));
    // A line longer than the ring: its end.
    static char big[5003];
    memset(big, 'x', 5000);
    strcpy(big + 5000, "\n");
    got = run_n("tail 1", big, 5001);
    CHECK_EQ(strlen(got), TAIL_MAX);
    CHECK(got[TAIL_MAX - 1] == '\n' && got[0] == 'x' && got[TAIL_MAX - 2] == 'x');
}

TEST(wc_counts_as_unix_wc) {
    CHECK_STR(run("wc", "hello world\n  two  words \n\nlast"), "3 5 31\n");
    CHECK_STR(run("wc", ""), "0 0 0\n");
    CHECK_STR(run("wc", "one\ttwo\rthree\vfour\ffive\n"), "1 5 24\n");
    CHECK_STR(run("wc", "caf\xc3\xa9 ol\xc3\xa9\n"), "1 2 11\n");   // bytes, not characters
}

// As GNU's: lines, words, bytes, in that order whatever the options' order.
TEST(wc_shows_the_counts_asked_for) {
    CHECK_STR(run("wc -l", "x y\nz"), "1\n");
    CHECK_STR(run("wc -w", "x y\nz"), "3\n");
    CHECK_STR(run("wc -c", "x y\nz"), "5\n");
    CHECK_STR(run("wc -cl", "x y\nz"), "1 5\n");
    CHECK_STR(run("wc -c -w -l", "x y\nz"), "1 3 5\n");
}

TEST(head_and_tail_take_options) {
    CHECK_STR(run("head -n 2", "a\nb\nc\n"), "a\nb\n");
    CHECK_STR(run("head -2", "a\nb\nc\n"), "a\nb\n");
    CHECK_STR(run("tail -n2", "a\nb\nc\n"), "b\nc\n");
    CHECK_STR(run("tail -2", "a\nb\nc\n"), "b\nc\n");
    CHECK_STR(run("head -n 0", "a\nb\nc\n"), "");
    CHECK_STR(run("tail -n 0", "a\nb\nc"), "");
    CHECK_STR(run("head -c 3", "a\nb\nc\n"), "a\nb");
    CHECK_STR(run("head -c 0", "ab"), "");
    CHECK_STR(run("head -c 9", "ab"), "ab");
    CHECK_STR(run("tail -c 3", "a\nb\nc\n"), "\nc\n");
    CHECK_STR(run("tail -c 0", "ab"), "");
    CHECK_STR(run("tail -c 4096", "ab"), "ab");
    CHECK_STR(run("tail -n +2", "a\nb\nc"), "b\nc");
    CHECK_STR(run("tail -n +1", "a\nb\n"), "a\nb\n");
    CHECK_STR(run("tail -n +0", "a\nb\n"), "a\nb\n");
    CHECK_STR(run("tail -n +4", "a\nb\nc\n"), "");
    CHECK_STR(run("tail -c +3", "abcd"), "cd");
    CHECK_STR(run("tail -n +2 | head -n 1", "a\nb\nc\n"), "b\n");
    CHECK(open_stages("head -n 0"));
    pipe_write(&p, "a", 1);                     // the command ends at once
    CHECK(p.done);
    pipe_close(&p);
}

TEST(stages_chain) {
    CHECK_STR(run("grep o | head 2", "one\ntwo\nthree\nfour\n"), "one\ntwo\n");
    CHECK_STR(run("head 2 | wc", "one two\nthree\nfour\n"), "2 3 14\n");
    CHECK_STR(run("tail 3 | grep -n f", "a\nfive\nb\nfour\n"), "1:five\n3:four\n");
    CHECK_STR(run("grep -v x|tail 1|wc", "a\nx\nb c\n"), "1 2 4\n");
    CHECK(open_stages("grep x | more"));
    CHECK(p.sink == PIPE_SINK_PAGER && p.first != NULL);
    pipe_close(&p);
    CHECK(open_stages("more"));
    CHECK(p.sink == PIPE_SINK_PAGER && p.first == NULL);
    pipe_write(&p, "as is\n", 6);           // no filter: straight to the sink
    CHECK_STR(out, "as is\n");
    CHECK(open_stages("wc"));
    CHECK(p.sink == PIPE_SINK_TERMINAL);
    pipe_close(&p);
}

TEST(close_drops_what_is_held) {
    size_t used = heap_tag_used(HEAP_EDIT);
    CHECK(open_stages("grep a | tail 2 | wc"));
    CHECK(heap_tag_used(HEAP_EDIT) > used);
    pipe_write(&p, "a\nb\na\npartial a", 15);
    pipe_close(&p);
    CHECK_EQ(out_len, 0);
    CHECK(p.first == NULL);
    CHECK_EQ(heap_tag_used(HEAP_EDIT), used);
}

TEST(stages_that_do_not_parse_say_why) {
    static const struct {
        const char *stages, *says;
    } bad[] = {
        {"grep", "usage: <command> | grep [-vinq] <text>\n"},
        {"grep -v -n", "usage: <command> | grep"},
        {"grep 01234567890123456789012345678901234567890123456789012345678901234",
         "grep: the text is longer than 64 bytes\n"},
        {"head x", "usage: <command> | head [-n <lines> | -c <bytes>]"},
        {"head 0", "usage: <command> | head"},
        {"head 1000000", "usage: <command> | head"},
        {"head 5 6", "usage: <command> | head"},
        {"head -n 5 6", "usage: <command> | head"},
        {"head -q 5", "head: -q: unknown option\n"},
        {"head -n x", "head: x: not a number from 0 to 999999\n"},
        {"tail -n", "tail: -n: a value is missing\n"},
        {"head -n +3", "head: +3: not a number from 0 to 999999\n"},
        {"tail -n +", "tail: +: not a number from 0 to 999999\n"},
        {"head -c x", "head: x: not a number from 0 to 999999\n"},
        {"tail -c 4097", "tail: -c 4097: 4096 at most after a '|' (a file has no such limit)\n"},
        {"wc -x", "wc: -x: unknown option\n"},
        {"wc x", "usage: <command> | wc [-lwc]\n"},
        {"more x", "usage: <command> | more\n"},
        {"more | wc", "more: only at the end of the line\n"},
        {"head | wc | tail | head | grep x", "grep: 4 filters in a line at most\n"},
        {"grep x | head y | more", "usage: <command> | head"},
    };
    size_t used = heap_tag_used(HEAP_EDIT);
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        out[out_len = 0] = '\0';
        if (open_stages(bad[i].stages)) {
            fprintf(stderr, "  \"%s\" parsed\n", bad[i].stages);
            CHECK(false);
            pipe_close(&p);
            continue;
        }
        const char *what = said[0] ? said : out;    // printed, or a message (shell_eprintf())
        if (strncmp(what, bad[i].says, strlen(bad[i].says)))
            fprintf(stderr, "  \"%s\" said \"%s\"\n", bad[i].stages, what);
        CHECK(!strncmp(what, bad[i].says, strlen(bad[i].says)));
        CHECK(p.first == NULL && p.sink == PIPE_SINK_TERMINAL);
    }
    CHECK_EQ(heap_tag_used(HEAP_EDIT), used);   // what parsed before the bad stage is freed
    CHECK(open_stages("head 999999 | tail 1 | grep -vin x | wc"));     // four is fine
    pipe_close(&p);
}

TEST(tee_takes_a_quoted_path_with_spaces) {
    card_reset();
    CHECK(open_stages("tee 'my notes.txt'"));
    pipe_write(&p, "x\n", 2);
    pipe_end(&p);
    CHECK_STR(card_path, "my notes.txt");
    CHECK(open_stages("tee -a \"a b\""));
    pipe_close(&p);
    char longer[SHELL_PATH_MAX + 16];               // the length check stays
    memset(longer, 'x', SHELL_PATH_MAX + 1);
    strcpy(longer + SHELL_PATH_MAX + 1, "");
    char line[SHELL_PATH_MAX + 32];
    snprintf(line, sizeof(line), "tee %s", longer);
    CHECK(!open_stages(line));
    CHECK_STR(said, "usage: <command> | tee [-a] <path>\n");
}

TEST(redirect_is_a_quiet_tee) {
    card_reset();
    CHECK(open_rest("> /f"));
    CHECK(p.first != NULL && p.sink == PIPE_SINK_TERMINAL);
    CHECK(card_opens == 0);                         // opened on the first output
    pipe_write(&p, "one\n", 4);
    pipe_end(&p);
    CHECK_STR(out, "");                             // nothing passed on
    CHECK(card_len == 4 && !memcmp(card, "one\n", 4) && !card_open);
    CHECK_STR(card_path, "/f");
    CHECK(open_rest(">> /f"));                      // appended
    pipe_write(&p, "two\n", 4);
    pipe_end(&p);
    CHECK(card_len == 8 && !memcmp(card, "one\ntwo\n", 8));
    CHECK(open_rest(">/f"));                        // replaced; no space needed
    pipe_end(&p);                                   // an empty output still makes the file
    CHECK(card_len == 0 && card_opens == 3);
    // After filters: the file gets what they let through.
    CHECK(open_rest("| grep a | head 1 > '/my file'"));
    pipe_write(&p, "b\na1\na2\n", 9);
    pipe_end(&p);
    CHECK_STR(out, "");
    CHECK(card_len == 3 && !memcmp(card, "a1\n", 3));
    CHECK_STR(card_path, "/my file");
    // Its errors reach the terminal, once.
    card_reset();
    card_fail_at = 2;
    CHECK(open_rest("> /f"));
    pipe_write(&p, "abc\n", 4);
    CHECK(p.done);
    pipe_end(&p);
    CHECK_STR(out, "tee: /f: card full\n");
    card_reset();
    card_refuse = true;                             // a refused path: before the command runs
    CHECK(!open_rest("> /certs/x"));
    CHECK_STR(said, "tee: /certs/x: not allowed to change this path (needs root)\n");
    // A redirect isn't one of the four filters.
    card_reset();
    CHECK(open_rest("| head 9 | tail 9 | grep x | wc > /f"));
    pipe_close(&p);
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

TEST(the_line_after_the_command_follows_the_grammar) {
    static const struct {
        const char *rest, *says;
    } bad[] = {
        {"| nosuch", "nosuch: not a filter (grep, head, tail, wc, tee, more)\n"},
        {"| morex", "morex: not a filter (grep, head, tail, wc, tee, more)\n"},
        {"| 'grep x'", "grep x: not a filter (grep, head, tail, wc, tee, more)\n"},
        {"| grep x | ", "|: a filter must follow (grep, head, tail, wc, tee, more)\n"},
        {"| | wc", "|: a filter must follow"},
        {"| > f", "|: a filter must follow"},
        {">", "usage: <command> > <path>\n"},
        {">>", "usage: <command> >> <path>\n"},
        {"> | wc", "usage: <command> > <path>\n"},
        {"> f | grep x", ">: only at the end of the line\n"},
        {"> f > g", ">: one in a line at most\n"},
        {">> f >> g", ">>: one in a line at most\n"},
        {"> f g", ">: one path (quote a name that has spaces)\n"},
        {"| more > f", "more: only at the end of the line\n"},
        {"| more | wc", "more: only at the end of the line\n"},
        {"| grep x > f | more", ">: only at the end of the line\n"},
    };
    card_reset();
    size_t used = heap_tag_used(HEAP_EDIT);
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        if (open_rest(bad[i].rest)) {
            fprintf(stderr, "  \"%s\" parsed\n", bad[i].rest);
            CHECK(false);
            pipe_close(&p);
            continue;
        }
        if (strncmp(said, bad[i].says, strlen(bad[i].says)))
            fprintf(stderr, "  \"%s\" said \"%s\"\n", bad[i].rest, said);
        CHECK(!strncmp(said, bad[i].says, strlen(bad[i].says)));
        CHECK(p.first == NULL && p.sink == PIPE_SINK_TERMINAL);
    }
    CHECK(card_opens == 0);                         // no file touched by a line that failed
    CHECK_EQ(heap_tag_used(HEAP_EDIT), used);
    // The grammar is checked before any stage opens: a refused tee path doesn't hide it.
    card_refuse = true;
    CHECK(!open_rest("| tee /certs/x | nosuch"));
    CHECK_STR(said, "nosuch: not a filter (grep, head, tail, wc, tee, more)\n");
    card_refuse = false;
    // No spaces needed around '|'.
    CHECK(open_rest("|head 1|wc"));
    pipe_write(&p, "a\nb\n", 4);
    pipe_end(&p);
    CHECK_STR(out, "1 1 2\n");
}

// pipe_find_commands() (run-by-name.md §5): a stage that is no filter and no built-in is looked
// up as a script. A Lua app is a command that reads the pipe; a shell script is refused as `sh`
// is; a refusal of the lookup is said; a name nothing knows is left to the stage parser.
static int find_stages(const char *line, int *at, const char **said_out) {
    static char copy[256];
    static words_t w;
    snprintf(copy, sizeof(copy), "%s", line);
    said[0] = '\0';
    byname_asked[0] = '\0';
    CHECK(words_split(copy, &w) == NULL);
    int argc = 0;
    while (argc < w.n && w.v[argc])
        argc++;
    int n = pipe_find_commands(&sh, &w, argc, at);
    *said_out = said;
    return n;
}

TEST(a_stage_that_is_a_script_is_looked_up_after_a_pipe) {
    int at[PIPE_CMDS_MAX];
    const char *says;
    CHECK_EQ(find_stages("ls | app", at, &says), 1);   // a Lua app reads the pipe
    CHECK(at[0] == 1);
    CHECK_STR(byname_asked, "app");
    CHECK_EQ(byname_nwords, 0);
    CHECK_EQ(find_stages("ls | prog 1 2", at, &says), 1);   // a native program does too
    CHECK_EQ(byname_nwords, 2);
    CHECK_EQ(find_stages("ls | app 1 \"b c\" | rd", at, &says), 2);
    CHECK(at[0] == 1 && at[1] == 5);
    CHECK_EQ(find_stages("ls | app x y | grep z", at, &says), 1);     // a filter after it
    CHECK(at[0] == 1);
    CHECK_STR(said, "");
    // A word with a '/' is looked up as a name is, for the file it names.
    CHECK_EQ(find_stages("ls | ./app a", at, &says), 1);
    CHECK_STR(byname_asked, "./app");
    CHECK_EQ(byname_nwords, 1);
    CHECK_EQ(find_stages("ls | /var/bin/app", at, &says), 1);
    // A shell script doesn't read a pipe, as `sh` doesn't; given words it is refused the lookup's way.
    CHECK_EQ(find_stages("ls | tool", at, &says), -1);
    CHECK_STR(said, "tool: doesn't read a pipe\n");
    CHECK_EQ(find_stages("ls | tool x", at, &says), -1);
    CHECK_STR(said, "tool: a shell script takes no words\n");
    CHECK_EQ(find_stages("ls | odd", at, &says), -1);
    CHECK(!strncmp(said, "odd: unknown interpreter", 24));
    // Nothing there: no stage of ours, and no word said (check_stages() says it isn't a filter).
    CHECK_EQ(find_stages("ls | nosuch", at, &says), 0);
    CHECK_STR(said, "");
    CHECK_STR(byname_asked, "nosuch");
    // Built-ins and filters first: never looked up.
    CHECK_EQ(find_stages("ls | rd | grep x | wc | more", at, &says), 1);
    CHECK_STR(byname_asked, "");
    CHECK_EQ(find_stages("ls | ls", at, &says), -1);          // a command that reads no pipe
    CHECK_STR(said, "ls: doesn't read a pipe\n");
    CHECK_STR(byname_asked, "");
}

// A chain's ring, and its growth, leave HEAP_RESERVE free for TLS (#541).
TEST(a_ring_leaves_the_heap_reserve) {
    pipe_ring_t r;
    sram_only();
    fake_heap_free = HEAP_RESERVE + PIPE_RING - 1;
    CHECK(!pipe_ring_init(&r));
    CHECK(!pipe_ring_put(&r, "x", 1));      // a ring that was refused takes nothing
    fake_heap_free = HEAP_RESERVE + PIPE_RING;
    CHECK(pipe_ring_init(&r));
    pipe_ring_free(&r);
    fake_heap_free = 1024 * 1024;
    sram_done();
}

#ifdef SOS_PIPE_PSRAM
// --- over a PSRAM pool (test_pipe_psram; psram.md §7 phase 3, #1162) ---------------------------
//
// Every case above runs again over a pool (those about SRAM's reserve fill it first). Then: that
// a ring lands in the pool and grows there, that a full pool sends it to SRAM, counted as a
// fallback, and that a ring the pool can't grow is over, as one SRAM can't grow is, without
// moving to SRAM.

static void fresh_pool(void) {
    psheap_reset_for_test();
    CHECK(psheap_init(region, POOL));
}

// Writes `n` bytes of a pattern; false at the first refused write.
static bool put_pattern(pipe_ring_t *r, size_t n) {
    char chunk[100];
    for (size_t at = 0; at < n; at += sizeof(chunk)) {
        size_t k = n - at < sizeof(chunk) ? n - at : sizeof(chunk);
        for (size_t i = 0; i < k; i++)
            chunk[i] = (char)('a' + (at + i) % 26);
        if (!pipe_ring_put(r, chunk, k))
            return false;
    }
    return true;
}

TEST(a_ring_lands_and_grows_in_the_pool) {
    pipe_ring_t r;
    size_t fb = heap_bulk_fallbacks();
    CHECK(pipe_ring_init(&r));
    CHECK_EQ(heap_pool_of(r.buf), HEAP_POOL_PSRAM);
    CHECK(heap_tag_used_in(HEAP_EDIT, HEAP_POOL_PSRAM) >= PIPE_RING);
    CHECK(put_pattern(&r, 3 * PIPE_RING));      // grows, within the pool
    CHECK(r.cap > PIPE_RING);
    CHECK_EQ(heap_pool_of(r.buf), HEAP_POOL_PSRAM);
    CHECK(heap_tag_used_in(HEAP_EDIT, HEAP_POOL_PSRAM) >= 3 * PIPE_RING);
    CHECK_EQ(heap_tag_used_in(HEAP_EDIT, HEAP_POOL_SRAM), 0);
    CHECK_EQ(heap_bulk_fallbacks(), fb);
    char got[3 * PIPE_RING];
    CHECK_EQ(pipe_ring_get(&r, got, sizeof(got)), (int)sizeof(got));
    bool same = true;
    for (size_t i = 0; i < sizeof(got); i++)
        same = same && got[i] == (char)('a' + i % 26);
    CHECK(same);
    pipe_ring_free(&r);
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

// The pool full: the ring falls back to SRAM, counted, and grows there.
TEST(a_full_pool_sends_the_ring_to_sram) {
    pipe_ring_t r;
    fill_pool_but(0);
    size_t fb = heap_bulk_fallbacks();
    CHECK(pipe_ring_init(&r));
    CHECK_EQ(heap_pool_of(r.buf), HEAP_POOL_SRAM);
    CHECK_EQ(heap_bulk_fallbacks(), fb + 1);
    CHECK(put_pattern(&r, 2 * PIPE_RING));
    CHECK_EQ(heap_pool_of(r.buf), HEAP_POOL_SRAM);
    CHECK_EQ(heap_tag_used_in(HEAP_EDIT, HEAP_POOL_PSRAM), 0);
    pipe_ring_free(&r);
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
    drain();
}

// Room in the pool for the ring, not for its growth: the writer is refused (over), as when SRAM
// runs out, and nothing moves to SRAM, which has plenty (psram.md §4.2).
TEST(a_ring_the_pool_cant_grow_is_over) {
    pipe_ring_t r;
    fill_pool_but(PIPE_RING + PIPE_RING / 2);
    CHECK(pipe_ring_init(&r));
    CHECK_EQ(heap_pool_of(r.buf), HEAP_POOL_PSRAM);
    CHECK(!put_pattern(&r, 2 * PIPE_RING));
    CHECK(r.over);
    CHECK(!pipe_ring_put(&r, "x", 1));
    CHECK_EQ(r.cap, PIPE_RING);
    CHECK_EQ(heap_pool_of(r.buf), HEAP_POOL_PSRAM);
    CHECK_EQ(heap_tag_used_in(HEAP_EDIT, HEAP_POOL_SRAM), 0);
    pipe_ring_free(&r);
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
    drain();
}

#define OVER_THE_POOL fresh_pool();
#define POOL_CASES                                                                          \
    RUN(a_ring_lands_and_grows_in_the_pool);                                                \
    RUN(a_full_pool_sends_the_ring_to_sram);                                                \
    RUN(a_ring_the_pool_cant_grow_is_over);
#else
#define OVER_THE_POOL
#define POOL_CASES
#endif

TEST_MAIN(
    OVER_THE_POOL
    RUN(grep_passes_matching_lines);
    RUN(grep_text_is_one_word_and_may_start_with_a_dash);
    RUN(grep_q_is_quiet_and_stops_early);
    RUN(grep_cuts_long_lines_into_pieces);
    RUN(head_passes_the_first_lines_then_shuts);
    RUN(tee_writes_the_file_and_passes_the_bytes_on);
    RUN(tee_a_appends);
    RUN(tee_parses_its_arguments);
    RUN(tee_cancelled_leaves_a_partial_file_and_closes_it);
    RUN(tee_write_error_says_so_once_and_shuts);
    RUN(tail_keeps_the_last_lines);
    RUN(tail_evicts_whole_lines_at_the_ring_cap);
    RUN(wc_counts_as_unix_wc);
    RUN(wc_shows_the_counts_asked_for);
    RUN(head_and_tail_take_options);
    RUN(stages_chain);
    RUN(close_drops_what_is_held);
    RUN(stages_that_do_not_parse_say_why);
    RUN(tee_takes_a_quoted_path_with_spaces);
    RUN(redirect_is_a_quiet_tee);
    RUN(the_line_after_the_command_follows_the_grammar);
    RUN(a_stage_that_is_a_script_is_looked_up_after_a_pipe);
    RUN(a_ring_leaves_the_heap_reserve);
    POOL_CASES
)
