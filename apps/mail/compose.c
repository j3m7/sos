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
#include "edit/editor.h"
#include "edit/list.h"
#include "store.h"
#include "view.h"

#define IDLE_MS   1000                  // without a key: then it is saved
#define LATEST_US 10000000u             // or at the latest
#define ROOM      (64u << 10)           // for what is written

static editor_t editor;
static struct stat known;               // the file as it was read or saved last

static bool changed(const char *path) {
    struct stat now;
    return stat(path, &now) < 0 || now.st_size != known.st_size || now.st_mtim.tv_sec != known.st_mtim.tv_sec ||
           now.st_mtim.tv_nsec != known.st_mtim.tv_nsec;
}

static bool save(const char *path, bool over) {
    if (!over && changed(path))
        return errno = EBUSY, false;
    size_t n = editor_saved_len(&editor), at = 0, done = 0, k;
    char *all = malloc(n + 2);
    if (!all)
        return errno = ENOMEM, false;
    while ((k = editor_export(&editor, &at, all + done, n + 2 - done)) > 0)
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
    editor_saved(&editor, ok, ok ? "saved" : not_saved(errno));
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
    size_t n = (size_t)st.st_size, got = 0, most = n + ROOM < EDITOR_MAX_TEXT ? n + ROOM : EDITOR_MAX_TEXT;
    char *to = st.st_size >= 0 && n <= EDITOR_MAX_TEXT ? editor_open(&editor, name, n, most, true) : NULL;
    if (!to) {
        close(fd);
        return n > EDITOR_MAX_TEXT ? "it is too large for the editor" : "not enough memory";
    }
    ssize_t k = 0;
    while (got < n && (k = read(fd, to + got, n - got)) > 0)
        got += (size_t)k;
    close(fd);
    if (got < n)
        return k < 0 ? strerror(errno) : "it changed just now";
    size_t at = start_of(to, n);
    editor_opened(&editor);
    editor_goto(&editor, editor_crlf(&editor) ? 0 : at);
    return NULL;
}

compose_t compose_edit(const char *path, const char *name, const char *note, const char **why) {
    bool touched = false, tried = false;        // tried: it can't be saved, and no key came since
    uint64_t since = 0;                         // the first change that isn't saved; 0: none
    compose_t end = COMPOSE_LEFT;
    memset(&editor, 0, sizeof editor);
    *why = open_editor(path, name);
    if (*why)
        return editor_free(&editor), COMPOSE_REFUSED;
    editor_message(&editor, note);
    view_ctrl_c_in_turn(true);
    for (;;) {
        int key = view_key(editor_screen(&editor), since && !tried ? IDLE_MS : -1);
        if (key == VIEW_FAILED) {
            int e = errno;
            if (since)
                save(path, false);
            errno = e;
            end = COMPOSE_FAILED;
            break;
        }
        bool prompt = editor_asking(&editor);
        if (key == KEY_RESIZED) {
            editor_resize(&editor, view_rows(), view_cols());
        } else if (key != KEYS_NONE) {
            tried = false;
            // Leaving saves too; only if that fails the editor asks whether to leave without.
            if ((key == 17 || key == 24) && !prompt && editor_modified(&editor) && !editor_leaving(&editor) && save_and_say(path, false))
                since = 0;
            editor_action_t a = editor_key(&editor, key);
            if (a == EDITOR_QUIT) {
                end = editor_modified(&editor) ? COMPOSE_DROPPED : changed(path) ? COMPOSE_CHANGED : COMPOSE_LEFT;
                break;
            }
            if (a == EDITOR_SAVE) {
                save_and_say(path, true);
                since = 0;
            }
        }
        touched = touched || editor_modified(&editor);
        if (!editor_modified(&editor)) {
            since = 0;
            continue;
        }
        if (!since)
            since = view_now_us();
        if (tried || (key != KEYS_NONE && view_now_us() - since < LATEST_US))
            continue;
        if (save(path, false)) {                     // without a word: a message or a question may be on the screen
            editor_saved_quietly(&editor);
            since = 0;
        } else {
            int e = errno;
            tried = true;
            since = view_now_us();              // not again at every key
            if (!prompt)
                editor_message(&editor, not_saved(e));
        }
    }
    int e = errno;
    view_ctrl_c_in_turn(false);
    editor_free(&editor);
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

static void read_drafts(const char *home, const char *account, list_t *page) {
    n_drafts = drafts_list(home, account, drafts, DRAFTS_MAX);
    if (n_drafts < 0) {
        n_drafts = 0;
        list_message(page, strerror(errno));
    }
}

int compose_choose(const char *home, const char *account, char name[DRAFTS_NAME]) {
    static list_t page;
    static const int codes[] = { KEY_RIGHT, KEY_LEFT, 0 };
    int chosen = 0;
    drafts = malloc(DRAFTS_MAX * sizeof *drafts);
    if (!drafts)
        return 2;
    n_drafts = 0;
    list_init(&page, "write: Enter opens, d deletes", (list_source_t){ .count = draft_count, .row = draft_row }, "d");
    list_bind(&page, codes);
    read_drafts(home, account, &page);
    list_changed(&page, 0);
    if (!n_drafts && !list_has_message(&page))
        chosen = 2;
    while (!chosen) {
        int key = view_key(list_screen(&page), list_busy(&page) ? 0 : -1);
        size_t i = list_cursor(&page);
        if (key == VIEW_FAILED) {
            chosen = -1;
        } else if (key == KEY_RESIZED) {
            list_resize(&page, view_rows(), view_cols());
        } else if (key == KEYS_NONE) {
            list_step(&page, view_now_us());
        } else {
            list_action_t a = list_key(&page, key);
            if (a == LIST_OPEN || (a == LIST_KEY && list_last_key(&page) == KEY_RIGHT)) {
                chosen = i ? 1 : 2;
                if (i)
                    strcpy(name, drafts[i - 1].name);
            } else if (a == LIST_KEY && list_last_key(&page) == 'd' && i) {
                list_choose(&page, 1, "delete this draft for good? (y/N)", "yn");
            } else if (a == LIST_ANSWER && !list_answer(&page)->cancelled && list_answer(&page)->choice == 'y' && i) {
                char path[STORE_PATH];
                drafts_path(home, account, drafts[i - 1].name, path, sizeof path);
                if (!drafts_remove(path))
                    list_message(&page, strerror(errno));
                read_drafts(home, account, &page);
                list_changed(&page, LIST_KEEP);
            } else if (a == LIST_QUIT || (a == LIST_KEY && list_last_key(&page) == KEY_LEFT)) {
                break;
            }
        }
    }
    int e = errno;
    free(drafts);
    errno = e;
    return chosen;
}
