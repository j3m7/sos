// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/shell/codecopy_cmd.c over the real src/core/codearea.c: the copies of programs' code that `progmem` lists, `progmem empty`,
// and the setting `progmem flash`.

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/heaptag.h"
#include "core/settings.h"
#include "native/codecopy.h"
#include "shell/codecopy_cmd.h"
#include "shell/progmem_text.h"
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
bool shell_job_room(shell_t *sh, int need) { (void)sh; CHECK(need >= PROGMEM_LINE && need <= SHELL_ROOM_MAX); return room; }
void shell_job_ready(shell_t *sh) { (void)sh; }
void shell_job_wait_until(shell_t *sh, uint64_t at) { (void)sh; CHECK(at == 1000 + 100000); }
static uint64_t clock_us = 1000;
uint64_t shell_now_us(void) { return clock_us; }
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
static sos_config_t conf;
static const char *unread, *unsaved;
static unsigned saves, switched;
static char logged[64];
const sos_config_t *settings(void) { return &conf; }
const char *settings_unread(unsigned id) { CHECK_EQ(id, SETREC_SYSTEM); return unread; }
bool codecopy_off(void) { return unread || conf.code_flash_off; }
void codecopy_switched(void) { switched++; }
static codeuse_t use;
static bool counted;
const codeuse_t *codecopy_use(void) { return counted ? &use : NULL; }
const char *settings_set_bytes(size_t offset, const void *from, size_t len) {
    CHECK(offset == offsetof(sos_config_t, code_flash_off) && len == sizeof conf.code_flash_off);
    if (unsaved || unread)              // what can't be read isn't written over either
        return unsaved ? unsaved : unread;
    memcpy((uint8_t *)&conf + offset, from, len);
    saves++;
    return NULL;
}
void shell_log_change(const shell_t *sh, const char *fmt, ...) { (void)sh; va_list ap; va_start(ap, fmt); vsnprintf(logged, sizeof logged, fmt, ap); va_end(ap); }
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
    memset(&conf, 0, sizeof conf);
    unread = unsaved = NULL;
    saves = switched = 0;
    memset(&use, 0, sizeof use);
    counted = false;
    clock_us = 1000;
    logged[0] = '\0';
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
    CHECK(!strncmp(is, "\n" PROGMEM_COPIES "\n256 KB  b8b8b8b8   yes  mail\n1.5 MB  5d5d5d5d    no  x", 84));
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
    CHECK(!job && failed == 1 && !strcmp(err, "progmem: out of memory\n"));
}

static const char *shows(void) {
    begin(codecopy_cmd_use);
    while (step(false))
        ;
    CHECK(!held);
    return out;
}
static void started(uint8_t id, const char *path, bool flash_, uint32_t s) {
    uint8_t key[CODEAREA_HASH];
    memset(key, id, sizeof key);
    codeuse_start(&use, key, path, 100000, flash_, s);
}
static void ended(uint8_t id, uint32_t s) {
    uint8_t key[CODEAREA_HASH];
    memset(key, id, sizeof key);
    codeuse_end(&use, key, s);
}

// What was started, the latest first and what runs before it, then the copies of what wasn't.
TEST(how_much_it_is_used) {
    fresh();
    clock_us = 59000000;
    const char *none = "nothing was started; counted since the board started, 59 s ago\n"
                       "0 copies made, 0 made room\n0 sectors of flash erased, 1536 of 1536 can be erased now\n";
    CHECK_STR(shows(), none);
    conf.code_flash_off = 1;
    CHECK(!strncmp(shows(), none, strlen(none)) && !strcmp(out + strlen(none), "flash: off: nothing is copied, and no program starts from a copy\n"));
    conf.code_flash_off = 0;
    copy(0xaa, "foil", 12);
    codearea_copy_t *cc = copy(0x5a, "cc", 31);
    copy(0x1a, "irc", 8);
    clock_us = 10000ull * 1000000;
    counted = true;
    started(0x1a, "/var/bin/irc", false, 100);
    ended(0x1a, 200);
    started(0x1a, "/var/bin/irc", true, 9000);
    ended(0x1a, 9280);
    started(0x77, "/root/se\033cret", false, 9990);         // no copy; only the name, and nothing of it reaches the terminal
    ended(0x77, 9995);
    started(0x5a, "/var/bin/cc", true, 50);
    codearea_use(&area, cc);
    now = clock_us / 1000;
    const char *is = shows();
    CHECK(!strncmp(is, PROGMEM_USE "\n"
                   "     1      1         now     -  248 KB  5a5a5a5a  cc\n"
                   "     1      0         5 s     -   98 KB  77777777  se", 160) && !strchr(is, '\033'));
    CHECK(strstr(is, "\n     2      1      12 min     2   64 KB  1a1a1a1a  irc\n"
                     "     0      0           -     1   96 KB  aaaaaaaa  foil\n"
                     "counted since the board started, 2 h 46 min ago\n3 copies made, 0 made room\n"));
    use.lost = true;
    CHECK(strstr(shows(), "\n     ?      ?           ?     1   96 KB  aaaaaaaa  foil\n"));
    use.lost = false;
    // In the middle of it one is started for the first time, and a copy gets a free place before the others': each is shown once.
    begin(codecopy_cmd_use);
    CHECK(step(false));
    started(0xaa, "/var/bin/foil", false, 9999);
    while (step(false))
        ;
    CHECK(strstr(out, "\n     1      0         now     1   96 KB  aaaaaaaa  foil\n") && !strstr(strstr(out, "foil") + 1, "foil"));
    ended(0xaa, 10000);
    counted = false;                    // nothing was started when it began
    begin(codecopy_cmd_use);
    counted = true;
    while (step(false))
        ;
    CHECK(strstr(out, "  foil\n") && strstr(out, "  cc\n") && strstr(out, "  irc\n"));
    // Two copies of one: the good one is shown.
    codearea_damaged(&area, cc);
    copy(0x5a, "cc", 31);
    CHECK(strstr(shows(), "  248 KB  5a5a5a5a  cc\n") && !strstr(strstr(out, "  cc\n") + 1, "  cc\n") && !strstr(out, "now     -"));
    // Nothing while there is no room; it can be stopped; no memory.
    begin(codecopy_cmd_use);
    room = false;
    CHECK(step(false) && !out[0]);
    room = true;
    CHECK(step(false) && out[0] && !step(true) && !held);
    no_memory = true;
    begin(codecopy_cmd_use);
    CHECK(!job && failed == 1 && !strcmp(err, "progmem: out of memory\n"));
}

// The widest line still fits its buffer, and its columns stay apart.
TEST(the_widest_use) {
    codeuse_line_t l = { .starts = UINT32_MAX, .flash = UINT32_MAX, .bytes = UINT32_MAX };
    char line[PROGMEM_LINE], name[CODEAREA_NAME + 1];
    memset(name, 'n', CODEAREA_NAME);
    name[CODEAREA_NAME] = '\0';
    progmem_use(&l, false, NULL, 0, name, UINT32_MAX, line);
    CHECK(strlen(line) < sizeof line - 1 && !strncmp(line, "4294967295 4294967295 ", 22) && strstr(line, "nnn"));
}

static void on(shell_t *sh) { codecopy_cmd_switch(sh, true); }
static void off(shell_t *sh) { codecopy_cmd_switch(sh, false); }

#define OFF "flash: off: nothing is copied any more, and no program starts from a copy\n"
#define OFF_LISTED "flash: off: nothing is copied, and no program starts from a copy\n"

// On when never set. Off says what is in flash and how to erase it; the list says that it is off. Saved once, and first.
TEST(the_switch) {
    fresh();
    CHECK(!strstr(list(), "flash:"));
    begin(on);
    CHECK(!saves && !switched && !failed && !logged[0]);
    CHECK_STR(out, "flash: on: programs are copied to flash, and start from there\n");
    begin(off);
    CHECK(saves == 1 && switched == 1 && conf.code_flash_off == 1 && !failed);
    CHECK_STR(logged, "progmem: flash off");
    CHECK_STR(out, OFF "no copy is in flash, but parts of one may be, where whoever has the board can read them: 'progmem empty' erases those\n");
    CHECK_STR(list(), OFF_LISTED);
    copy(1, "mail", 32);
    begin(off);                         // as it is: not written again, and it says the same
    CHECK(saves == 1 && switched == 1);
    CHECK_STR(out, OFF "1 copy is still in flash, 256 KB, where whoever has the board can read it: 'progmem empty' erases it\n");
    copy(2, "irc", 16);
    begin(off);
    CHECK_STR(out, OFF "2 copies are still in flash, 384 KB, where whoever has the board can read them: 'progmem empty' erases them\n");
    CHECK(strstr(list(), "\n2 in flash, 384 KB of 6.0 MB\n" OFF_LISTED));
    no_memory = true;                   // what is there can't be counted
    begin(off);
    CHECK_STR(out, OFF "what is in flash already stays there, where whoever has the board can read it: 'progmem empty' erases it\n");
    no_memory = false;
    begin(on);
    CHECK(saves == 2 && switched == 2 && !conf.code_flash_off && !failed);
    CHECK_STR(logged, "progmem: flash on");
    CHECK(!strstr(list(), "flash: off"));
}

// It can't be saved: nothing changes, and it says why. Nor without root. The stored one can't be read: it is off, and the list says why.
// Neither word can be saved then; "off" says all the same what is in flash.
TEST(the_switch_not_saved) {
    fresh();
    unsaved = "new firmware is on trial";
    begin(off);
    CHECK(!conf.code_flash_off && !switched && failed == 1 && !out[0] && !logged[0]);
    CHECK_STR(err, "not changed: new firmware is on trial\n");
    unsaved = NULL;
    me.login_uid = 1000;
    begin(off);
    CHECK(!conf.code_flash_off && !saves && !switched && failed == 1 && !out[0]);
    me.login_uid = 0;
    for (int k = 0; k < 2; k++) {
        unread = "damaged";
        CHECK_STR(list(), "flash: off, as the setting can't be read (dmesg says why): nothing is copied, and no program starts from a copy\n");
        begin(k ? on : off);
        CHECK(!saves && !switched && failed == 1 && !logged[0]);
        CHECK_STR(err, "not changed: damaged\n");
        CHECK(k ? !out[0] : !strncmp(out, OFF, strlen(OFF)) && strstr(out, "'progmem empty'"));
    }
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
    CHECK(!job && failed == 1 && !codearea_emptying(&area) && !strcmp(err, "progmem: not now\n"));
    not_now = NULL;
    codearea_use(&area, b);
    begin(codecopy_cmd_empty);
    CHECK(step(false) && !strcmp(drawn, "erasing 0%"));
    steps(1000000);
    CHECK(!step(false) && !held && !failed && !drawn[0]);
    CHECK_STR(out, "erased 1 copy, 16 KB\n1 copy is in use and will be erased when the programs end ('progmem'). "
                   "If the board restarts before that, run 'progmem empty' again.\n");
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

TEST_MAIN(RUN(the_list); RUN(the_switch); RUN(how_much_it_is_used); RUN(the_widest_use); RUN(the_switch_not_saved); RUN(the_longest_list); RUN(emptying);)
