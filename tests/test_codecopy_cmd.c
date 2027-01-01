// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/shell/codecopy_cmd.c over the real src/core/codearea.c: the copies of programs' code that `lslib` lists, and `lslib empty`.

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/heaptag.h"
#include "native/codecopy.h"
#include "shell/codecopy_cmd.h"
#include "shell/lslib_text.h"
#include "shell/progline.h"
#include "test.h"

#define CHECK_STR(is, want) CHECK(!strcmp(is, want))

static char out[32768], err[512], drawn[64];
static int failed, held;
static bool no_memory, room = true;
static const shell_io_t io;
static shell_t me = { .io = &io };
_Noreturn void parts_broken(void) { abort(); }

static void put(char *buf, size_t cap, const char *fmt, va_list ap) {
    size_t n = strlen(buf);
    CHECK(vsnprintf(buf + n, cap - n, fmt, ap) < 255);
}
void shell_printf(shell_t *sh, const char *fmt, ...) { (void)sh; va_list ap; va_start(ap, fmt); put(out, sizeof out, fmt, ap); va_end(ap); }
void shell_eprintf(shell_t *sh, const char *fmt, ...) { (void)sh; va_list ap; va_start(ap, fmt); put(err, sizeof err, fmt, ap); va_end(ap); }
void shell_job_failed(shell_t *sh) { (void)sh; failed++; }
bool shell_job_room(shell_t *sh, int need) { (void)sh; CHECK(need >= LSLIB_LINE && need <= SHELL_ROOM_MAX); return room; }
void shell_job_ready(shell_t *sh) { (void)sh; }
void shell_job_wait_until(shell_t *sh, uint64_t at) { (void)sh; CHECK(at == 1000 + 100000); }
uint64_t shell_now_us(void) { return 1000; }
void progline_start(progline_t *p, shell_t *sh, bool want) { (void)sh; p->on = want; }
bool progline_due(progline_t *p, shell_t *sh) { (void)sh; return p->on; }
void progline_draw(progline_t *p, shell_t *sh, const char *head, const char *tail) { (void)p, (void)sh, (void)tail; snprintf(drawn, sizeof drawn, "%s", head); }
void progline_clear(progline_t *p, shell_t *sh) { (void)p, (void)sh; drawn[0] = '\0'; }
void *heap_zalloc(heap_tag_t tag, size_t n) { (void)tag; return no_memory ? NULL : (held++, calloc(1, n)); }
void heap_release(heap_tag_t tag, void *p) { (void)tag; held -= p != NULL; free(p); }

static shell_job_fn job;
static void *job_arg;
void shell_run_job(shell_t *sh, shell_job_fn step, void *arg) { (void)sh; CHECK(!job); job = step; job_arg = arg; }
static bool step(bool cancel) {
    if (job && !job(&me, job_arg, cancel))
        job = NULL;
    return job;
}

static uint8_t flash[CODEAREA_BYTES], buf[CODEAREA_SECTOR];
static uint32_t stuck = UINT32_MAX;     // this sector doesn't take an erase
static bool f_erase(void *c, uint32_t at) { (void)c; if (at != stuck) memset(flash + at, 0xff, CODEAREA_SECTOR); return true; }
static bool f_program(void *c, uint32_t at, const uint8_t *from, uint32_t n) {
    (void)c;
    while (n--)
        flash[at++] &= *from++;
    return true;
}
static void f_read(void *c, uint32_t at, uint8_t *to, uint32_t n) { (void)c; memcpy(to, flash + at, n); }
static const codearea_flash_t chip = { f_erase, f_program, f_read, NULL };

static codearea_t area;
static uint64_t now;
static const char *not_now;
codearea_t *codecopy_look(void) { return no_memory ? NULL : &area; }
codearea_t *codecopy_area(void) { return &area; }
const char *codecopy_empty(void) {
    if (!not_now)
        codearea_empty(&area);
    return not_now;
}
static void steps(unsigned most) {
    for (uint64_t due; most-- && codearea_step(&area, now, buf, &due);)
        now = due > now ? due : now;
}
static void source(void *c, uint32_t from, uint8_t *to, uint32_t n) { (void)c, (void)from; memset(to, 0x11, n); }
static codearea_copy_t *copy(uint8_t id, const char *name, uint32_t units) {
    codearea_new_t w = { .file_len = (uint64_t)units * CODEAREA_UNIT + 4096, .at = 4032, .code = units * CODEAREA_UNIT - 4032, .name = name, .source = source };
    memset(w.hash, id, sizeof w.hash);
    CHECK(codearea_write(&area, &w));
    steps(1000000);
    return codearea_find(&area, w.file_len, w.at, w.code, w.hash);
}
static void fresh(void) {
    memset(flash, 0xff, sizeof flash);
    codearea_scan(&area, &chip, now);
    stuck = UINT32_MAX;
    not_now = NULL;
    no_memory = false;
    me.login_uid = 0;
}
static void begin(void (*command)(shell_t *)) {
    out[0] = err[0] = drawn[0] = '\0';
    failed = 0;
    command(&me);
}
static const char *list(void) {
    begin(codecopy_cmd_list);
    while (step(false))
        ;
    CHECK(!held);
    return out;
}

TEST(the_list) {
    fresh();
    CHECK_STR(list(), "");
    codearea_copy_t *a = copy(0xb8, "mail", 32);
    copy(0x5d, "x\n\033[2Jy", 200);
    codearea_use(&area, a);
    const char *is = list();
    CHECK(!strncmp(is, "\n" LSLIB_COPIES "\n256 KB  b8b8b8b8   yes  mail\n1.5 MB  5d5d5d5d    no  x", 84));
    CHECK(!strchr(is, '\033') && strstr(is, "\n2 in flash, 1.8 MB of 6.0 MB\n") && !failed);
    codearea_damaged(&area, a);
    CHECK(strstr(list(), "  mail (damaged: it will be erased)\n"));
    codearea_empty(&area);
    CHECK(strstr(list(), "  mail (erased when no program uses it)\n"));
    // Nothing is said while there is no room, and it can be stopped.
    begin(codecopy_cmd_list);
    room = false;
    CHECK(step(false) && step(false) && !out[0]);
    room = true;
    CHECK(step(false) && out[0] && !step(true) && !held);
    no_memory = true;
    begin(codecopy_cmd_list);
    CHECK(!job && failed == 1 && !strcmp(err, "lslib: out of memory\n"));
}

// As many as the list holds, with the longest names.
TEST(the_longest_list) {
    fresh();
    char name[CODEAREA_NAME + 1];
    memset(name, 'n', CODEAREA_NAME);
    name[CODEAREA_NAME] = '\0';
    for (unsigned i = 0; i < CODEAREA_COPIES; i++)
        CHECK(copy((uint8_t)i, name, 2));
    const char *is = list();
    unsigned lines = 0;
    for (const char *p = is; (p = strchr(p, '\n')); p++)
        lines++;
    CHECK_EQ(lines, 2 + CODEAREA_COPIES + 1);
    CHECK(strstr(is, "\n128 in flash, 2.0 MB of 6.0 MB\n"));
}

TEST(emptying) {
    fresh();
    copy(1, "a", 2);
    codearea_copy_t *b = copy(2, "b", 3);
    me.login_uid = 1000;
    begin(codecopy_cmd_empty);
    CHECK(!job && failed == 1 && !codearea_emptying(&area) && strstr(err, "root"));
    me.login_uid = 0;
    not_now = "not now";
    begin(codecopy_cmd_empty);
    CHECK(!job && failed == 1 && !codearea_emptying(&area) && !strcmp(err, "lslib: not now\n"));
    not_now = NULL;
    codearea_use(&area, b);
    begin(codecopy_cmd_empty);
    CHECK(step(false) && !strcmp(drawn, "erasing 0%"));
    steps(1000000);
    CHECK(!step(false) && !held && !failed && !drawn[0]);
    CHECK_STR(out, "erased 1 copy, 16 KB\n1 copy is in use and will be erased when the programs end ('lslib'). "
                   "If the board restarts before that, run 'lslib empty' again.\n");
    codearea_unuse(&area, b);
    begin(codecopy_cmd_empty);
    steps(1000000);
    CHECK(!step(false));
    CHECK_STR(out, "erased 1 copy, 24 KB\n");
    begin(codecopy_cmd_empty);
    steps(1000000);
    CHECK(!step(false) && !strcmp(out, "erased 0 copies, 0 KB\n"));
    for (unsigned i = 0; i < sizeof flash; i++)
        if (flash[i] != 0xff) {
            CHECK(!"blank");
            break;
        }
    // It is stopped: the erasing isn't.
    copy(3, "c", 2);
    begin(codecopy_cmd_empty);
    CHECK(step(false) && !step(true) && !held && codearea_emptying(&area) && strstr(err, "goes on"));
    steps(1000000);
    // A sector keeps what it has.
    copy(4, "d", 3);
    stuck = codearea_list(&area, 0)->unit * CODEAREA_UNIT + CODEAREA_SECTOR;
    begin(codecopy_cmd_empty);
    steps(1000000);
    CHECK(!step(false) && failed == 1 && !out[0] && strstr(err, "can't be erased"));
    stuck = UINT32_MAX;
    begin(codecopy_cmd_empty);
    steps(1000000);
    CHECK(!step(false) && !failed && !strncmp(out, "erased ", 7));
}

TEST_MAIN(RUN(the_list); RUN(the_longest_list); RUN(emptying);)
