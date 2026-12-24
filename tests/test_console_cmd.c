// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/shell/console_cmd.c: who may turn the UART console on, what is saved, and what
// a boot and `config reset` do with it, with the port and the record stood in for.

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "core/featrec.h"
#include "core/featstore.h"
#include "core/log.h"
#include "core/settings.h"
#include "shell/console_uart.h"
#include "test.h"

static char out[1024];
static bool failed;
static int changes;

#define SAY(name)                                                   \
    void name(shell_t *sh, const char *fmt, ...) {                  \
        (void)sh;                                                   \
        size_t n = strlen(out);                                     \
        va_list ap;                                                 \
        va_start(ap, fmt);                                          \
        vsnprintf(out + n, sizeof(out) - n, fmt, ap);               \
        va_end(ap);                                                 \
    }
SAY(shell_printf)
SAY(shell_eprintf)
void shell_log_change(const shell_t *sh, const char *fmt, ...) {
    (void)sh;
    (void)fmt;
    changes++;
}
void shell_job_failed(shell_t *sh) {
    (void)sh;
    failed = true;
}
static int logs;
void log_msg(int priority, const char *fmt, ...) {
    (void)priority;
    (void)fmt;
    logs++;
}

static settings_owner_gone_fn gone;
void settings_on_owner_gone(settings_owner_gone_fn fn) { gone = fn; }

static uint8_t record[64];
static size_t record_len;
static const char *why_not;             // the record can't be read or saved
static bool is_lost;
static int saves;
const char *featstore_read(featstore_read_fn fn, void *arg, bool *lost) {
    *lost = is_lost;
    if (!why_not)
        fn(record, record_len, arg);
    return why_not;
}
const char *featstore_change(featstore_change_fn fn, void *arg) {
    if (why_not && !is_lost)
        return why_not;
    CHECK(fn(record, &record_len, sizeof(record), arg));
    saves++;
    return NULL;
}

static bool running;
static size_t said_before_stop;
void console_uart_start(void) { running = true; }
void console_uart_stop(void) {
    running = false;
    said_before_stop = strlen(out);
}
bool console_uart_running(void) { return running; }

static const shell_io_t io = {.name = "ssh0"};
static shell_t root = {.io = &io, .uid = 0, .user = "root"};
static shell_t alice = {.io = &io, .uid = 1000, .user = "alice"};

static const char *type(shell_t *sh, const char *a, const char *b, const char *c) {
    char w[4][16] = {"console"};
    char *argv[5] = {w[0], w[1], w[2], w[3], NULL};
    const char *given[] = {a, b, c};
    int argc = 1;
    for (int i = 0; i < 3 && given[i]; i++)
        snprintf(w[argc++], sizeof(w[0]), "%s", given[i]);
    out[0] = '\0';
    failed = false;
    console_commands[0].runv(sh, argc, argv);
    return out;
}

TEST(off_by_default) {
    console_uart_boot();
    CHECK(!running && !logs);
    CHECK(!strcmp(type(&alice, NULL, NULL, NULL), "usb:  on\nuart: off\n"));
}

TEST(on_is_saved_and_starts_at_boot) {
    CHECK(strstr(type(&alice, "uart", "on", NULL), "needs root") != NULL);
    CHECK(failed && !running && !saves);
    CHECK(!strcmp(type(&root, "uart", "on", NULL), "console: uart on\n"));
    CHECK(!failed && running && saves == 1 && changes == 1);
    type(&root, "uart", "on", NULL);            // as it is: flash isn't written
    CHECK(running && saves == 1 && changes == 1);
    CHECK(strstr(type(&alice, "uart", NULL, NULL), "uart: on, GP0 TX, GP1 RX") != NULL);
    running = false;
    console_uart_boot();
    CHECK(running);
}

TEST(off_answers_first) {
    CHECK(strstr(type(&alice, "uart", "off", NULL), "needs root") != NULL);
    CHECK(running && saves == 1);
    CHECK(!strcmp(type(&root, "uart", "off", NULL), "console: uart off\n"));
    CHECK(!running && saves == 2 && record_len == 0);
    CHECK_EQ(said_before_stop, strlen(out));    // the answer went out on the UART too
    console_uart_boot();
    CHECK(!running);
}

TEST(not_saved_changes_nothing) {
    why_not = "no owner secret";
    int was = saves;
    CHECK(!strcmp(type(&root, "uart", "on", NULL), "console: not saved: no owner secret\n"));
    CHECK(failed && !running && saves == was);
    console_uart_boot();
    CHECK(!running && logs);
    CHECK(strstr(type(&root, NULL, NULL, NULL), "can't be read") != NULL);
    is_lost = true;                             // another owner's: off, and a save replaces it
    console_uart_boot();
    CHECK(strstr(type(&root, NULL, NULL, NULL), "can't be read") == NULL);
    why_not = NULL;
    is_lost = false;
}

TEST(config_reset_turns_it_off_at_the_next_boot) {
    type(&root, "uart", "on", NULL);
    CHECK(running);
    gone();
    record_len = 0;
    CHECK(running);                             // its answer, and `setup`, may be on this port
    CHECK(strstr(type(&root, NULL, NULL, NULL), "; off from the next boot") != NULL);
    int was = saves;
    type(&root, "uart", "on", NULL);            // not taken for saved already
    CHECK(running && saves == was + 1);
}

TEST(usage) {
    CHECK(strstr(type(&root, "uart", "maybe", NULL), "usage:") != NULL);
    CHECK(failed);
    CHECK(strstr(type(&root, "usb", "off", NULL), "usage:") != NULL);
    CHECK(strstr(type(&root, "uart", "off", "now"), "usage:") != NULL);
    CHECK(running);
}

TEST_MAIN(
    RUN(off_by_default);
    RUN(on_is_saved_and_starts_at_boot);
    RUN(off_answers_first);
    RUN(not_saved_changes_nothing);
    RUN(config_reset_turns_it_off_at_the_next_boot);
    RUN(usage);
)
