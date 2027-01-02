// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "pkg/pkgrecipe.h"

#include <string.h>

#include "shell/byname.h"
#include "shell/glob.h"

static const char *const keys[RECIPE_KEYS] = {"name", "version", "about", "needs", "board", "files", "not", "bin",
                                              "build-needs", "tree", "source", "source-with"};
#define LICENCES "sdk/out/card/licences"

// The next word of `key`'s value, copied: *at is 0 at first. False at the end. pkgrecipe_read() saw that they fit.
static bool next_word(const pkgrecipe_t *r, pkgrecipe_key_t key, size_t *at, char out[PKG_PATH_MAX + 1]) {
    const char *s = r->value[key];
    size_t len = r->len[key];
    while (*at < len && s[*at] == ' ')
        ++*at;
    size_t n = 0;
    for (; *at < len && s[*at] != ' '; ++*at)
        if (n < PKG_PATH_MAX)
            out[n++] = s[*at];
    out[n] = '\0';
    return n > 0;
}

static const char *check_words(const pkgrecipe_t *r, pkgrecipe_key_t key, unsigned *words) {
    char word[PKG_PATH_MAX + 1];
    for (size_t at = 0, end = 0; next_word(r, key, &at, word); end = at) {
        if (at - end > PKG_PATH_MAX)
            return "a path too long";
        if (++*words > PKGRECIPE_WORDS)
            return "too many patterns";
        if (strchr(word, '[') || (key == RECIPE_NOT && glob_has_wildcard(word)))
            return key == RECIPE_NOT ? "'not' takes names, without wildcards" : "a pattern has only '*' and '?'";
    }
    return NULL;
}

static const char *read_line(pkgrecipe_t *r, const char *s, size_t n) {
    const char *colon = memchr(s, ':', n);
    size_t k = colon ? (size_t)(colon - s) : 0;
    unsigned key = 0;
    while (key < RECIPE_KEYS && (strlen(keys[key]) != k || memcmp(keys[key], s, k) != 0))
        key++;
    if (k == 3 && !memcmp(s, "lib", 3))
        return "a shared library is made by a build on a computer: pack it there";
    if (k == 7 && !memcmp(s, "include", 7))
        return "only a build on a computer has this line: headers in the directory include/ are taken without it";
    if (k == 7 && !memcmp(s, "sys-man", 7))
        return "SOS's own manual is packed on a computer, from its source";
    if (key == RECIPE_KEYS || n < k + 2 || s[k + 1] != ' ')
        return "unknown line";
    if (r->value[key])
        return "a key given twice";
    size_t blank = k + 2;
    while (blank < n && s[blank] == ' ')
        blank++;
    if (blank == n)
        return "nothing behind the key";
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)s[i] < ' ' || s[i] == 0x7f)
            return "control character";
    r->value[key] = s + k + 2;
    r->len[key] = n - k - 2;
    return NULL;
}

// "<name to type> <file>", one to four times: where a computer's build puts the file is of no use here.
static const char *read_program(pkgrecipe_t *r) {
    char word[PKG_PATH_MAX + 1];
    size_t at = 0;
    while (next_word(r, RECIPE_BIN, &at, word)) {
        if (r->programs == PKGRECIPE_PROGRAMS)
            return "bin: more than five programs";
        if (strlen(word) >= sizeof(r->program[0]) || !byname_name_ok(word))
            return "bin: not a name that can be typed";
        bool twice = false;
        for (unsigned i = 0; i < r->programs; i++)
            twice |= !strcmp(r->program[i], word);
        if (twice)
            return "bin: the same name twice";
        strcpy(r->program[r->programs++], word);
        if (!next_word(r, RECIPE_BIN, &at, word))
            return "bin: not a name and a file";
    }
    return NULL;
}

size_t pkgrecipe_head(const pkgrecipe_t *r, char *out) {
    size_t n = 0;
    for (unsigned key = 0; key < RECIPE_OWN; key++) {
        size_t k = strlen(keys[key]);
        if (!r->value[key] || n + k + r->len[key] + 3 > PKGRECIPE_HEAD)
            continue;                               // too long: pkgrecipe_read() has refused it
        memcpy(out + n, keys[key], k);
        memcpy(out + n + k, ": ", 2);
        memcpy(out + n + k + 2, r->value[key], r->len[key]);
        n += k + 2 + r->len[key];
        out[n++] = '\n';
    }
    return n;
}

const char *pkgrecipe_read(const char *text, size_t len, pkgrecipe_t *r, unsigned *line) {
    memset(r, 0, sizeof(*r));
    *line = 0;
    if (len > PKGRECIPE_MAX)
        return "too long";
    for (size_t at = 0; at < len;) {
        const char *nl = memchr(text + at, '\n', len - at);
        size_t n = nl ? (size_t)(nl - (text + at)) : len - at;
        ++*line;
        const char *why = read_line(r, text + at, n);
        if (why)
            return why;
        at += n + (nl != NULL);
    }
    *line = 0;
    if (!r->value[RECIPE_NAME] || !r->value[RECIPE_VERSION])
        return "no name or no version";
    size_t own = 0;
    for (unsigned key = 0; key < RECIPE_OWN; key++)
        own += r->value[key] ? strlen(keys[key]) + r->len[key] + 3 : 0;
    if (own > sizeof(r->head))
        return "about or needs is too long";
    unsigned at_line, words = 0;                    // at_line: of r->head, which nobody has
    const char *why = pkg_read_head(r->head, pkgrecipe_head(r, r->head), &r->pkg, &at_line);
    if (!why && pkg_name_library(r->pkg.name))      // a recipe has no line for a library: what it makes could never be installed
        why = "a name with 'lib' in front is for a package with a shared library";
    if (!why && r->len[RECIPE_VERSION] >= sizeof(r->version))
        why = "bad version";
    if (!why)
        why = check_words(r, RECIPE_FILES, &words);
    if (!why)
        why = check_words(r, RECIPE_NOT, &words);
    if (!why)
        why = read_program(r);
    if (!why && r->value[RECIPE_BUILD_NEEDS] &&
        pkg_needs_read(r->value[RECIPE_BUILD_NEEDS], r->len[RECIPE_BUILD_NEEDS], r->pkg.name, r->build, &r->build_n))
        why = "bad build-needs";
    if (why)
        return why;
    memcpy(r->version, r->value[RECIPE_VERSION], r->len[RECIPE_VERSION]);
    if (r->value[RECIPE_TREE]) {
        r->licences = r->len[RECIPE_TREE] == strlen(LICENCES) && !memcmp(r->value[RECIPE_TREE], LICENCES, strlen(LICENCES));
        if (!r->licences)
            return "its tree is made by a build on a computer: pack it there";
    }
    return NULL;
}

// Component by component, so that a '*' never passes a '/'.
static bool path_match(char *pattern, const char *rel) {
    char name[PKG_PATH_MAX + 1];
    for (;;) {
        size_t p = strcspn(pattern, "/"), n = strcspn(rel, "/");
        bool more = pattern[p] == '/';
        if (more != (rel[n] == '/') || n > PKG_PATH_MAX)
            return false;
        pattern[p] = '\0';
        memcpy(name, rel, n);
        name[n] = '\0';
        if (!glob_match(pattern, name))
            return false;
        if (!more)
            return true;
        pattern += p + 1;
        rel += n + 1;
    }
}

static bool below(const char *rel, const char *dir) {       // right in it
    size_t n = strlen(dir);
    return !strncmp(rel, dir, n) && rel[n] && rel[n] != '.' && !strchr(rel + n, '/');
}

static bool a_header(const char *rel) {      // at any depth, and nothing hidden
    return !strncmp(rel, "include/", 8) && rel[8] && rel[8] != '.' && !strstr(rel, "/.");
}

pkgrecipe_take_t pkgrecipe_takes(pkgrecipe_t *r, const char *rel) {
    char word[PKG_PATH_MAX + 1];
    bool listed = false, not = false;
    unsigned w = 0;
    for (size_t at = 0; next_word(r, RECIPE_FILES, &at, word); w++)
        if (path_match(word, rel)) {
            listed = true;
            r->met[w / 32] |= 1u << (w % 32);
        }
    for (size_t at = 0; next_word(r, RECIPE_NOT, &at, word); w++)
        if (!strcmp(word, rel)) {
            not = true;
            r->met[w / 32] |= 1u << (w % 32);
        }
    if (listed)
        return not ? RECIPE_LEFT : RECIPE_APP;
    return below(rel, "bin/") || below(rel, "tab/") || below(rel, "man/") || a_header(rel) ? RECIPE_PLACE : RECIPE_LEFT;
}

bool pkgrecipe_unmet(const pkgrecipe_t *r, char *out) {
    static const pkgrecipe_key_t both[] = {RECIPE_FILES, RECIPE_NOT};
    unsigned w = 0;
    for (unsigned i = 0; i < 2; i++)
        for (size_t at = 0; next_word(r, both[i], &at, out); w++)
            if (!(r->met[w / 32] >> (w % 32) & 1))
                return true;
    return false;
}
