// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `pin` (src/shell/pin_cmd.c, #442) and the table of pin owners (src/core/pins.c), over a fake
// board: argument parsing, the root rule, refusing owned pins, the E9 note, watch (one watcher at a
// time) and the release at console lock (only for what the console set).

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "core/pins.h"
#include "shell/pin_cmd.h"
#include "shell/shell.h"
#include "shell_nth_stub.h"
#include "test.h"

// --- a fake board --------------------------------------------------------------------------------

static pin_state_t fake[PINS_MAX];
static int sets;                    // set_input + set_output calls
static uint64_t now;

static void fake_read(unsigned pin, pin_state_t *st) {
    *st = fake[pin];
}

static void fake_set_input(unsigned pin, pin_pull_t pull) {
    pin_state_t *st = &fake[pin];
    st->func = PIN_FUNC_SIO;
    st->out = false;
    st->out_level = false;
    st->pull_up = pull == PIN_PULL_UP;
    st->pull_down = pull == PIN_PULL_DOWN;
    st->input = true;
    st->level = st->pull_up;        // nothing outside drives it
    sets++;
}

static void fake_set_output(unsigned pin, bool level) {
    pin_state_t *st = &fake[pin];
    st->func = PIN_FUNC_SIO;
    st->out = true;
    st->out_level = level;
    st->pull_up = st->pull_down = false;
    st->input = true;
    st->level = level;
    sets++;
}

static uint64_t fake_now(void) {
    return now;
}

static pin_hw_t hw30 = {30, fake_read, fake_set_input, fake_set_output, fake_now};
static pin_hw_t hw48 = {48, fake_read, fake_set_input, fake_set_output, fake_now};

// --- a shell: output, messages, a job ------------------------------------------------------------

static char out[16384], err[1024];
static size_t out_len, err_len;
static int failed;
static shell_job_fn job;

static void put(char *buf, size_t cap, size_t *len, const char *fmt, va_list ap) {
    int n = vsnprintf(buf + *len, cap - *len, fmt, ap);
    if (n > 0)
        *len += (size_t)n < cap - *len ? (size_t)n : cap - *len - 1;
}

void shell_printf(shell_t *sh, const char *fmt, ...) {
    (void)sh;
    va_list ap;
    va_start(ap, fmt);
    put(out, sizeof(out), &out_len, fmt, ap);
    va_end(ap);
}

void shell_eprintf(shell_t *sh, const char *fmt, ...) {
    (void)sh;
    va_list ap;
    va_start(ap, fmt);
    put(err, sizeof(err), &err_len, fmt, ap);
    va_end(ap);
}

static char logged[1024];                       // the record of changes: every line, each ended by \n
void log_msg(int priority, const char *fmt, ...) {
    (void)priority;
    size_t n = strlen(logged);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(logged + n, sizeof(logged) - n - 1, fmt, ap);
    va_end(ap);
    strcat(logged, "\n");
}
void shell_job_failed(shell_t *sh) {
    (void)sh;
    failed++;
}

void shell_job_ready(shell_t *s) { (void)s; }  // the main loop's sleep (#1079): none here

void shell_run_job(shell_t *sh, shell_job_fn step, void *arg) {
    (void)arg;
    job = step;
    sh->job.fn = step;
}

bool shell_job_is(const shell_t *sh, shell_job_fn fn, const void *arg) {
    (void)arg;
    return sh->job.fn == fn;
}

// The job ended (Ctrl-C, or its step said so).
static void job_ended(shell_t *s) {
    s->job.fn = NULL;
}

static const shell_io_t console_io = {.name = "console", .console = true};
static const shell_io_t ssh_io = {.name = "ssh", .console = false};
static shell_t sh, other;
#define ALICE 1000

static void start(pin_hw_t *hw) {
    pin_release_all();                          // the last test's pins, before the reset below
    memset(fake, 0, sizeof(fake));
    for (unsigned p = 0; p < PINS_MAX; p++) {
        fake[p].func = PIN_FUNC_NULL;           // after reset: no function, input off
        pins_release(p);
    }
    pin_hw_set(hw);
    sets = 0;
    now = 1000;
    job = NULL;
    memset(&sh, 0, sizeof(sh));
    memset(&other, 0, sizeof(other));
    sh.io = &console_io;                        // the console's root
    sh.login_uid = SHELL_UID_ROOT;
    snprintf(sh.login_user, sizeof(sh.login_user), "root");
    other.io = &ssh_io;                         // another shell: root over SSH, slot 2
    other.login_uid = SHELL_UID_ROOT;
    snprintf(other.login_user, sizeof(other.login_user), "root");
    other.slot = 2;
    nth_clear();
    nth_bind(&sh);
    nth_bind(&other);
}

static shell_t *runner;                         // the shell run() types at; &sh by default

static void run(const char *args) {
    char buf[128];
    snprintf(buf, sizeof(buf), "%s", args);
    out_len = err_len = 0;
    out[0] = err[0] = '\0';
    logged[0] = '\0';
    failed = 0;
    pin_command(runner ? runner : &sh, buf);
}

// `pin` alone, as the shell gives it, after a line that wasn't read to its end.
static void run_after(const char *before) {
    char buf[128];
    snprintf(buf, sizeof(buf), "%s", before);
    pin_command(&sh, buf);
    out_len = err_len = 0;
    out[0] = err[0] = '\0';
    failed = 0;
    pin_command(&sh, NULL);
}

static int lines(const char *s) {
    int n = 0;
    for (; *s; s++)
        n += *s == '\n';
    return n;
}

// --- the table of owners -------------------------------------------------------------------------

TEST(reserved_pins) {
    const unsigned mine[] = {0, 1, 4, 5, 16, 17, 18, 19, 23, 24, 25, 29};
    for (size_t i = 0; i < sizeof(mine) / sizeof(mine[0]); i++) {
        CHECK(pins_reserved(mine[i]) != NULL);
        CHECK(!pins_claim(mine[i], "SD card detect"));  // never claimed over
        CHECK(pins_owner(mine[i]) == pins_reserved(mine[i]));
    }
    CHECK(!strcmp(pins_reserved(16), "SD card (SPI MISO)"));
    CHECK(!strcmp(pins_reserved(4), "RTC (I2C SDA)"));
    unsigned free_pins = 0;
    for (unsigned p = 0; p < 30; p++)
        free_pins += pins_reserved(p) == NULL;
    CHECK_EQ(free_pins, 18);                            // GP2-3, 6-15, 20-22, 26-28
    CHECK(pins_reserved(15) == NULL);                   // the card-detect pin is a setting's
    CHECK(pins_reserved(PINS_MAX) == NULL);
}

// The board's own pins above GP29 (docs/design/board-plus2w.md §3.2). This file is built twice:
// test_pin_cmd (SOS_BOARD_PLUS2=0, the Pico 2 family) and test_pin_cmd_plus2 (1, the Pimoroni
// Pico Plus 2 W).
TEST(board_family_pins) {
    const unsigned plus2[] = {40, 41, 42, 43, 45, 47};
    unsigned owned = 0;
    for (unsigned p = 30; p < PINS_MAX; p++)
        owned += pins_reserved(p) != NULL;
#if SOS_BOARD_PLUS2
    CHECK_EQ(owned, 6);
    for (size_t i = 0; i < sizeof(plus2) / sizeof(plus2[0]); i++) {
        CHECK(pins_reserved(plus2[i]) != NULL);
        CHECK(!pins_claim(plus2[i], "SD card detect"));
    }
    CHECK(!strcmp(pins_reserved(29), "board (Wi-Fi clock)"));
    CHECK(!strcmp(pins_reserved(40), "board (header GP26 through 1k)"));
    CHECK(!strcmp(pins_reserved(43), "board (VSYS sense)"));
    CHECK(!strcmp(pins_reserved(45), "board (user/BOOTSEL button)"));
    CHECK(!strcmp(pins_reserved(47), "board (PSRAM select)"));
    CHECK(pins_reserved(44) == NULL && pins_reserved(46) == NULL);
    CHECK_EQ(PINS_BOARD_VSYS, 43);
    start(&hw48);
    run("");
    CHECK_EQ(lines(out), 49);
    CHECK(strstr(out, "board (VSYS sense)\n") != NULL);
    CHECK(strstr(out, "board (PSRAM select)\n") != NULL);
    run("47 out 0");
    CHECK(strstr(err, "GP47 belongs to board (PSRAM select): not changed") != NULL);
    CHECK_EQ(failed, 1);
    CHECK_EQ(sets, 0);
#else
    CHECK_EQ(owned, 0);
    (void)plus2;
    CHECK(!strcmp(pins_reserved(29), "board (Wi-Fi clock, VSYS sense)"));
    CHECK_EQ(PINS_BOARD_VSYS, 29);
#endif
}

TEST(owners_claim_clash_and_release) {
    start(&hw30);
    CHECK(pins_claim(15, "SD card detect"));
    CHECK(pins_claim(15, "SD card detect"));            // the same owner again: fine
    char same[] = "SD card detect";
    CHECK(pins_claim(15, same));                        // the same text from elsewhere
    CHECK(!pins_claim(15, "Lua"));                      // another owner: refused, first stays
    CHECK(!strcmp(pins_owner(15), "SD card detect"));
    CHECK(!pins_claim(PINS_MAX, "x"));
    CHECK(!pins_claim(3, NULL));
    CHECK(pins_owner(PINS_MAX) == NULL);
    pins_release(15);
    CHECK(pins_owner(15) == NULL);
    CHECK(pins_claim(15, "Lua"));
    pins_release(15);
}

// --- the command ---------------------------------------------------------------------------------

TEST(alone_it_lists_whatever_came_before) {
    start(&hw30);
    run_after("1 2 3 4 5 9 out 1");
    CHECK_EQ(lines(out), 31);
    CHECK_EQ(sets, 0);
    CHECK_EQ(failed, 0);
}

TEST(root_only) {
    start(&hw30);
    shell_t alice = {.io = &ssh_io, .login_uid = ALICE};
    runner = &alice;                                    // an ordinary user over SSH
    run("15 out 1");
    CHECK(strstr(err, "pin: needs root: log in as root (ssh root@<host>) or use the serial console")
          != NULL);
    CHECK_EQ(failed, 1);
    CHECK_EQ(sets, 0);
    run("");                                            // reading too (the whole command)
    CHECK(strstr(err, "needs root") != NULL);
    CHECK_EQ(out_len, 0);
    alice.io = &console_io;                             // the console's channel does not help
    run("15 out 1");
    CHECK(strstr(err, "needs root") != NULL && sets == 0);
    runner = &other;                                    // root over SSH: the same rights
    run("15 out 1");
    CHECK_EQ(failed, 0);
    CHECK_EQ(sets, 1);
    CHECK(fake[15].out && fake[15].out_level);
    run("");
    CHECK_EQ(failed, 0);
    CHECK(lines(out) > 20);
    runner = NULL;
}

TEST(lists_every_pin_with_owners) {
    start(&hw30);
    run("");
    CHECK_EQ(failed, 0);
    CHECK_EQ(lines(out), 31);                           // the header and GP0-GP29
    CHECK(strstr(out, "GP4   -    -   none -     RTC (I2C SDA)\n") != NULL);
    CHECK(strstr(out, "GP29 ") != NULL);
    CHECK(strstr(out, "GP30") == NULL);
    start(&hw48);                                       // the RP2350B: bank 0 to GP47
    run("");
    CHECK_EQ(lines(out), 49);
    run("GP47");
    CHECK_EQ(failed, 0);
}

TEST(pin_numbers) {
    start(&hw30);
    run("15");
    CHECK(strstr(out, "GP15 ") != NULL);
    run("GP15");
    CHECK(strstr(out, "GP15 ") != NULL);
    run("gp15");
    CHECK(strstr(out, "GP15 ") != NULL);
    const char *bad[] = {"30", "x", "-1", "15x", "GP", "1e1", "GP99"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        run(bad[i]);
        CHECK(strstr(err, "GP0-GP29") != NULL);
        CHECK_EQ(failed, 1);
    }
    run("30");
    CHECK(strstr(err, "no pin '30'") != NULL);
}

TEST(inputs_with_pulls) {
    start(&hw30);
    run("15 in up");
    CHECK_EQ(failed, 0);
    CHECK(fake[15].pull_up && !fake[15].pull_down && !fake[15].out);
    CHECK(strstr(out, "GP15  sio  in  up   1     set by pin\n") != NULL);
    CHECK(pin_changed_mask() & (1u << 15));
    run("15 in down");
    CHECK(!fake[15].pull_up && fake[15].pull_down);
    run("15 in none");
    CHECK(!fake[15].pull_up && !fake[15].pull_down);
    run("15 in");                                       // no pull by default
    CHECK(!fake[15].pull_up && !fake[15].pull_down);
    CHECK_EQ(failed, 0);
}

TEST(outputs_and_toggle) {
    start(&hw30);
    run("20 toggle");                                   // not an output yet
    CHECK(strstr(err, "isn't an output") != NULL);
    CHECK_EQ(sets, 0);
    run("20 out 1");
    CHECK(fake[20].out && fake[20].out_level);
    CHECK(strstr(out, "GP20  sio  out none 1") != NULL);
    run("20 toggle");
    CHECK(!fake[20].out_level);
    run("20 toggle");
    CHECK(fake[20].out_level);
    run("20 out 0");
    CHECK(!fake[20].out_level);
    CHECK_EQ(failed, 0);
}

// A root shell's change of a pin is recorded as the other root actions are (users.md §8.4), once,
// where it is accepted; a refusal, a read and a `toggle` that is refused log nothing.
TEST(a_change_of_a_pin_is_recorded) {
    start(&hw30);
    run("15 in up");
    CHECK(!strcmp(logged, "pin: GP15 set as input, pull up, by root on the console\n"));
    run("15 in");
    CHECK(strstr(logged, "pin: GP15 set as input, pull none, by root on the console\n") != NULL);
    run("20 out 1");
    CHECK(strstr(logged, "pin: GP20 set as output, level 1, by root on the console\n") != NULL);
    run("20 toggle");
    CHECK(strstr(logged, "pin: GP20 set as output, level 0 (toggled), by root on the console\n") !=
          NULL);
    run("20");                                          // a read
    run("21 toggle");                                   // refused: not an output
    run("20 out 7");                                    // refused: usage
    pins_claim(22, "Lua");
    run("22 out 1");                                    // refused: owned
    CHECK_EQ(logged[0], 0);
    runner = &other;                                    // root over SSH: named by its user (and key)
    run("15 out 0");
    CHECK(strstr(logged, "pin: GP15 set as output, level 0, by root\n") != NULL);
    shell_t alice = {.io = &ssh_io, .login_uid = ALICE};
    runner = &alice;
    run("15 out 1");                                    // an ordinary user: refused, nothing logged
    CHECK_EQ(logged[0], 0);
    runner = NULL;
    run("15 in");                                       // the console has the last word on the pins
}

TEST(owned_pins_are_read_but_never_changed) {
    start(&hw30);
    pins_claim(22, "Lua");                              // a claimed pin, like a reserved one
    run("22 out 1");
    CHECK(strstr(err, "GP22 belongs to Lua: not changed") != NULL);
    const char *changes[] = {"4 out 1", "4 in up", "4 toggle", "GP4 in"};
    for (size_t i = 0; i < sizeof(changes) / sizeof(changes[0]); i++) {
        run(changes[i]);
        CHECK(strstr(err, "GP4 belongs to RTC (I2C SDA): not changed") != NULL);
        CHECK_EQ(failed, 1);
    }
    CHECK_EQ(sets, 0);
    CHECK_EQ(pin_changed_mask(), 0);
    run("4");                                           // reading is fine
    CHECK_EQ(failed, 0);
    CHECK(strstr(out, "RTC (I2C SDA)") != NULL);
}

TEST(usage_errors) {
    start(&hw30);
    const char *bad[] = {"15 out 2", "15 out", "15 in sideways", "15 frob", "15 out 1 2",
                         "15 toggle now", "15 watch 3", "15 in up now extra"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        run(bad[i]);
        CHECK(strstr(err, "usage: pin") != NULL);
        CHECK_EQ(failed, 1);
    }
    CHECK_EQ(sets, 0);
}

TEST(release_at_lock_puts_changed_pins_back) {
    start(&hw30);
    run("20 out 1");
    run("21 in up");
    sets = 0;
    pin_release_all();
    CHECK_EQ(sets, 2);
    CHECK(!fake[20].out && !fake[20].pull_up && !fake[20].pull_down);
    CHECK(!fake[21].out && !fake[21].pull_up && !fake[21].pull_down);
    CHECK_EQ(pin_changed_mask(), 0);
    pin_release_all();                                  // nothing left: nothing touched
    CHECK_EQ(sets, 2);
}

// What root set over SSH is not the console's to take back: the console locking itself (an idle
// timer, a closed terminal) leaves it driven, and the pin stays "set by pin" and off `sd detect`.
// A pin the console set goes back, whoever set the others; and the last to set a pin decides.
TEST(the_consoles_lock_releases_only_what_the_console_set) {
    start(&hw30);
    run("20 out 1");                                    // by the console
    runner = &other;
    run("21 out 1");                                    // by root over SSH
    run("22 in up");
    runner = NULL;
    sets = 0;
    pin_release_all();
    CHECK_EQ(sets, 1);                                  // GP20 only
    CHECK(!fake[20].out);
    CHECK(fake[21].out && fake[21].out_level);
    CHECK(fake[22].pull_up);
    CHECK_EQ(pin_changed_mask(), (1ull << 21) | (1ull << 22));
    CHECK(strstr((run(""), out), "GP21  sio  out none 1     set by pin\n") != NULL);
    run("21 out 0");                                    // the console takes the pin over
    sets = 0;
    pin_release_all();
    CHECK_EQ(sets, 1);
    CHECK(!fake[21].out);
    CHECK_EQ(pin_changed_mask(), 1ull << 22);
    runner = &other;                                    // and root over SSH takes one back
    run("20 out 1");
    runner = NULL;
    run("20 out 0");
    runner = &other;
    run("20 out 1");
    runner = NULL;
    sets = 0;
    pin_release_all();
    CHECK_EQ(sets, 0);
    CHECK(fake[20].out);
    for (const char *clean[] = {"20 in none", "22 in none"}, **c = clean; c < clean + 2; c++)
        run(*c);                                        // the console takes them: nothing left over
    pin_release_all();
    CHECK_EQ(pin_changed_mask(), 0);
}

// A pin `pin` changed and a feature claimed since (card detect, say) is the feature's: the lock's
// release leaves it as the feature set it up (#560).
TEST(release_at_lock_leaves_a_claimed_pin) {
    start(&hw30);
    run("15 out 1");
    run("20 out 1");
    CHECK(pins_claim(15, "SD card detect"));
    fake[15].out = false;                               // the feature set it up as an input
    fake[15].pull_up = true;
    sets = 0;
    pin_release_all();
    CHECK_EQ(sets, 1);                                  // GP20 only
    CHECK(fake[15].pull_up && !fake[15].out);
    CHECK(!fake[20].out);
    CHECK_EQ(pin_changed_mask(), 0);
    pins_release(15);
}

TEST(pull_down_reading_1_gets_the_e9_note) {
    start(&hw30);
    run("15 in down");
    CHECK(strstr(out, "E9") == NULL);                   // reads 0: nothing to say
    fake[15].level = true;                              // the pad latched high
    run("15");
    CHECK(strstr(out, "GP15  sio  in  down 1*") != NULL);
    CHECK(strstr(out, "erratum E9") != NULL);
    run("");                                            // in the list too, the note once
    CHECK(strstr(out, "1*") != NULL);
    const char *note = strstr(out, "erratum E9");
    CHECK(note != NULL && strstr(note + 1, "erratum E9") == NULL);
    run("15 in up");                                    // a 1 with the pull-up: fine
    CHECK(strstr(out, "E9") == NULL);
    // A peripheral's pin reading 1 over the pull-down: the peripheral drives it (the UART's TX
    // idles high, as dev-1 showed on GP0), not an E9 latch.
    fake[0] = (pin_state_t){.func = 2, .pull_down = true, .input = true, .level = true};
    run("0");
    CHECK(strstr(out, "GP0   uart -   down 1     console (UART TX)") != NULL);
    CHECK(strstr(out, "E9") == NULL);
}

TEST(watch_reports_debounced_changes) {
    start(&hw30);
    run("15 watch");                                    // input off: refused
    CHECK(strstr(err, "input is off") != NULL);
    CHECK(job == NULL);
    run("15 in up");
    run("15 watch");
    CHECK(job != NULL);
    CHECK(strstr(out, "GP15: 1 (Ctrl-C stops)") != NULL);
    out_len = 0;
    out[0] = '\0';
    fake[15].level = false;                             // a bounce: 10 ms, then back
    now += 1;
    CHECK(job(&sh, NULL, false));
    now += 10;
    CHECK(job(&sh, NULL, false));
    fake[15].level = true;
    now += 1;
    CHECK(job(&sh, NULL, false));
    CHECK_EQ(out_len, 0);
    fake[15].level = false;                             // held 25 ms: reported
    now += 500;
    uint64_t went = now;
    CHECK(job(&sh, NULL, false));
    now += 25;
    CHECK(job(&sh, NULL, false));
    char want[64];
    snprintf(want, sizeof(want), "GP15: 0 (+%llu ms)\n", (unsigned long long)(went - 1000));
    CHECK(!strcmp(out, want));
    CHECK(!job(&sh, NULL, true));                       // Ctrl-C
    job_ended(&sh);
    fake[16].input = true;                              // an owned input can be watched
    run("16 watch");
    CHECK_EQ(failed, 0);
    CHECK(!job(&sh, NULL, true));
    job_ended(&sh);
}

// The watch is one struct: a second watcher, on the console or over SSH, is refused and told who
// has it, until the first one ends; then it may.
TEST(one_watcher_at_a_time) {
    start(&hw30);
    run("15 in up");
    run("15 watch");                                    // the console's
    CHECK_EQ(failed, 0);
    runner = &other;                                    // root over SSH, slot 2
    run("21 in up");
    run("21 watch");
    CHECK_EQ(failed, 1);
    CHECK(strstr(err, "pin: busy: console is watching GP15") != NULL);
    CHECK(other.job.fn == NULL);
    out_len = 0;
    out[0] = '\0';
    CHECK(job(&sh, NULL, false));                       // and it still reports its own pin
    fake[15].level = false;
    now += 100;
    CHECK(job(&sh, NULL, false));
    now += 100;
    CHECK(job(&sh, NULL, false));
    CHECK(strstr(out, "GP15: 0") != NULL);
    CHECK(!job(&sh, NULL, true));                       // the console's Ctrl-C
    job_ended(&sh);
    run("21 watch");                                    // now free: root over SSH may
    CHECK_EQ(failed, 0);
    CHECK(other.job.fn != NULL);
    runner = &sh;
    run("15 watch");                                    // and the console is the one refused
    CHECK_EQ(failed, 1);
    CHECK(strstr(err, "pin: busy: root/2 is watching GP21") != NULL);
    runner = NULL;
    CHECK(!job(&other, NULL, true));
    job_ended(&other);
    pin_release_all();
    run("21 in none");
    pin_release_all();
}

// A watch inside a pipeline (`pin 5 watch | grep GP`) is the line's job, not the watch step, so
// the job of its shell is not the watch: the watcher is the watch's own record (C2).
TEST(a_watch_in_a_pipeline_is_still_the_watcher) {
    start(&hw30);
    run("15 in up");
    run("15 watch");
    CHECK_EQ(failed, 0);
    shell_job_fn watch_step_fn = job;
    sh.job.fn = (shell_job_fn)0;                        // the line's chain is the shell's job
    job_ended(&sh);
    runner = &other;
    run("21 in up");
    run("21 watch");
    CHECK_EQ(failed, 1);
    CHECK(strstr(err, "pin: busy: console is watching GP15") != NULL);
    CHECK(strstr(err, "Ctrl-C there") != NULL);
    CHECK(!watch_step_fn(&sh, NULL, true));              // the line ended (Ctrl-C, or the shell)
    run("21 watch");
    CHECK_EQ(failed, 0);
    CHECK(!job(&other, NULL, true));
    job_ended(&other);
    runner = NULL;
    run("15 in none");
    run("21 in none");
    pin_release_all();
}

// A watch in a job stopped with Ctrl-Z is not stepped: it hears no Ctrl-C and no detach, and no
// other session can end it. After 5 seconds without a step another root shell takes the watch;
// the stopped one ends when it is continued, and its end does not take the watch from the new
// watcher. The shell's own stopped watch is its own to continue.
TEST(a_stopped_watch_can_be_taken_by_another_session) {
    start(&hw30);
    run("15 in up");
    run("15 watch");                                    // the console's
    CHECK_EQ(failed, 0);
    shell_job_fn stopped = job;                         // Ctrl-Z: its step no longer runs
    CHECK(stopped(&sh, NULL, false));
    runner = &other;
    run("21 in up");
    now += 4999;
    run("21 watch");                                    // not yet: it may only be a slow moment
    CHECK_EQ(failed, 1);
    CHECK(strstr(err, "pin: busy: console is watching GP15") != NULL);
    runner = &sh;
    now += 10000;
    run("15 watch");                                    // its own stopped watch: refused ('fg')
    CHECK_EQ(failed, 1);
    CHECK(strstr(err, "pin: busy: console is watching GP15") != NULL);
    runner = &other;
    run("21 watch");                                    // 5 seconds and more: taken
    CHECK_EQ(failed, 0);
    CHECK(other.job.fn != NULL);
    out_len = 0;
    out[0] = '\0';
    CHECK(!stopped(&sh, NULL, false));                  // 'fg' at the console: its watch is over
    CHECK(strstr(err, "pin: watch ended: another session took the watch") != NULL);
    CHECK(!stopped(&sh, NULL, true));                   // and its end leaves the new watcher's
    runner = &sh;
    run("15 watch");
    CHECK_EQ(failed, 1);
    CHECK(strstr(err, "pin: busy: root/2 is watching GP21") != NULL);
    fake[21].level = false;                             // the new watch reports its own pin
    now += 100;
    CHECK(other.job.fn(&other, NULL, false));
    now += 100;
    CHECK(other.job.fn(&other, NULL, false));
    CHECK(strstr(out, "GP21: 0") != NULL);
    CHECK(!other.job.fn(&other, NULL, true));
    job_ended(&other);
    job_ended(&sh);
    runner = NULL;
    run("15 in none");
    run("21 in none");
    pin_release_all();
}

// A detached root shell cannot be reached with Ctrl-C: its watch ends at its next step, so it
// does not keep `pin watch` from every other session (C3).
TEST(a_watch_ends_when_its_shell_detaches) {
    start(&hw30);
    static const shell_io_t detached_io = {.name = "ssh", .console = false, .detached = true};
    runner = &other;
    run("21 in up");
    run("21 watch");
    CHECK_EQ(failed, 0);
    CHECK(job(&other, NULL, false));                    // attached: it goes on
    other.io = &detached_io;                            // the connection dropped: detached
    out_len = 0;
    out[0] = '\0';
    CHECK(!job(&other, NULL, false));
    CHECK(strstr(out, "GP21: watch ended: the session detached") != NULL);
    job_ended(&other);
    runner = &sh;
    run("15 in up");
    run("15 watch");                                    // free again
    CHECK_EQ(failed, 0);
    CHECK(!job(&sh, NULL, true));
    job_ended(&sh);
    runner = NULL;
    other.io = &ssh_io;
    run("15 in none");
    run("21 in none");
    pin_release_all();
}

TEST(no_hardware) {
    start(&hw30);
    pin_hw_set(NULL);
    run("");
    CHECK(strstr(err, "no pins") != NULL);
}

TEST_MAIN(
    RUN(reserved_pins);
    RUN(board_family_pins);
    RUN(owners_claim_clash_and_release);
    RUN(root_only);
    RUN(alone_it_lists_whatever_came_before);
    RUN(lists_every_pin_with_owners);
    RUN(pin_numbers);
    RUN(inputs_with_pulls);
    RUN(outputs_and_toggle);
    RUN(a_change_of_a_pin_is_recorded);
    RUN(owned_pins_are_read_but_never_changed);
    RUN(usage_errors);
    RUN(release_at_lock_puts_changed_pins_back);
    RUN(the_consoles_lock_releases_only_what_the_console_set);
    RUN(one_watcher_at_a_time);
    RUN(a_watch_in_a_pipeline_is_still_the_watcher);
    RUN(a_watch_ends_when_its_shell_detaches);
    RUN(a_stopped_watch_can_be_taken_by_another_session);
    RUN(release_at_lock_leaves_a_claimed_pin);
    RUN(pull_down_reading_1_gets_the_e9_note);
    RUN(watch_reports_debounced_changes);
    RUN(no_hardware);
)
