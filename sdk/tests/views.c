// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// views <file> [end]: the file's lines as a list (view/view.h). Enter shows the file in the pager over it (there, `J` starts
// it again), `e` opens the editor over it (Ctrl-O saves), `q` goes back or ends. views.sh runs it; it is also the example of all three.

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "edit/editor.h"
#include "edit/list.h"
#include "edit/pager.h"
#include "view.h"

static const char *name;
static char *text;
static size_t size;
static size_t *line, lines;             // where each starts
static list_t list;
static pager_t pager;
static editor_t editor;

static bool load(void) {
    FILE *f = fopen(name, "rb");
    if (!f)
        return false;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    rewind(f);
    char *t = n < 0 ? NULL : malloc((size_t)n + 1);
    bool ok = t && fread(t, 1, (size_t)n, f) == (size_t)n;
    fclose(f);
    if (!ok)
        return free(t), false;
    free(text);
    free(line);
    text = t;
    size = (size_t)n;
    text[size] = '\0';
    lines = 0;
    for (size_t i = 0; i < size; i++)
        lines += text[i] == '\n' || i == size - 1;      // the last one may have no end
    line = malloc((lines + 1) * sizeof *line);
    if (!line)
        return false;
    size_t k = 0;
    line[k++] = 0;
    for (size_t i = 0; i < size; i++)
        if (text[i] == '\n')
            line[k++] = i + 1;
    line[lines] = size && text[size - 1] != '\n' ? size + 1 : size;
    return true;
}

static size_t count(void *ctx) {
    (void)ctx;
    return lines;
}

// Asked for each row shown, and for each a search looks at: it has to be quick.
static void row(void *ctx, size_t i, char *out, size_t cap, size_t cols) {
    (void)ctx, (void)cols;
    snprintf(out, cap, "%.*s", (int)(line[i + 1] - line[i] - 1), text + line[i]);
}

static unsigned attr(void *ctx, size_t i) {
    (void)ctx;
    return i % 3 == 1 ? LIST_BOLD : 0;
}

static int page(void) {
again:;
    pager_source_t src = { .read = pager_read_mem, .ctx = text, .size = size };
    int key = 0;
    if (!pager_init(&pager, name, src, 0))
        return 0;
    while ((key = view_key(pager_screen(&pager), pager_busy(&pager) ? 0 : -1)) != VIEW_FAILED) {
        if (key == KEY_RESIZED)
            pager_resize(&pager, view_rows(), view_cols());
        else if (key == KEYS_NONE)
            pager_step(&pager, view_now_us());
        else if (key == 'J' || pager_key(&pager, key) == PAGER_QUIT)
            break;
    }
    pager_free(&pager);
    if (key == 'J')                     // as a mail reader goes on to the next message
        goto again;
    return key;
}

// To a new file, which then takes the place of the old one: a full card loses nothing.
static bool save(void) {
    static char part[1024], new[256];
    if (snprintf(new, sizeof new, "%s.new", name) >= (int)sizeof new)
        return false;
    FILE *f = fopen(new, "wb");
    if (!f)
        return false;
    size_t at = 0, n;
    bool ok = true;
    while (ok && (n = editor_export(&editor, &at, part, sizeof part)) > 0)
        ok = fwrite(part, 1, n, f) == n;
    ok = !fclose(f) && ok && !rename(new, name);
    if (!ok)
        remove(new);
    return ok;
}

static int edit(void) {
    int key = 0;
    size_t most = size + 20000 < EDITOR_MAX_TEXT ? size + 20000 : EDITOR_MAX_TEXT;
    char *to = editor_open(&editor, name, size, most, true);
    if (!to) {
        editor_free(&editor);
        list_message(&list, size > most ? "too large to edit" : "not enough memory");
        return 0;
    }
    memcpy(to, text, size);
    editor_opened(&editor);
    while ((key = view_key(editor_screen(&editor), -1)) != VIEW_FAILED) {
        if (key == KEY_RESIZED) {
            editor_resize(&editor, view_rows(), view_cols());
        } else if (key != KEYS_NONE) {
            editor_action_t a = editor_key(&editor, key);
            if (a == EDITOR_QUIT)
                break;
            if (a == EDITOR_SAVE) {
                bool ok = save();
                editor_saved(&editor, ok, ok ? "saved" : "not saved");
            }
        }
    }
    editor_free(&editor);
    if (!load())
        return errno = ENOMEM, VIEW_FAILED;
    list_changed(&list, LIST_KEEP);
    return key;
}

int main(int argc, char **argv) {
    if (argc > 2)                       // anything behind the file: Ctrl-C ends the program
        view_ctrl_c_ends();
    name = argc > 1 ? argv[1] : "";
    if (!load())
        return perror(name), 1;
    list_source_t src = { .count = count, .row = row, .attr = attr };
    list_init(&list, name, src, "e");
    if (view_open() < 0)
        return perror("screen"), 1;
    int key;
    while ((key = view_key(list_screen(&list), list_busy(&list) ? 0 : -1)) != VIEW_FAILED) {
        if (key == KEY_RESIZED) {
            list_resize(&list, view_rows(), view_cols());
            continue;
        }
        if (key == KEYS_NONE) {
            list_step(&list, view_now_us());
            continue;
        }
        list_action_t a = list_key(&list, key);
        if (a == LIST_QUIT)
            break;
        if ((a == LIST_OPEN ? page() : a == LIST_KEY ? edit() : 0) == VIEW_FAILED)
            break;
    }
    view_close();
    return key == VIEW_FAILED ? perror("screen"), 1 : 0;
}
