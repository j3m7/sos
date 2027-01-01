// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// ui <file> [end]: the file's lines as a list (view/libscreen.h). Enter shows the file in the pager over it (there, `J` starts it
// again), `e` opens the editor over it (Ctrl-O saves), `q` goes back or ends. views.sh runs it; it is also the example of all three.

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "libscreen.h"

static const char *name;
static char *text;
static size_t size;
static size_t *line, lines;             // where each starts
static ui_list *list;
static ui_edit *editor;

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
    return i % 3 == 1 ? UI_BOLD : 0;
}

static int page(void) {
    ui_text all = { .size = sizeof all, .length = size, .ctx = text };
    int did;
    do {                                // J: as a mail reader goes on to the next message
        ui_pager *p = ui_pager_new(name, &all, "J", NULL);
        if (!p)
            return 0;
        while ((did = ui_pager_next(p, -1)) == UI_NONE)
            ;
        ui_pager_free(p);
    } while (did == UI_KEY);
    return did;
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
    while (ok && (n = ui_edit_read(editor, &at, part, sizeof part)) > 0)
        ok = fwrite(part, 1, n, f) == n;
    ok = !fclose(f) && ok && !rename(new, name);
    if (!ok)
        remove(new);
    return ok;
}

static int edit(void) {
    char *to;
    editor = ui_edit_new(name, size, size + 20000, &to);
    if (!editor) {
        ui_list_message(list, errno == EFBIG ? "too large to edit" : "not enough memory");
        return 0;
    }
    memcpy(to, text, size);
    ui_edit_start(editor);
    int did;
    while ((did = ui_edit_next(editor, -1)) != UI_FAILED && did != UI_QUIT)
        if (did == UI_SAVE) {
            bool ok = save();
            ui_edit_saved(editor, ok, ok ? "saved" : "not saved");
        }
    ui_edit_free(editor);
    if (!load())
        return errno = ENOMEM, UI_FAILED;
    ui_list_changed(list, UI_KEEP);
    return did;
}

int main(int argc, char **argv) {
    if (argc > 2)                       // anything behind the file: Ctrl-C ends the program
        ui_ctrl_c_ends();
    name = argc > 1 ? argv[1] : "";
    if (!load())
        return perror(name), 1;
    ui_rows rows = { .size = sizeof rows, .count = count, .row = row, .attr = attr };
    list = ui_list_new(name, &rows, "eh", NULL);
    if (!list)
        return perror("list"), 1;
    if (ui_open() < 0)
        return perror("screen"), 1;
    static const char *const help[] = { "Enter shows the file", "e edits it", "q leaves" };
    int a;
    while ((a = ui_list_next(list, -1)) != UI_FAILED && a != UI_QUIT)
        if ((a == UI_OPEN ? page() : a != UI_KEY ? 0 : ui_list_last_key(list) == 'e' ? edit() : ui_page("help", help, 3)) == UI_FAILED) {
            a = UI_FAILED;
            break;
        }
    ui_close();
    return a == UI_FAILED ? perror("screen"), 1 : 0;
}
