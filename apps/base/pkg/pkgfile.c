// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "pkg/pkgfile.h"

#include <stdio.h>
#include <string.h>

#include "man_topic.h"
#include "shell/byname.h"

// --- names and versions ------------------------------------------------------------------------

static bool name_n_ok(const char *s, size_t n) {
    if (n == 0 || n > PKG_NAME_MAX || s[0] < 'a' || s[0] > 'z')
        return false;
    for (size_t i = 1; i < n; i++)
        if (!((s[i] >= 'a' && s[i] <= 'z') || (s[i] >= '0' && s[i] <= '9') || s[i] == '-'))
            return false;
    return true;
}

bool pkg_name_ok(const char *name) {
    return name_n_ok(name, strlen(name));
}

bool pkg_name_library(const char *name) {
    return !strncmp(name, "lib", 3);
}

bool pkg_version_read(const char *s, size_t n, pkg_version_t *v) {
    pkg_version_t got = {{0}};
    size_t i = 0;
    for (unsigned part = 0; part < 3; part++) {
        size_t from = i;
        uint32_t x = 0;
        for (; i < n && s[i] >= '0' && s[i] <= '9'; i++) {
            x = x * 10 + (uint32_t)(s[i] - '0');
            if (x > UINT16_MAX)
                return false;
        }
        if (i == from || (s[from] == '0' && i - from > 1))      // one spelling for each number
            return false;
        got.part[part] = (uint16_t)x;
        if (i == n) {
            *v = got;
            return true;
        }
        if (s[i++] != '.')
            return false;
    }
    return false;
}

int pkg_version_cmp(const pkg_version_t *a, const pkg_version_t *b) {
    for (unsigned i = 0; i < 3; i++)
        if (a->part[i] != b->part[i])
            return a->part[i] < b->part[i] ? -1 : 1;
    return 0;
}

const char *pkg_version_text(const pkg_version_t *v, char buf[PKG_VERSION_TEXT]) {
    snprintf(buf, PKG_VERSION_TEXT, "%u.%u.%u", v->part[0], v->part[1], v->part[2]);
    return buf;
}

// --- lines -------------------------------------------------------------------------------------

typedef struct {
    const char *s;
    size_t n;
} span_t;

// The line at *at, without its '\n', and *at moved past it. False at the end.
static bool next_line(const char *text, size_t len, size_t *at, span_t *line) {
    if (*at >= len)
        return false;
    const char *nl = memchr(text + *at, '\n', len - *at);
    size_t end = nl ? (size_t)(nl - text) : len;
    *line = (span_t){text + *at, end - *at};
    *at = end + (nl != NULL);
    return true;
}

// Whether `line` is "<key>: <value>", and its value, which isn't empty.
static bool keyed(span_t line, const char *key, span_t *value) {
    size_t k = strlen(key);
    if (line.n <= k + 2 || memcmp(line.s, key, k) != 0 || line.s[k] != ':' || line.s[k + 1] != ' ')
        return false;
    *value = (span_t){line.s + k + 2, line.n - k - 2};
    return true;
}

static void copy(char *to, span_t s) {              // the caller has checked that it fits
    memcpy(to, s.s, s.n);
    to[s.n] = '\0';
}

// --- needs -------------------------------------------------------------------------------------

// "airfoils >= 1.0.0, tui"
const char *pkg_needs_read(const char *s, size_t n, const char *self, pkg_need_t *needs, uint8_t *count) {
    static const char at_least[] = " >= ";
    span_t v = {s, n};
    *count = 0;
    for (;;) {
        const char *comma = memchr(v.s, ',', v.n);
        span_t one = {v.s, comma ? (size_t)(comma - v.s) : v.n};
        if (*count == PKG_NEEDS_MAX)
            return "too many needs";
        pkg_need_t *need = &needs[*count];
        const char *space = memchr(one.s, ' ', one.n);
        span_t name = {one.s, space ? (size_t)(space - one.s) : one.n};
        if (!name_n_ok(name.s, name.n))
            return "bad needs";
        copy(need->name, name);
        if (space) {
            size_t skip = name.n + sizeof(at_least) - 1;
            if (one.n <= skip || memcmp(space, at_least, sizeof(at_least) - 1) != 0 ||
                !pkg_version_read(one.s + skip, one.n - skip, &need->least))
                return "bad needs";
        }
        if (!strcmp(need->name, self))
            return "needs itself";
        for (unsigned i = 0; i < *count; i++)
            if (!strcmp(needs[i].name, need->name))
                return "a need given twice";
        ++*count;
        if (!comma)
            return NULL;
        if (v.n < one.n + 2 || comma[1] != ' ')
            return "bad needs";
        v = (span_t){comma + 2, v.n - one.n - 2};
    }
}

// --- files -------------------------------------------------------------------------------------

static int hex(char c) {
    if (c >= '0' && c <= '9')
        return c - '0';
    return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

// No component is empty, "." or "..".
static bool plain_path(const char *path) {
    for (const char *c = path;;) {
        size_t n = strcspn(c, "/");
        if (n == 0 || (n == 1 && c[0] == '.') || (n == 2 && c[0] == '.' && c[1] == '.'))
            return false;
        c += n;
        if (!*c)
            return true;
        c++;
    }
}

// "<name>.so.<number>", as the loader of programs takes it: a number without a 0 in front, 31 bytes at most. Or "<name>.so", which the
// compiler reads for -l<name>: a line of text that says which library that is.
static bool library_ok(const char *s) {
    size_t n = 0;
    while ((s[n] >= 'a' && s[n] <= 'z') || (n && ((s[n] >= '0' && s[n] <= '9') || s[n] == '-' || s[n] == '_')))
        n++;
    if (n && !strcmp(s + n, ".so"))
        return n + 3 <= 31;
    if (!n || strncmp(s + n, ".so.", 4) != 0)
        return false;
    const char *number = s + n + 4;
    size_t digits = strspn(number, "0123456789");
    return digits && number[0] != '0' && !number[digits] && n + 4 + digits <= 31;
}

// Below include/: words of letters, digits, '_', '.', '+' and '-', the first no '.' or '-', so that `#include <...>` can name it.
static bool header_ok(const char *s) {
    for (bool first = true; *s; s++) {
        const bool word = (*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') || (*s >= '0' && *s <= '9') || *s == '_';
        if (!word && (first || !strchr("+-./", *s)))
            return false;
        first = *s == '/';
    }
    return true;
}

bool pkg_path_system(const char *path) {
    return !strncmp(path, PKG_SYSTEM_MAN, sizeof(PKG_SYSTEM_MAN) - 1);
}

static const char *path_why(const char *path, const char *name) {
    if (!plain_path(path))
        return "unsafe path";
    if (!strncmp(path, "lib/", 4))
        return library_ok(path + 4) ? NULL : "not a shared library's name";
    if (!strncmp(path, "bin/", 4))
        return byname_name_ok(path + 4) ? NULL : "not a name that can be typed";
    if (!strncmp(path, "tab/", 4))          // what Tab offers after that program's name
        return byname_name_ok(path + 4) ? NULL : "not a name that can be typed";
    if (!strncmp(path, "include/", 8))
        return header_ok(path + 8) ? NULL : "not a header's name";
    const size_t page = !strncmp(path, "man/", 4) ? 4 : pkg_path_system(path) ? sizeof(PKG_SYSTEM_MAN) - 1 : 0;
    if (page) {
        char topic[MAN_TOPIC_MAX + 1];
        return man_topic_of(path + page, topic, sizeof(topic)) ? NULL : "not a manual page's name";
    }
    size_t n = strlen(name);
    if (strncmp(path, "apps/", 5) != 0 || strncmp(path + 5, name, n) != 0 || path[5 + n] != '/')
        return "a file outside the package's places";
    const char *in = path + 5 + n + 1;
    if (!strcmp(in, "PKG") || !strcmp(in, "PKG.sig"))
        return "PKG lists itself";
    return NULL;
}

static const char *read_file(span_t v, pkg_file_t *f) {
    if (v.n < 66 || v.s[64] != ' ')
        return "bad file line";
    for (unsigned i = 0; i < 32; i++) {
        int hi = hex(v.s[2 * i]), lo = hex(v.s[2 * i + 1]);
        if (hi < 0 || lo < 0)
            return "bad file line";
        f->sha256[i] = (uint8_t)(hi << 4 | lo);
    }
    if (v.n - 65 > PKG_PATH_MAX)
        return "path too long";
    copy(f->path, (span_t){v.s + 65, v.n - 65});
    return NULL;
}

bool pkg_next_file(const char *text, size_t len, size_t *at, pkg_file_t *f) {
    span_t line, v;
    while (next_line(text, len, at, &line))
        if (keyed(line, "file", &v))
            return read_file(v, f) == NULL;
    return false;
}

// --- the whole ---------------------------------------------------------------------------------

static const char unknown[] = "unknown line";

// The lines that PKG and a block of the index share. `unknown` for one that isn't of them.
static const char *read_key(pkg_t *p, span_t line, unsigned number) {
    span_t v;
    for (size_t i = 0; i < line.n; i++)
        if ((unsigned char)line.s[i] < ' ' || line.s[i] == 0x7f)
            return "control character";
    if (number == 1) {
        if (!keyed(line, "name", &v))
            return "the first line isn't the name";
        if (!name_n_ok(v.s, v.n))
            return "bad name";
        copy(p->name, v);
        return NULL;
    }
    if (number == 2) {
        if (!keyed(line, "version", &v))
            return "the second line isn't the version";
        return pkg_version_read(v.s, v.n, &p->version) ? NULL : "bad version";
    }
    if (keyed(line, "about", &v)) {
        if (p->about[0])
            return "a key given twice";
        if (v.n > PKG_ABOUT_MAX)
            return "about is too long";
        copy(p->about, v);
        return NULL;
    }
    if (keyed(line, "needs", &v))
        return p->needs_n ? "a key given twice" : pkg_needs_read(v.s, v.n, p->name, p->needs, &p->needs_n);
    if (keyed(line, "board", &v)) {
        if (p->psram)
            return "a key given twice";
        if (v.n != 5 || memcmp(v.s, "psram", 5) != 0)
            return "unknown board";
        p->psram = true;
        return NULL;
    }
    return unknown;
}

static const char *read_line(pkg_t *p, span_t line, unsigned number, char last[PKG_PATH_MAX + 1]) {
    span_t v;
    const char *why = read_key(p, line, number);
    if (why != unknown || !keyed(line, "file", &v))
        return why;
    pkg_file_t f;
    why = read_file(v, &f);
    if (!why)
        why = path_why(f.path, p->name);
    if (!why && strcmp(last, f.path) >= 0)              // so none is there twice
        why = "files not in order";
    if (why)
        return why;
    strcpy(last, f.path);
    p->files++;
    p->library |= f.path[0] == 'l';
    return NULL;
}

const char *pkg_read_head(const char *text, size_t len, pkg_t *p, unsigned *line) {
    memset(p, 0, sizeof(*p));
    *line = 0;
    if (len > PKG_TEXT_MAX)
        return "PKG is too long";
    char last[PKG_PATH_MAX + 1] = "";
    size_t at = 0;
    span_t l;
    while (next_line(text, len, &at, &l)) {
        ++*line;
        const char *why = read_line(p, l, *line, last);
        if (why)
            return why;
    }
    return *line < 2 ? "PKG is cut short" : NULL;
}

const char *pkg_read(const char *text, size_t len, pkg_t *p, unsigned *line) {
    const char *why = pkg_read_head(text, len, p, line);
    if (why || !p->files)
        return why ? why : "no files";
    if (p->library != pkg_name_library(p->name))
        return p->library ? "a shared library in a package whose name doesn't begin with 'lib'" :
                            "a name with 'lib' in front is for a package with a shared library";
    return NULL;
}

// --- the index ---------------------------------------------------------------------------------

static bool archive_ok(span_t v) {
    static const char end[] = ".tgz";
    const size_t e = sizeof(end) - 1;
    if (v.n <= e || v.n > PKG_ARCHIVE_MAX || v.s[0] == '.' || memcmp(v.s + v.n - e, end, e) != 0)
        return false;
    for (size_t i = 0; i < v.n; i++) {
        char c = v.s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' ||
              c == '-' || c == '_'))
            return false;
    }
    return true;
}

static const char *read_offer_line(pkg_offer_t *o, span_t line, unsigned number) {
    span_t v;
    const char *why = read_key(&o->pkg, line, number);
    if (why != unknown)
        return why;
    if (keyed(line, "archive", &v)) {
        if (o->archive[0])
            return "a key given twice";
        if (!archive_ok(v))
            return "bad archive name";
        copy(o->archive, v);
        return NULL;
    }
    if (!keyed(line, "size", &v))
        return why;
    if (o->size)
        return "a key given twice";
    for (size_t i = 0; i < v.n; i++) {
        if (v.s[i] < '0' || v.s[i] > '9' || o->size > (INT32_MAX - 9) / 10)
            return "bad size";
        o->size = o->size * 10 + (uint32_t)(v.s[i] - '0');
    }
    return o->size ? NULL : "bad size";
}

bool pkg_next_offer(const char *text, size_t len, size_t *at, unsigned *line, pkg_offer_t *o,
                    const char **why) {
    memset(o, 0, sizeof(*o));
    *why = NULL;
    unsigned number = 0;                                // in the block
    span_t l;
    while (next_line(text, len, at, &l)) {
        ++*line;
        if (!l.n && number)
            break;
        if (!l.n)
            continue;
        *why = read_offer_line(o, l, ++number);
        if (*why)
            return false;
    }
    if (number && (!o->archive[0] || !o->size))
        *why = "no archive or no size";
    return number && !*why;
}
