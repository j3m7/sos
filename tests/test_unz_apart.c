// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/files/unz_apart.c: the decoder as a service, behind unz.h as gunzip uses it. Core 1 is a coroutine here, which has its
// turns at random moments: at the two calls that a service has. Good and damaged files give what gz.c gives; then services
// that do wrong, each in the place of the real one: the command gets an answer, always, and the memory comes back.

#include <stdlib.h>
#include <ucontext.h>

#include "core/core1_box_chip.h"
#include "core/core1_places.h"
#include "core/core1_user.h"
#include "core/heaptag.h"
#include "core/runid.h"
#include "files/unz.h"
#include "files/unz_apart.h"
#include "files/unz_pair.h"
#include "files/unz_wrong.h"
#include "shell/shell.h"
#include "test.h"

static uint32_t x = 88172645u;
static uint32_t rnd(uint32_t n) {
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    return x % n;
}

// --- core 1 -------------------------------------------------------------------------------------------

#define STACK (256 * 1024)
typedef struct {
    core1_place_t place;
    core1_mem_t mem;
    core1_place_job_t job;
    ucontext_t at;
    uint8_t *stack;
    uint64_t used;
    bool on, waits_room;
    uint32_t room;
    void *priv;
} fake_t;
static fake_t fakes[CORE1_BROUGHT];
static fake_t *runs;                    // whose turn it is
static ucontext_t core0;
static unsigned live, news, faults_said, bad_said;
static bool no_psram, no_memory, chip_bad, refuses_start;
static const char *refusal;
static void (*instead)(void *);         // a service in the real one's place

static fake_t *fake_of(const core1_place_t *p) { return (fake_t *)(uintptr_t)p; }

static void begins(void) {
    fake_t *f = runs;
    core1_user_t *u = f->place.arg;
    (instead ? instead : u->entry)(u->arg);
    if (u->end == CORE1_USER_FINE)
        u->end = CORE1_USER_LEFT;       // as the runner does
    f->place.state = CORE1_DONE;
    swapcontext(&f->at, &core0);
}
static void back(void) { swapcontext(&runs->at, &core0); }
static core1_user_t *user_of(fake_t *f) { return f->place.arg; }

void core1_user_wake(void) {
    user_of(runs)->stats.wakes++;
    runs->used += 1500;
    if (rnd(2))
        back();
}
// As the runner's serve(): a service that makes any other call is over.
static void no_such_call(void) {
    if (!user_of(runs)->serves)
        abort();
    user_of(runs)->end = CORE1_USER_BAD_CALL;
    runs->place.state = CORE1_DONE;
    back();
}
void core1_user_sleep(uint64_t until) { (void)until; no_such_call(); }
uint64_t core1_user_now(void) { no_such_call(); return 0; }
void core1_user_room(uint32_t taken) {
    fake_t *f = runs;
    core1_user_t *u = user_of(f);
    u->room_after = taken;
    f->place.waiting = CORE1_WAIT_OUTPUT;
    while (*u->taken(u->mem) == taken)
        back();
    f->place.waiting = CORE1_WAIT_NONE;
    f->used += 500;                     // one that is back at once computes, and its turn ends some time
    if (!rnd(4))
        back();
}
static void core1_turns_(unsigned n) {
    while (n--)
        for (unsigned i = 0; i < CORE1_BROUGHT; i++) {
            fake_t *f = &fakes[i];
            if (!f->on || f->place.state == CORE1_DONE)
                continue;
            if (f->place.mark) {
                f->place.state = CORE1_DONE;
                user_of(f)->end = CORE1_USER_CUT;
                continue;
            }
            runs = f;
            swapcontext(&core0, &f->at);
        }
}

// --- core 0's side of it --------------------------------------------------------------------------------

bool box_chip_ok(shell_t *sh) { (void)sh; return !chip_bad; }
const char *core1_place_bring_refusal(void) { return refusal ? refusal : live < CORE1_BROUGHT ? NULL : "no turn"; }
size_t core1_place_bring_sram(const core1_mem_want_t *want) { return want->priv + want->told + want->stack + want->block; }
static uint8_t *piece(size_t n, size_t *len) {
    *len = (n + 31) & ~(size_t)31;
    uint8_t *p = aligned_alloc(32, *len);
    memset(p, 0, *len);
    return p;
}
core1_place_t *core1_place_bring(const core1_mem_want_t *want) {
    if (no_memory || (no_psram && want->pool == HEAP_POOL_PSRAM) || live == CORE1_BROUGHT)
        return NULL;
    fake_t *f = fakes;
    while (f->mem.block)
        f++;
    *f = (fake_t){0};
    f->priv = f->mem.priv = piece(want->priv, &f->mem.priv_len);
    f->mem.told = piece(want->told, &f->mem.told_len);
    f->mem.stack = piece(want->stack, &f->mem.stack_len);
    f->mem.block = piece(want->block, &f->mem.block_len);
    f->mem.arena = piece(want->arena, &f->mem.arena_len);
    live++;
    return &f->place;
}
void *core1_place_priv(const core1_place_t *p) { return fake_of(p)->priv; }
const core1_mem_t *core1_place_memory(const core1_place_t *p) { return &fake_of(p)->mem; }
bool core1_place_running(const core1_place_t *p) { return p->state == CORE1_RUNNING; }
bool core1_user_table(core1_regions_t *t, const core1_mem_t *mem, int vars) {
    (void)t;
    CHECK(mem->told && mem->stack && mem->priv && vars == CORE1_VARS_NONE);
    return true;
}
const char *core1_place_start(core1_place_t *p, const core1_place_job_t *job) {
    fake_t *f = fake_of(p);
    if (refuses_start)
        return "it is stopping";
    CHECK(job->kind->leaves && !job->kind->program && !job->kind->stays && p->arg);
    CHECK_EQ(p->frames.end - p->frames.start, f->mem.stack_len);
    f->job = *job;
    f->stack = malloc(STACK);
    getcontext(&f->at);
    f->at.uc_stack.ss_sp = f->stack;
    f->at.uc_stack.ss_size = STACK;
    makecontext(&f->at, begins, 0);
    p->state = CORE1_RUNNING;
    f->on = true;
    return NULL;
}
void core1_place_give(core1_place_t *p) {
    fake_t *f = fake_of(p);
    CHECK(!core1_place_running(p));
    free(f->mem.priv), free(f->mem.told), free(f->mem.stack), free(f->mem.block), free(f->mem.arena), free(f->stack);
    *f = (fake_t){0};
    live--;
}
void core1_place_stop(core1_place_t *p) { p->stop = p->mark = true; }
void core1_place_news(core1_place_t *p) { (void)p; news++; }
void core1_place_end(core1_place_t *p) {
    p->mark = true;
    core1_turns_(1);
    core1_place_give(p);
}
uint64_t core1_place_used(const core1_place_t *p) { return fake_of(p)->used; }
void core1_place_fault_text(const core1_place_t *p, const fault_info_t *f, char *why, size_t cap) { (void)p, (void)f, (void)why, (void)cap; faults_said++; }
void core1_place_bad_text(const core1_place_t *p, const char *what, char *why, size_t cap) { (void)p, (void)what, (void)why, (void)cap; bad_said++; }
const char *core1_user_end_text(core1_user_end_t e) { (void)e; return "bad"; }
void core1_user_entry(core1_place_t *p) { (void)p; }
uint32_t runid_next(void) { return 77; }
const void *shell_job_owner(shell_t *sh) { return sh; }

// --- a command ------------------------------------------------------------------------------------------

typedef struct {
    uint8_t *data;
    size_t len;
} blob_t;
static blob_t load(const char *name) {
    char path[512];
    snprintf(path, sizeof path, "%s/%s", ARCHIVES_DIR, name);
    FILE *f = fopen(path, "rb");
    CHECK(f);
    blob_t b = {malloc(2u << 20), 0};
    b.len = fread(b.data, 1, 2u << 20, f);
    fclose(f);
    return b;
}
static void add(blob_t *b, const uint8_t *p, size_t n) {
    b->data = realloc(b->data, b->len + n + 1);
    memcpy(b->data + b->len, p, n);
    b->len += n;
}

static shell_t sh;
static unsigned most_waits;
// As gunzip: a piece of 4 KB, and again until it is taken and nothing is pending.
static const char *whole(unz_t *u, const blob_t *in, blob_t *out) {
    size_t pos = 0;
    unsigned waits = 0, calls = 0;
    while (pos < in->len || unz_pending(u)) {
        size_t n = in->len - pos < 4096 ? in->len - pos : 4096;
        const uint8_t *at = in->data + pos;
        size_t left = n, made;
        uint8_t buf[4096];
        unz_result_t r = unz_feed(u, &at, &left, buf, 1 + rnd(sizeof buf), &made);
        add(out, buf, made);
        pos += n - left;
        if (r == UNZ_FAILED)
            return u->error;
        if (r == UNZ_WAIT) {
            CHECK(!made && left == n);
            if (++waits > 5000)
                return "for ever";
            core1_turns_(1);
        } else {
            waits = 0;
            core1_turns_(rnd(3));
        }
        if (++calls > 100000)
            return "for ever, without a wait";
        if (waits > most_waits)
            most_waits = waits;
    }
    return unz_finish(u) ? NULL : u->error;
}

static const char *const files[] = {"text.txt.gz", "multi.gz", "zeros.gz", "random.bin.gz", "emptydata.gz", "junk.gz", "badcrc.gz",
                                    "baddata.gz", "truncated.gz", "empty.gz", "notgz.gz", "zeros1m.gz"};
#define FILES (sizeof files / sizeof *files)

static void check_file(unz_t *u, const char *name) {
    blob_t in = load(name), a = {0}, b = {0};
    unz_t here;
    CHECK(unz_init(&here) && !here.apart);
    const char *want = whole(&here, &in, &a), *got = whole(u, &in, &b);
    if ((!want != !got) || (want && strcmp(want, got)) || a.len != b.len || (a.len && memcmp(a.data, b.data, a.len))) {
        fprintf(stderr, "%s: \"%s\" \"%s\", %zu %zu\n", name, want ? want : "", got ? got : "", a.len, b.len);
        CHECK(!"the same");
    }
    CHECK(want || (here.in_total == u->in_total && here.used == u->used && here.out_total == u->out_total));
    CHECK_EQ(here.trailing_zeros, u->trailing_zeros);
    unz_end(&here);
    free(in.data), free(a.data), free(b.data);
}

TEST(each_file_as_on_core_0) {
    for (unsigned n = 0; n < 60; n++) {
        unz_t u;
        CHECK(unz_init_apart(&u, &sh, "gunzip") && u.apart && live == 1);
        check_file(&u, files[n % FILES]);
        unz_end(&u);
        unz_end(&u);                    // harmless
        CHECK_EQ(live, 0);
    }
}

TEST(one_for_each_file) {
    unz_t u;
    CHECK(unz_init_apart(&u, &sh, "gunzip"));
    check_file(&u, files[0]);
    CHECK(!unz_reset(&u) && u.apart && live == 1);      // what it is by now the next file must not meet
    unz_end(&u);
    CHECK_EQ(live, 0);
}

TEST(stopped_from_outside) {
    blob_t in = load("text.txt.gz");
    for (unsigned reset = 0; reset < 2; reset++) {
        unz_t u;
        blob_t out = {0};
        CHECK(unz_init_apart(&u, &sh, "gunzip"));
        core1_turns_(1);
        if (reset) {                    // as core1_places.c does it
            fakes[0].job.kind->cut(fakes[0].job.of, "core 1 was reset");
            fakes[0].place.state = CORE1_DONE;
        } else {
            fakes[0].place.stop = fakes[0].place.mark = true;
        }
        const char *why = whole(&u, &in, &out);
        CHECK(why && !strcmp(why, reset ? UNZ_CUT : UNZ_KILLED));
        unz_end(&u);
        CHECK_EQ(live, 0);
        free(out.data);
    }
    free(in.data);
}

TEST(ended_at_any_moment) {
    blob_t in = load("text.txt.gz");
    for (unsigned n = 0; n < 400; n++) {
        unz_t u;
        CHECK(unz_init_apart(&u, &sh, "gunzip"));
        const uint8_t *at = in.data;
        size_t left = in.len, made;
        uint8_t buf[700];
        for (unsigned k = rnd(12); k; k--) {
            unz_feed(&u, &at, &left, buf, sizeof buf, &made);
            core1_turns_(rnd(3));
        }
        unz_end(&u);
        CHECK_EQ(live, 0);
    }
    CHECK_EQ(faults_said + bad_said, 0);
    free(in.data);
}

TEST(what_it_needs_isnt_there) {
    unz_t u;
    no_psram = true;                    // the window is in SRAM then
    CHECK(unz_init_apart(&u, &sh, "gunzip"));
    unz_end(&u);
    no_psram = false;
    no_memory = true;
    CHECK(!unz_init_apart(&u, &sh, "gunzip") && !strcmp(u.error, "out of memory"));
    unz_end(&u);
    no_memory = false;
    chip_bad = true;
    CHECK(!unz_init_apart(&u, &sh, "gunzip") && u.error);
    chip_bad = false;
    refusal = "core 1 is running sha256sum";
    CHECK(!unz_init_apart(&u, &sh, "gunzip") && !strcmp(u.error, refusal));
    refusal = NULL;
    refuses_start = true;
    CHECK(!unz_init_apart(&u, &sh, "gunzip") && !strcmp(u.error, "it is stopping"));
    CHECK(!unz_reset(&u) && !unz_pending(&u));
    unz_end(&u);
    refuses_start = false;
    unz_t four[CORE1_BROUGHT];
    for (unsigned i = 0; i < CORE1_BROUGHT; i++)
        CHECK(unz_init_apart(&four[i], &sh, "zcat"));
    CHECK(!unz_init_apart(&u, &sh, "zcat"));
    for (unsigned i = 0; i < CORE1_BROUGHT; i++)
        check_file(&four[CORE1_BROUGHT - 1 - i], files[i]);
    for (unsigned i = 0; i < CORE1_BROUGHT; i++)
        unz_end(&four[i]);
    CHECK_EQ(live, 0);
}

// --- services that do wrong -----------------------------------------------------------------------------

static const unz_told_t *told_(void) { return (const unz_told_t *)(const void *)runs->mem.told; }
static void faults_(void *b) { (void)b; user_of(runs)->end = CORE1_USER_FAULTED; }
static void calls_wrong(void *b) { (void)b; user_of(runs)->end = CORE1_USER_BAD_CALL; }
static void leaves_(void *b) { (void)b; }
static void only_waits(void *b) {
    (void)b;
    for (;;)
        core1_user_room(told_()->word);
}
static void waits_for_another(void *b) {        // no such word: it has it at once, and computes on
    (void)b;
    for (;;) {
        core1_user_room(told_()->word + 9);
        runs->used += 1000;
        back();
    }
}
static void computes(void *b) {
    (void)b;
    for (;;) {
        runs->used += 9000;
        back();
    }
}
static void computes_and_wakes(void *b) {      // so that the time for a piece is never over
    (void)b;
    for (;;) {
        for (unsigned i = 0; i < UNZ_PIECE_US / 2 / 9000; i++) {
            runs->used += 9000;
            back();
        }
        user_of(runs)->stats.wakes++;
    }
}
static void wakes_for_nothing(void *b) {
    (void)b;
    for (;;)
        core1_user_wake();
}
static void writes_all(void *b) {
    (void)b;
    for (;;) {
        for (size_t i = sizeof(void *) * 2; i < runs->mem.block_len; i++)
            runs->mem.block[i] = (uint8_t)rnd(256);
        core1_user_wake();
        back();
    }
}

TEST(services_that_do_wrong) {
    static const struct {
        const char *what;
        void (*fn)(void *);
        unsigned faults, bad;
    } rows[] = {
        {"a fault", faults_, 1, 0},       {"a call there isn't", calls_wrong, 0, 1}, {"it leaves", leaves_, 0, 1},
        {"it only waits", only_waits, 0, 0}, {"it waits for another word", waits_for_another, 0, 0},
        {"it computes for ever", computes, 0, 0}, {"it computes and wakes", computes_and_wakes, 0, 0}, {"it wakes for nothing", wakes_for_nothing, 0, 0},
        {"it writes anything", writes_all, 0, 0},
    };
    blob_t in = load("text.txt.gz");
    for (unsigned i = 0; i < sizeof rows / sizeof *rows; i++)
        for (unsigned n = 0; n < 20; n++) {
            unz_t u;
            blob_t out = {0};
            faults_said = bad_said = 0;
            instead = rows[i].fn;
            CHECK(unz_init_apart(&u, &sh, "gunzip"));
            const char *why = whole(&u, &in, &out);
            if (!why || strcmp(why, UNZ_STOPPED))
                fprintf(stderr, "%s: %s\n", rows[i].what, why ? why : "fine");
            CHECK(why && !strcmp(why, UNZ_STOPPED));
            CHECK(!unz_reset(&u) && !unz_pending(&u));
            core1_turns_(1);
            CHECK(!core1_place_running(&fakes[0].place));       // it is off core 1 before the command ends
            unz_end(&u);
            CHECK(faults_said == rows[i].faults && bad_said == rows[i].bad);
            CHECK_EQ(live, 0);
            instead = NULL;
            free(out.data);
        }
    free(in.data);
}

// Those that the board's test builds have too.
TEST(the_boards_wrong_ones) {
    blob_t in = load("text.txt.gz");
    for (const unz_wrong_t *w = unz_wrongs; w->name; w++)
        for (unsigned n = 0; w->yields && n < 40; n++) {
            unz_t u;
            blob_t out = {0}, tiny = {in.data, 100};
            CHECK(unz_wrong_set(w->name));
            CHECK(unz_init_apart(&u, &sh, "gunzip"));
            const char *why = whole(&u, n % 2 ? &in : &tiny, &out);
            if (!why || strcmp(why, UNZ_STOPPED))
                fprintf(stderr, "%s: %s, %zu bytes\n", w->name, why ? why : "fine", out.len);
            CHECK(why && !strcmp(why, UNZ_STOPPED));
            unz_end(&u);
            CHECK_EQ(live, 0);
            free(out.data);
        }
    CHECK(unz_wrong_set("right") && !unz_wrong && !unz_wrong_set("nonsense"));
    free(in.data);
}

TEST(a_slow_core_1_is_no_fault) {       // it has only little of its time
    unz_t u;
    CHECK(unz_init_apart(&u, &sh, "gunzip"));
    const uint8_t in[10] = {0x1f, 0x8b, 8}, *at = in;
    size_t left = sizeof in, made;
    uint8_t buf[100];
    CHECK(unz_feed(&u, &at, &left, buf, sizeof buf, &made) == UNZ_OK && !left);
    for (unsigned i = 0; i < 100000; i++)
        if (unz_feed(&u, &at, &left, buf, sizeof buf, &made) != UNZ_WAIT)
            CHECK(!"waits");
    fakes[0].used += UNZ_PIECE_US + 1;
    CHECK(unz_feed(&u, &at, &left, buf, sizeof buf, &made) == UNZ_FAILED && !strcmp(u.error, UNZ_STOPPED));
    unz_end(&u);
    CHECK_EQ(live, 0);
}

// Its command doesn't ask, as nobody takes the output: the limit holds all the same, and is no reason to end one that waits.
TEST(watched_while_nobody_asks) {
    blob_t in = load("text.txt.gz");
    for (unsigned wrong = 0; wrong < 3; wrong++) {
        unz_t u;
        blob_t out = {0};
        instead = wrong == 1 ? computes : wrong ? computes_and_wakes : NULL;
        CHECK(unz_init_apart(&u, &sh, "gunzip"));
        const uint8_t *at = in.data;
        size_t left = in.len, made;
        uint8_t buf[100];
        CHECK(unz_feed(&u, &at, &left, buf, sizeof buf, &made) == UNZ_OK);
        unsigned n = 0;
        while (++n < 1000 && core1_place_running(&fakes[0].place)) {
            fakes[0].job.kind->watch(fakes[0].job.of);
            core1_turns_(1);
        }
        CHECK(wrong ? n > UNZ_PIECE_US / 9000 && n < 300 : n == 1000);
        CHECK((unz_feed(&u, &at, &left, buf, sizeof buf, &made) == UNZ_FAILED) == !!wrong);
        CHECK(!wrong || !strcmp(u.error, UNZ_STOPPED));
        unz_end(&u);
        CHECK_EQ(live, 0);
        instead = NULL;
        free(out.data);
    }
    free(in.data);
}

TEST(the_row_for_ps) {
    unz_t u;
    core1_row_t r = {0};
    CHECK(unz_init_apart(&u, &sh, "gunzip"));
    fakes[0].job.kind->row(fakes[0].job.of, &r);
    CHECK(!r.name_at && r.name_len == strlen(r.what));          // everybody sees all of it: no file's name is in there
    CHECK(!strcmp(r.what, "unpacking (gunzip)") && r.shell == &sh && r.mem_bytes > 40000 && r.mem_bytes < 70000);
    unz_end(&u);
}

TEST_MAIN(
    RUN(each_file_as_on_core_0);
    RUN(one_for_each_file);
    RUN(stopped_from_outside);
    RUN(ended_at_any_moment);
    RUN(what_it_needs_isnt_there);
    RUN(services_that_do_wrong);
    RUN(the_boards_wrong_ones);
    RUN(a_slow_core_1_is_no_fault);
    RUN(watched_while_nobody_asks);
    RUN(the_row_for_ps);
)
