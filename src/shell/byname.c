// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Running a script by its name: the name rules, the search and the first line (byname.h).

#include "shell/byname.h"

#include <stdio.h>
#include <string.h>

bool byname_name_ok(const char *word) {
    if (!word || !*word || *word == '-' || *word == '.')
        return false;
    size_t n = 0;
    for (const char *p = word; *p; p++, n++) {
        char c = *p;
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                  c == '-' || c == '_' || c == '.';
        if (!ok)
            return false;
    }
    return n <= BYNAME_NAME_MAX;
}

bool byname_is_sos_only(const char *name) {
    static const char *const names[] = {
        // They ask for a password, a passphrase or a key, or keep one.
        "login", "passwd", "rootsecret", "scp", "sd", "secret", "setup", "sftp", "sign", "signkey", "ssh", "ssh-keygen", "su", "sudo", "wg", "wifi",
        // They say who may do what, and what is trusted or installed.
        "bootkey", "chmod", "chown", "config", "group", "key", "native", "pin", "pkg", "secure", "shred", "tls", "update", "user", "verify",
        // They say what a name means and whose the shell is, or run a file of commands.
        "attach", "exit", "help", "id", "logout", "sh", "which", "who", "whoami",
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(*names); i++)
        if (!strcmp(name, names[i]))
            return true;
    return false;
}

bool byname_prefix_ok(const char *prefix) {
    if (!prefix || !*prefix)
        return prefix != NULL;
    if (*prefix == '-' || *prefix == '.')
        return false;
    size_t n = 0;
    for (const char *p = prefix; *p; p++, n++) {
        char c = *p;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '-' || c == '_' || c == '.'))
            return false;
    }
    return n <= BYNAME_NAME_MAX;
}

static size_t blanks(const char *s, size_t i, size_t n) {
    while (i < n && (s[i] == ' ' || s[i] == '\t'))
        i++;
    return i;
}

// `lua`'s options in s[0..n), the first line after the interpreter's path, blanks around each: true
// with *o filled (zeroed when there are none). A NUL in it is refused: the words would end there.
static bool line_opts(const char *s, size_t n, script_opts_t *o) {
    char text[BYNAME_HEAD_MAX + 1];
    char *v[4];                                 // -p or -s, -m <size>, -f: no more
    int count = 0, at = 0;
    if (n >= sizeof(text) || memchr(s, '\0', n))
        return false;
    memcpy(text, s, n);
    text[n] = '\0';
    for (size_t i = blanks(text, 0, n); i < n; i = blanks(text, i, n)) {
        if (count == (int)(sizeof(v) / sizeof(v[0])))
            return false;
        v[count++] = text + i;
        while (i < n && text[i] != ' ' && text[i] != '\t')
            i++;
        if (i < n)
            text[i++] = '\0';
    }
    return !script_opts_take(count, v, &at, o) && at == count;
}

byname_kind_t byname_first_line(const char *head, size_t n, script_opts_t *opts, char *shown,
                                size_t size) {
    script_opts_t o = {0};
    if (opts)
        *opts = o;
    if (shown && size)
        shown[0] = '\0';
    const size_t magic = sizeof(BYNAME_ELF_MAGIC) - 1;
    if (n >= magic && (!memcmp(head, BYNAME_ELF_MAGIC, magic) || !memcmp(head, BYNAME_OLD_MAGIC, magic)))
        return BYNAME_NATIVE;
    if (n < 2 || head[0] != '#' || head[1] != '!')
        return BYNAME_SH;
    size_t from = blanks(head, 2, n);
    const size_t len = sizeof(BYNAME_LUA_PATH) - 1;
    if (n - from >= len && !memcmp(head + from, BYNAME_LUA_PATH, len)) {
        size_t at = from + len, end = at;
        while (end < n && head[end] != '\n')
            end++;
        bool whole = end < n || n < BYNAME_READ_MAX;    // LF, or the file's end; a full read may go on
        if (end > at && head[end - 1] == '\r')
            end--;
        bool apart = at == end || head[at] == ' ' || head[at] == '\t';
        if (whole && apart && line_opts(head + at, end - at, &o)) {
            if (opts)
                *opts = o;
            return BYNAME_LUA;
        }
    }
    if (shown && size) {
        size_t k = 0;
        for (size_t i = from; i < n && k < BYNAME_SHOW_MAX && k + 1 < size; i++, k++) {
            unsigned char c = (unsigned char)head[i];
            if (c == '\n' || c == '\r')
                break;
            shown[k] = c >= 0x20 && c < 0x7f ? (char)c : '?';
        }
        shown[k] = '\0';
    }
    return BYNAME_REFUSED;
}

// The file at `path`, by its first bytes: its kind. BYNAME_REFUSED with *why (the file system's
// reason it can't be read) or, with *why NULL, `shown` the interpreter's line (byname_first_line()).
static byname_kind_t kind_of(const byname_card_t *card, void *ctx, const char *path,
                             script_opts_t *opts, char *shown, size_t ssize, const char **why) {
    char head[BYNAME_READ_MAX];
    *why = "can't be read";
    int n = card->head(ctx, path, head, sizeof(head), why);
    if (n < 0) {
        if (ssize)
            shown[0] = '\0';
        return BYNAME_REFUSED;
    }
    *why = NULL;
    return byname_first_line(head, (size_t)n, opts, shown, ssize);
}

// What the file at `path` is, by its first line: its kind, or BYNAME_REFUSED with the reason in
// `msg` (unreadable, another interpreter, words given to a shell script).
static byname_kind_t classify(const char *word, int nwords, const byname_card_t *card, void *ctx,
                              const char *path, script_opts_t *opts, char *msg,
                              size_t msize) {
    char shown[BYNAME_SHOW_MAX + 1];
    const char *why;
    byname_kind_t kind = kind_of(card, ctx, path, opts, shown, sizeof(shown), &why);
    if (why) {
        snprintf(msg, msize, "%.32s: %s", word, why);
        return BYNAME_REFUSED;
    }
    if (kind == BYNAME_REFUSED)
        snprintf(msg, msize, "%.32s: unknown interpreter '%s' (#!" BYNAME_LUA_PATH " " SCRIPT_OPTS_USE
                 " runs Lua)",
                 word, shown);
    else if (kind == BYNAME_SH && nwords > 0) {
        snprintf(msg, msize, "%.32s: a shell script takes no words", word);
        kind = BYNAME_REFUSED;
    }
    return kind;
}

// Where the file `word` names is, in `path`: true; false if there is none. `*long_path` says a
// word with '/' that doesn't fit.
static bool locate(const char *word, const char *user, const byname_card_t *card, void *ctx,
                   char *path, size_t psize, bool *long_path) {
    *long_path = false;
    path[0] = '\0';
    if (strchr(word, '/')) {
        if (!card->resolve(ctx, word, path, psize)) {
            path[0] = '\0';
            *long_path = true;
            return false;
        }
        if (!card->is_file(ctx, path)) {
            path[0] = '\0';
            return false;
        }
        return true;
    }
    if (!byname_name_ok(word))
        return false;
    bool home = user && *user;                  // a user's own bin first; root's shell has none
    for (int i = home ? 0 : 1; i < 2; i++) {
        int n = i == 0
            ? snprintf(path, psize, BYNAME_HOME_DIR "/%s/" BYNAME_USER_BIN "/%s", user, word)
            : snprintf(path, psize, BYNAME_SYSTEM_DIR "/%s", word);
        if (n >= 0 && (size_t)n < psize && card->is_file(ctx, path))
            return true;
    }
    path[0] = '\0';
    return false;
}

byname_kind_t byname_find(const char *word, const char *user, int nwords, const byname_card_t *card,
                          void *ctx, char *path, size_t psize, script_opts_t *opts, char *msg,
                          size_t msize) {
    if (!word || !card || !path || !psize || !msg || !msize)
        return BYNAME_NOT;
    path[0] = msg[0] = '\0';
    if (opts)
        *opts = (script_opts_t){0};
    bool long_path;
    if (!locate(word, user, card, ctx, path, psize, &long_path)) {
        if (long_path) {
            snprintf(msg, msize, "%.32s: path too long", word);
            return BYNAME_REFUSED;
        }
        return BYNAME_NOT;
    }
    size_t len = strlen(word);              // (no path.c: this file's harnesses don't link it)
    if (word[len - 1] == '/' || (len > 1 && !strcmp(word + len - 2, "/."))) {    // `./script/`
        snprintf(msg, msize, "%.32s: not a directory", word);
        return BYNAME_REFUSED;
    }
    return classify(word, nwords, card, ctx, path, opts, msg, msize);
}

bool byname_which(const char *word, const char *user, const byname_card_t *card, void *ctx,
                  char *out, size_t size) {
    if (!out || !size)
        return false;
    snprintf(out, size, "not found");
    if (!word || !card)
        return false;
    char path[BYNAME_PATH_MAX], shown[BYNAME_SHOW_MAX + 1];
    bool long_path;
    if (!locate(word, user, card, ctx, path, sizeof(path), &long_path)) {
        if (long_path)
            snprintf(out, size, "path too long");
        return false;
    }
    const char *why;
    byname_kind_t kind = kind_of(card, ctx, path, NULL, shown, sizeof(shown), &why);
    if (why)
        snprintf(out, size, "%s (can't be read: %s)", path, why);
    else if (kind == BYNAME_REFUSED)
        snprintf(out, size, "%s (unknown interpreter '%s')", path, shown);
    else {
        // A run's order. A script: the gate first (start_job()), then the execute mark, for the credential it runs as.
        // A native program: the mark first, as its gate asks about the open file (native's start()).
        const bool marked = !card->may_exec || card->may_exec(ctx, path, kind);
        const char *no = !byname_is_app(kind) || !card->gate || (kind == BYNAME_NATIVE && !marked)
                             ? NULL : card->gate(ctx, kind, path);
        if (no)
            snprintf(out, size, "%s (%s, not allowed: %s)", path, byname_runner(kind), no);
        else if (!marked)
            snprintf(out, size, "%s (not marked to run)", path);
        else
            snprintf(out, size, "%s (%s)", path, byname_runner(kind));
    }
    return true;
}

// The path of `name` in directory `dir` (0: the user's bin, 1: the system's), or of the directory
// itself for a NULL name.
static bool dir_path(int dir, const char *user, const char *name, char *path, size_t size) {
    int n = dir == 0 ? snprintf(path, size, BYNAME_HOME_DIR "/%s/" BYNAME_USER_BIN "%s%s", user,
                                name ? "/" : "", name ? name : "")
                     : snprintf(path, size, BYNAME_SYSTEM_DIR "%s%s", name ? "/" : "",
                                name ? name : "");
    return n >= 0 && (size_t)n < size;
}

// Sort `n` names (rows of the scratch's) by their bytes: n is BYNAME_TAB_MAX at most.
static void sort_names(char (*names)[BYNAME_NAME_MAX + 1], size_t n) {
    for (size_t i = 1; i < n; i++) {
        char tmp[BYNAME_NAME_MAX + 1];
        memcpy(tmp, names[i], sizeof(tmp));
        size_t j = i;
        for (; j > 0 && strcmp(names[j - 1], tmp) > 0; j--)
            memcpy(names[j], names[j - 1], sizeof(tmp));
        memcpy(names[j], tmp, sizeof(tmp));
    }
}

size_t byname_names(const char *prefix, size_t limit, const char *user, const byname_card_t *card,
                    void *ctx, byname_scratch_t *s, byname_name_fn fn, void *arg, bool *more) {
    bool dummy;
    if (!more)
        more = &dummy;
    *more = false;
    if (!card || !card->list || !s || !fn)
        return 0;
    if (!prefix)
        prefix = "";
    if (!byname_prefix_ok(prefix))
        return 0;
    size_t plen = strlen(prefix);
    bool home = user && *user;
    size_t budget = limit ? limit : (size_t)-1;     // names still to look at, both directories
    size_t given = 0;
    bool asked[2] = {false, false}, shut[2] = {false, false};      // the gates: Lua's, native programs'
    for (int dir = home ? 0 : 1; dir < 2; dir++) {
        if (!dir_path(dir, user, NULL, s->path, sizeof(s->path)))
            continue;
        bool cut = false;
        size_t room = budget < BYNAME_TAB_MAX ? budget : BYNAME_TAB_MAX;
        size_t n = card->list(ctx, s->path, prefix, plen, s->name, room, &cut);
        if (n > room)
            n = room;
        budget -= n;
        *more |= cut;
        sort_names(s->name, n);
        for (size_t i = 0; i < n; i++) {
            const char *name = s->name[i];
            if (!byname_name_ok(name))
                continue;
            // The user's bin hides the system's: the lookup stops at its first regular file.
            if (dir == 1 && home) {
                if (dir_path(0, user, name, s->path, sizeof(s->path)) &&
                    card->is_file(ctx, s->path))
                    continue;
            }
            if (!dir_path(dir, user, name, s->path, sizeof(s->path)))
                continue;
            char shown[1];
            const char *why;
            byname_kind_t kind = kind_of(card, ctx, s->path, NULL, shown, sizeof(shown), &why);
            if (why || kind == BYNAME_REFUSED)
                continue;
            if (byname_is_app(kind)) {
                const int g = kind == BYNAME_NATIVE;
                if (!asked[g] && card->gate) {
                    shut[g] = card->gate(ctx, kind, NULL) != NULL;
                    asked[g] = true;
                }
                if (shut[g] && !(g && dir == 1))
                    continue;
            }
            // Execute is asked for the credential the run will use: a Lua script's is not the starter's
            // (root's runs as "nobody").
            if (card->may_exec && !card->may_exec(ctx, s->path, kind))
                continue;
            if (kind == BYNAME_NATIVE && shut[1] && card->gate(ctx, kind, s->path))    // closed, but this one may be installed
                continue;
            fn(name, kind, arg);
            given++;
        }
    }
    return given;
}
