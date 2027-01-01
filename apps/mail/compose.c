// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See compose.h.

#include "compose.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "account.h"
#include "conn.h"
#include "libscreen.h"
#include "store.h"

#define IDLE_MS   1000                  // without a key: then it is saved
#define LATEST_US 10000000u             // or at the latest
#define ROOM      (64u << 10)           // for what is written

static ui_edit *editor;
static struct stat known;               // the file as it was read or saved last

static bool changed(const char *path) {
    struct stat now;
    return stat(path, &now) < 0 || now.st_size != known.st_size || now.st_mtim.tv_sec != known.st_mtim.tv_sec ||
           now.st_mtim.tv_nsec != known.st_mtim.tv_nsec;
}

static bool save(const char *path, bool over) {
    if (!over && changed(path))
        return errno = EBUSY, false;
    size_t n = ui_edit_length(editor), at = 0, done = 0, k;
    char *all = malloc(n + 2);
    if (!all)
        return errno = ENOMEM, false;
    while ((k = ui_edit_read(editor, &at, all + done, n + 2 - done)) > 0)
        done += k;
    bool ok = store_write(path, (const uint8_t *)all, done) && stat(path, &known) == 0;
    int e = errno;
    free(all);
    errno = e;
    return ok;
}

static const char *not_saved(int e) {
    static char said[96];
    snprintf(said, sizeof said, "NOT SAVED: %s", e == EBUSY ? "another program changed it. Ctrl-S saves over that" : strerror(e));
    return said;
}

static bool save_and_say(const char *path, bool over) {
    bool ok = save(path, over);
    ui_edit_saved(editor, ok, ok ? "saved" : not_saved(errno));
    return ok;
}

// Where the writing begins: the address if there is none yet, else the text.
static size_t start_of(const char *text, size_t n) {
    if (n >= 5 && !memcmp(text, "To: \n", 5))
        return 4;
    for (size_t i = 0; i + 1 < n; i++)
        if (text[i] == '\n' && text[i + 1] == '\n')
            return i + 2;
    return 0;
}

static const char *open_editor(const char *path, const char *name) {
    struct stat st;
    int fd = open(path, O_RDONLY);
    if (fd < 0 || fstat(fd, &st) < 0) {
        int e = errno;
        if (fd >= 0)
            close(fd);
        return strerror(e);
    }
    known = st;
    size_t n = (size_t)st.st_size, got = 0, most = n + ROOM < ui_edit_max() ? n + ROOM : ui_edit_max();
    char *to = NULL;
    editor = st.st_size >= 0 && n <= ui_edit_max() ? ui_edit_new(name, n, most, &to) : NULL;
    if (!editor) {
        close(fd);
        return n > ui_edit_max() ? "it is too large for the editor" : "not enough memory";
    }
    ssize_t k = 0;
    while (got < n && (k = read(fd, to + got, n - got)) > 0)
        got += (size_t)k;
    close(fd);
    if (got < n)
        return k < 0 ? strerror(errno) : "it changed just now";
    size_t at = start_of(to, n);
    ui_edit_start(editor);
    ui_edit_goto(editor, ui_edit_crlf(editor) ? 0 : at);
    return NULL;
}

compose_t compose_edit(const char *path, const char *name, const char *note, const char **why) {
    bool touched = false, tried = false;        // tried: it can't be saved, and no key came since
    uint64_t since = 0;                         // the first change that isn't saved; 0: none
    compose_t end = COMPOSE_LEFT;
    editor = NULL;
    *why = open_editor(path, name);
    if (*why)
        return ui_edit_free(editor), COMPOSE_REFUSED;
    ui_edit_message(editor, note);
    ui_ctrl_c_in_turn(true);
    for (;;) {
        int key = ui_key(ui_edit_screen(editor), since && !tried ? IDLE_MS : -1);
        if (key == UI_FAILED) {
            int e = errno;
            if (since)
                save(path, false);
            errno = e;
            end = COMPOSE_FAILED;
            break;
        }
        bool prompt = ui_edit_asking(editor);
        if (key != UI_IDLE && key != UI_KEY_RESIZED) {
            tried = false;
            // Leaving saves too; only if that fails the editor asks whether to leave without.
            if ((key == 17 || key == 24) && !prompt && ui_edit_modified(editor) && !ui_edit_leaving(editor) && save_and_say(path, false))
                since = 0;
            int a = ui_edit_key(editor, key);
            if (a == UI_QUIT) {
                end = ui_edit_modified(editor) ? COMPOSE_DROPPED : changed(path) ? COMPOSE_CHANGED : COMPOSE_LEFT;
                break;
            }
            if (a == UI_SAVE) {
                save_and_say(path, true);
                since = 0;
            }
        }
        touched = touched || ui_edit_modified(editor);
        if (!ui_edit_modified(editor)) {
            since = 0;
            continue;
        }
        if (!since)
            since = conn_now_us();
        if (tried || (key != UI_IDLE && conn_now_us() - since < LATEST_US))
            continue;
        if (save(path, false)) {                     // without a word: a message or a question may be on the screen
            ui_edit_saved(editor, true, NULL);
            since = 0;
        } else {
            int e = errno;
            tried = true;
            since = conn_now_us();          // not again at every key
            if (!prompt)
                ui_edit_message(editor, not_saved(e));
        }
    }
    int e = errno;
    ui_ctrl_c_in_turn(false);
    ui_edit_free(editor);
    errno = e;
    return end != COMPOSE_LEFT || touched ? end : COMPOSE_UNTOUCHED;
}

// --- the drafts ----------------------------------------------------------------------------------------

static drafts_row_t *drafts;
static int n_drafts;

static size_t draft_count(void *ctx) { return (void)ctx, (size_t)n_drafts + 1; }
static void draft_row(void *ctx, size_t i, char *out, size_t cap, size_t cols) {
    (void)ctx, (void)cols;
    if (!i) {
        snprintf(out, cap, "a new message");
        return;
    }
    const drafts_row_t *d = &drafts[i - 1];
    char more[16] = "";
    if (d->more)
        snprintf(more, sizeof more, " +%u", d->more);
    snprintf(out, cap, "%-9s %s%s%s  %s", d->name, d->maybe ? "(maybe sent) " : "", d->to[0] ? d->to : "(to nobody yet)", more,
             d->subject[0] ? plain(d->subject) : "(no subject)");
}

static void read_drafts(const char *home, const char *account, ui_list *page) {
    n_drafts = drafts_list(home, account, drafts, DRAFTS_MAX);
    if (n_drafts < 0) {
        n_drafts = 0;
        ui_list_message(page, strerror(errno));
    }
}

int compose_choose(const char *home, const char *account, char name[DRAFTS_NAME]) {
    static const int codes[] = { UI_KEY_RIGHT, UI_KEY_LEFT, 0 };
    int chosen = 0;
    drafts = malloc(DRAFTS_MAX * sizeof *drafts);
    if (!drafts)
        return 2;
    n_drafts = 0;
    ui_rows from = { .size = sizeof from, .count = draft_count, .row = draft_row };
    ui_list *page = ui_list_new("write: Enter opens, d deletes", &from, "d", codes);
    if (!page)
        return free(drafts), 2;
    read_drafts(home, account, page);
    ui_list_changed(page, 0);
    if (!n_drafts && !ui_list_has_message(page))
        chosen = 2;
    while (!chosen) {
        int a = ui_list_next(page, -1);
        size_t i = ui_list_cursor(page);
        if (a == UI_FAILED) {
            chosen = -1;
        } else if (a == UI_OPEN || (a == UI_KEY && ui_list_last_key(page) == UI_KEY_RIGHT)) {
            chosen = i ? 1 : 2;
            if (i)
                strcpy(name, drafts[i - 1].name);
        } else if (a == UI_KEY && ui_list_last_key(page) == 'd' && i) {
            ui_list_choose(page, 1, "delete this draft for good? (y/N)", "yn");
        } else if (a == UI_ANSWER && !ui_list_answer(page)->cancelled && ui_list_answer(page)->choice == 'y' && i) {
            char path[STORE_PATH];
            drafts_path(home, account, drafts[i - 1].name, path, sizeof path);
            if (!drafts_remove(path))
                ui_list_message(page, strerror(errno));
            read_drafts(home, account, page);
            ui_list_changed(page, UI_KEEP);
        } else if (a == UI_QUIT || (a == UI_KEY && ui_list_last_key(page) == UI_KEY_LEFT)) {
            break;
        }
    }
    int e = errno;
    free(drafts);
    ui_list_free(page);
    errno = e;
    return chosen;
}
