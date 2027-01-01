// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/core/parts.c, the list of what programs share: every state that up to four programs can bring it into, by any order of
// starts, ends, kills in the middle and files replaced in between (tests/parts_model.h). And src/shell/progmem_text.c.

#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>

#include "test.h"

#define CHECK_STR(actual, expected) do { \
        const char *is_ = (actual); \
        CHECK(!strcmp(is_, expected)); \
        if (strcmp(is_, expected)) \
            printf("it says:\n%s\n", is_); \
    } while (0)

static const char *broken;
#define MODEL_MUST(holds) do { if (!(holds) && !broken) broken = #holds; } while (0)
#define PARTS_MAX 4u                    // as many programs: every order of more would take hours
#include "parts_model.h"

static jmp_buf out;
_Noreturn void parts_broken(void) { longjmp(out, 1); }

#include "shell/progmem_text.h"

// --- every order -------------------------------------------------------------------------------------------

typedef struct {
    part_t parts[PARTS_MAX];
    part_ref_t refs[USERS];
    user_t users[USERS];
    uint8_t in[USERS];                  // each piece of memory: the content being loaded or loaded, or NOTHING: free
    uint32_t serial;
} model_t;

static void model_save(model_t *m) {
    memcpy(m->parts, parts, sizeof parts);
    memcpy(m->refs, refs, sizeof refs);
    memcpy(m->users, users, sizeof users);
    memcpy(m->in, in, sizeof in);
    m->serial = last_serial;
}

static void model_back(const model_t *m) {
    memcpy(parts, m->parts, sizeof parts);
    memcpy(refs, m->refs, sizeof refs);
    memcpy(users, m->users, sizeof users);
    memcpy(in, m->in, sizeof in);
    last_serial = m->serial;
}

// The state in 60 bits, with what can't matter left out: which serial a part has, only who waits for it.
static uint64_t state_key(void) {
    uint64_t k = 0;
    for (unsigned i = 0; i < PARTS_MAX; i++) {
        const part_t *p = &parts[i];
        k = k << 6 | (p->mem ? 32u | (unsigned)p->ready << 4 | (unsigned)((uint8_t (*)[8])p->mem - pool) << 2 | (unsigned)(p->users - refs) : 0);
    }
    for (unsigned u = 0; u < USERS; u++) {
        const part_ref_t *r = &refs[u];
        unsigned x = 0, file = users[u].file;
        if (users[u].state >= LOADS) {
            x = r->next ? (unsigned)(r->next - refs) + 1 : 0;
        } else {
            if (r->waits)
                for (x = 1; x <= PARTS_MAX && !(parts[x - 1].mem && parts[x - 1].serial == r->waits); x++) {}
            file &= 2;                  // only its length counts yet
        }
        k = k << 9 | (uint64_t)((unsigned)users[u].state << 6 | file << 4 | (unsigned)r->own << 3 | x);
    }
    return k + 1;                       // 0 is an empty place in the table
}

static uint64_t *seen;
static size_t seen_n, seen_cap;

static bool is_new(uint64_t key) {
    if (seen_n * 2 >= seen_cap) {
        size_t old = seen_cap;
        uint64_t *was = seen;
        seen_cap = old ? old * 2 : 1u << 16;
        seen = calloc(seen_cap, sizeof *seen);
        seen_n = 0;
        for (size_t i = 0; i < old; i++)
            if (was[i])
                is_new(was[i]);
        free(was);
    }
    size_t i = (size_t)(key * 0x9e3779b97f4a7c15u >> 20) & (seen_cap - 1);
    for (; seen[i]; i = (i + 1) & (seen_cap - 1))
        if (seen[i] == key)
            return false;
    seen[i] = key;
    seen_n++;
    return true;
}

TEST(every_order) {
    size_t cap = 1024, n = 1, steps = 0, states = 0, shared = 0;
    model_t *todo = malloc(cap * sizeof *todo), now;
    model_reset();
    model_save(&todo[0]);
    is_new(state_key());
    while (n && !broken) {
        now = todo[--n];
        states++;
        for (unsigned u = 0; u < USERS; u++)
            for (unsigned c = 0; c < CHOICES; c++) {
                model_back(&now);
                if (!model_step(u, c))
                    continue;
                steps++;
                model_holds();
                shared += parts[0].mem && parts_users(&parts[0]) == USERS;
                if (broken || !is_new(state_key()))
                    continue;
                if (n == cap)
                    todo = realloc(todo, (cap *= 2) * sizeof *todo);
                model_save(&todo[n++]);
            }
    }
    printf("parts: %zu states, %zu steps, %zu with all in one part\n", states, steps, shared);
    CHECK_STR(broken ? broken : "", "");
    CHECK(shared > 0);
    CHECK(states > 10000);
    free(todo);
    free(seen);
}

// --- by hand ---------------------------------------------------------------------------------------------------

TEST(a_reference_to_nothing) {
    model_reset();
    part_ref_t r = { 0 };
    CHECK(parts_drop(&r) == NULL);
    CHECK(parts_loaded(&r, hash_of(0)) == NULL);
    CHECK(!parts_new(&r, 1, 10, NULL, 10, 0, 10, &a_file));
    CHECK(!parts_new(&r, 1, 10, &pool[0], 10, 0, 10, NULL));
    CHECK(!parts_new(&r, 1, 10, &pool[0], 10, 0, 10, &(part_file_t){ .path = NULL }));
    CHECK_EQ(parts_next(&r, 1000), PARTS_LOAD);
    CHECK(!r.own);                      // nothing to wait for: the next ask may still find one
    CHECK(parts_at(0) == NULL);
}

// More references than lines: refused, and the program can still run with a copy of its own.
TEST(one_too_many_is_refused) {
    model_reset();
    part_ref_t r[PARTS_MAX + 1] = { 0 };
    for (unsigned i = 0; i < PARTS_MAX; i++)
        CHECK(parts_new(&r[i], i, i, &pool[i], 8, 0, 8, &a_file));
    CHECK(!parts_new(&r[PARTS_MAX], 9, 9, &in, 8, 0, 8, &a_file));
    CHECK(r[PARTS_MAX].part == NULL);
    CHECK(parts_drop(&r[1]) == &pool[1]);
    CHECK(parts_new(&r[PARTS_MAX], 9, 9, &in, 8, 0, 8, &a_file));
}

// Mistakes of the caller, and a file whose hash is all zeros, as that of a part being loaded.
TEST(what_a_part_is_holds) {
    static const uint8_t zeros[PARTS_HASH];
    model_reset();
    part_ref_t a = { 0 }, b = { 0 };
    CHECK(parts_new(&a, 1, 1000, &pool[0], 8, 0, 8, &a_file));
    CHECK(!parts_join(&b, 2, 1000, 8, zeros));
    CHECK(parts_loaded(&a, hash_of(0)) == NULL);
    CHECK(parts_loaded(&a, hash_of(1)) == NULL);
    CHECK_MEM(a.part->hash, hash_of(0), PARTS_HASH);
    CHECK(!parts_join(&a, 1, 1000, 8, hash_of(0)));     // it has it already
    CHECK_EQ(parts_users(a.part), 1);
}

// After four thousand million parts the numbers begin again, and 0 still means "waits for none".
TEST(the_numbers_begin_again) {
    model_reset();
    last_serial = UINT32_MAX;
    part_ref_t a = { 0 }, b = { 0 };
    CHECK(parts_new(&a, 1, 1000, &pool[0], 8, 0, 8, &a_file));
    CHECK_EQ(parts_next(&b, 1000), PARTS_WAIT);
    CHECK(b.waits != 0);
}

// A record that was used again while it had a part: that is seen, and nothing is freed.
static bool is_noticed(unsigned how, part_ref_t *a, part_ref_t *c, part_t *p) {
    if (setjmp(out))
        return true;
    switch (how) {
    case 1:  parts_drop(a); break;
    case 3:  parts_drop(&(part_ref_t){ .part = p }); break;
    case 4:  parts_drop(c); break;
    default: parts_users(p); break;
    }
    return false;
}

TEST(a_reference_that_is_not_its_own) {
    for (unsigned how = 0; how < 5; how++) {
        model_reset();
        part_ref_t a = { 0 }, b = { 0 }, c = { 0 };
        CHECK(parts_new(&a, 1, 1000, &pool[0], 8, 0, 8, &a_file));
        CHECK(parts_loaded(&a, hash_of(0)) == NULL);
        CHECK(parts_join(&b, 2, 1000, 8, hash_of(0)));
        CHECK(parts_join(&c, 3, 1000, 8, hash_of(0)));
        part_t *p = a.part;
        if (how < 2)
            b = (part_ref_t){ 0 };      // cleared, and it stands before a in the list
        else if (how < 4)
            a.next = &c;                // a circle
        else
            p->users = &b;              // c is in no list any more
        CHECK(is_noticed(how, &a, &c, p));
        CHECK(p->mem == &pool[0]);
    }
}

// One that is ready is worth more than one being loaded: nobody waits for that one then.
TEST(one_that_is_ready_is_found_first) {
    for (unsigned first = 0; first < 2; first++) {
        model_reset();
        part_ref_t a = { 0 }, b = { 0 }, c = { 0 };
        CHECK(parts_new(first ? &a : &b, 1, 1000, &pool[0], 8, 0, 8, &a_file));
        CHECK(parts_new(first ? &b : &a, 2, 1000, &pool[1], 8, 0, 8, &a_file));
        CHECK(parts_loaded(&a, hash_of(0)) == NULL);
        CHECK_EQ(parts_next(&c, 1000), PARTS_COMPARE);
    }
}

// It stays with the one it waits for, as that is likely the same program, and takes another only once that one is gone.
TEST(who_waits_stays_with_that_one) {
    model_reset();
    part_ref_t a = { 0 }, b = { 0 }, c = { 0 };
    CHECK(parts_new(&a, 1, 1000, &pool[0], 8, 0, 8, &a_file));
    CHECK_EQ(parts_next(&c, 1000), PARTS_WAIT);
    CHECK(parts_new(&b, 2, 1000, &pool[1], 8, 0, 8, &a_file));
    CHECK(parts_loaded(&b, hash_of(1)) == NULL);
    CHECK_EQ(parts_next(&c, 1000), PARTS_WAIT);
    CHECK(parts_drop(&a) == &pool[0]);
    CHECK_EQ(parts_next(&c, 1000), PARTS_COMPARE);
}

// --- what progmem says --------------------------------------------------------------------------------------------

static char said[4096];
static bool as_root;
static progmem_file_t file_now;

static void say(void *arg, const char *line) {
    (void)arg;
    CHECK(strlen(line) < PROGMEM_LINE);
    strcat(strcat(said, line), "\n");
}

static bool who(void *arg, uint32_t id, progmem_who_t *w) {
    (void)arg;
    static const progmem_who_t all[] = { { "alice", "/var/bin/mail", true }, { "alice", "/var/bin/irc", true },
                                       { "bob", "/var/bin/mail", false }, { "carol", "/home/carol/a\nb", false } };
    if (id < 104 || id > 107)
        return false;
    *w = all[id - 104];
    w->mine |= as_root;
    return true;
}

static progmem_file_t file_is(void *arg, const part_file_t *f) {
    (void)arg;
    return strcmp(f->path, "/var/bin/mail") ? PROGMEM_SAME : file_now;
}

static const part_t *flash_has;
static bool in_flash(const part_t *p) { return p == flash_has; }
static const char *progmem(void) {
    static const progmem_ask_t ask = { .who = who, .file = file_is, .line = say, .in_flash = in_flash };
    said[0] = '\0';
    progmem_text(&ask);
    return said;
}

// Its memory is exchanged while it is loaded: who waits for it goes on waiting for the same one.
TEST(a_part_that_moves) {
    model_reset();
    static uint8_t a[8], b[8];
    static const part_file_t f = { .path = "/var/bin/x" }, g = { .path = "/var/bin/y" };
    part_ref_t one = { 0 }, two = { 0 };
    CHECK(!parts_move(&one, b, 9, 5, &g));
    CHECK(parts_new(&one, 1, 1000, a, 8, 4, 3, &f));
    CHECK_EQ(parts_next(&two, 1000), PARTS_WAIT);
    CHECK(!parts_move(&one, NULL, 9, 5, &g) && !parts_move(&one, b, 9, 5, NULL) && one.part->mem == a);
    CHECK(parts_move(&one, b, 9, 5, &g) == a);
    const part_t *p = one.part;
    CHECK(p->mem == b && p->bytes == 9 && p->at == 5 && p->code == 3 && p->file == &g && p->file_len == 1000 && !p->ready);
    CHECK_EQ(parts_next(&two, 1000), PARTS_WAIT);
    CHECK(!parts_loaded(&one, hash_of(0)) && !parts_move(&one, a, 8, 4, &f) && p->mem == b);
    CHECK_EQ(parts_next(&two, 1000), PARTS_COMPARE);
    CHECK(parts_join(&two, 2, 1000, 3, hash_of(0)) && !parts_drop(&one) && parts_drop(&two) == b);
}

// It is retired: who has it keeps it, who was comparing with it gets it, and all others don't see it.
TEST(a_retired_part) {
    model_reset();
    static uint8_t a[8], b[8];
    static const part_file_t f = { .path = "/var/bin/x" };
    part_ref_t one = { 0 }, two = { 0 }, three = { 0 };
    CHECK(parts_new(&one, 1, 1000, a, 8, 4, 3, &f));
    parts_retire(one.part);
    CHECK(!one.part->retired);          // not while it is loaded
    CHECK(!parts_loaded(&one, hash_of(0)));
    CHECK_EQ(parts_next(&two, 1000), PARTS_COMPARE);
    parts_retire(one.part);
    CHECK_EQ(parts_next(&three, 1000), PARTS_LOAD);
    CHECK(!parts_join_file(&three, 3, one.part));
    CHECK(parts_join(&two, 2, 1000, 3, hash_of(0)) && two.part == one.part);
    CHECK(parts_new(&three, 3, 1000, b, 8, 4, 3, &f) && !parts_loaded(&three, hash_of(0)) && three.part != one.part);
    CHECK(!parts_drop(&one) && parts_drop(&two) == a && parts_drop(&three) == b);
}

// Code that the writer of copies holds, alone or not, and code that runs from a copy.
TEST(what_progmem_says_of_copies) {
    static const part_file_t mail = { .path = "/var/bin/mail" };
    static const uint8_t h[PARTS_HASH] = { 0xb8, 0x1e, 0x44, 0xd7 };
    static uint8_t mem;
    part_ref_t m = { 0 }, w = { 0 };
    model_reset();
    file_now = PROGMEM_SAME;
    CHECK(parts_new(&m, 104, 8, &mem, 4096, 0, 4096, &mail) && !parts_loaded(&m, h) && parts_join_file(&w, PROGMEM_WRITER, m.part));
    const char *is = progmem();
    CHECK(strstr(is, "  4 KB  b81e44d7     1  /var/bin/mail\n") && strstr(is, "\n                        being copied to flash\n") && !strchr(is, '?'));
    CHECK(!parts_drop(&m));
    CHECK(strstr(progmem(), "  4 KB  b81e44d7     0  /var/bin/mail\n                        being copied to flash\n1 shared"));
    flash_has = w.part;
    CHECK(strstr(progmem(), "  /var/bin/mail (in flash)\n"));
    flash_has = NULL;
    CHECK(parts_drop(&w) == &mem);
}

TEST(what_progmem_says) {
    static const part_file_t libc = { .path = "/var/lib/libc.so.1" }, mail = { .path = "/var/bin/mail" }, tool = { .path = "/root/tools/x\ny" };
    static const uint8_t h1[PARTS_HASH] = { 0x3f, 0x9a, 0x0c, 0x21 }, h2[PARTS_HASH] = { 0xb8, 0x1e, 0x44, 0xd7 };
    part_ref_t l[4] = { 0 }, m[2] = { 0 }, t = { 0 };
    model_reset();
    CHECK_STR(progmem(), "nothing is shared\n");
    CHECK(parts_new(&l[3], 107, 9, &pool[0], 106 * 1024, 0, 106 * 1024, &libc));
    CHECK(parts_loaded(&l[3], h1) == NULL);
    for (unsigned i = 3; i--;)
        CHECK(parts_join(&l[i], 104 + i, 9, 106 * 1024, h1));
    CHECK(parts_new(&m[1], 106, 8, &pool[1], 255 * 1024 + 1, 0, 255 * 1024 + 1, &mail));
    CHECK(parts_loaded(&m[1], h2) == NULL);
    CHECK(parts_join(&m[0], 104, 8, 255 * 1024 + 1, h2));
    CHECK_STR(progmem(),
              "  SIZE  HASH      USED  FILE\n"
              "106 KB  3f9a0c21     4  /var/lib/libc.so.1\n"
              "                        104 alice /var/bin/mail\n"
              "                        105 alice /var/bin/irc\n"
              "                        106 bob   /var/bin/mail\n"
              "                        107 carol a b\n"
              "256 KB  b81e44d7     2  /var/bin/mail\n"
              "                        104 alice\n"
              "                        106 bob\n"
              "2 shared, 362 KB\n");
    as_root = true;
    CHECK(strstr(progmem(), "107 carol /home/carol/a b\n") != NULL);
    as_root = false;

    // Replaced and gone; a user that is over in `ps` already; a part being loaded, by a stranger; megabytes.
    file_now = PROGMEM_REPLACED;
    CHECK(strstr(progmem(), "/var/bin/mail (old: the file was replaced)\n") != NULL);
    CHECK(strstr(said, "/var/lib/libc.so.1\n") != NULL);
    file_now = PROGMEM_GONE;
    CHECK(strstr(progmem(), "/var/bin/mail (old: the file is gone)\n") != NULL);
    file_now = PROGMEM_UNKNOWN;
    CHECK(strstr(progmem(), "/var/bin/mail\n") != NULL);
    CHECK(parts_drop(&l[0]) == NULL && parts_drop(&m[0]) == NULL);
    CHECK(parts_new(&t, 99, 7, &pool[2], 1500 * 1024, 0, 1500 * 1024, &tool));
    CHECK(strstr(progmem(), "1.4 MB  -            1  x y (being loaded)\n                        99 ?\n3 shared, 1.8 MB\n") != NULL);
    CHECK(strstr(said, "root") == NULL);
    static const char *const places[][2] = { { "/var/lib/x", "/var/lib/x" }, { "/var/apps/a/x", "/var/apps/a/x" },
                                             { "/var/binx/y", "y" }, { "/home/a/var/bin/z", "z" }, { "/x", "x" } };
    for (unsigned i = 0; i < sizeof places / sizeof *places; i++) {
        part_file_t f = { .path = places[i][0] };
        char is[64];
        t.part->file = &f;
        snprintf(is, sizeof is, "     1  %s (being loaded)\n", places[i][1]);
        CHECK(strstr(progmem(), is) != NULL);
    }
    CHECK(strstr(said, "     1  /var/bin/mail\n                        106 bob\n") != NULL);
}

TEST_MAIN(
    RUN(every_order);
    RUN(a_reference_to_nothing);
    RUN(one_too_many_is_refused);
    RUN(what_a_part_is_holds);
    RUN(the_numbers_begin_again);
    RUN(a_reference_that_is_not_its_own);
    RUN(one_that_is_ready_is_found_first);
    RUN(who_waits_stays_with_that_one);
    RUN(a_part_that_moves);
    RUN(a_retired_part);
    RUN(what_progmem_says_of_copies);
    RUN(what_progmem_says);
)
