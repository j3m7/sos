// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "httpd/httpd_conf.h"

#include <string.h>

const httpd_conf_t httpd_conf_defaults = {
    .connections = HTTPD_CONNS_MAX,
    .userdir = "public_html",
};

// Part of a line.
typedef struct {
    const char *s;
    size_t n;
} span_t;

static char lower(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

static bool is_alnum(char c) {
    return (lower(c) >= 'a' && lower(c) <= 'z') || (c >= '0' && c <= '9');
}

// RFC 9110 token characters.
static bool is_tchar(char c) {
    return is_alnum(c) || (c && strchr("!#$%&'*+-.^_`|~", c));
}

static bool is_blank(char c) {
    return c == ' ' || c == '\t';
}

static bool printable(span_t t) {
    for (size_t i = 0; i < t.n; i++)
        if (t.s[i] < ' ' || t.s[i] > '~')
            return false;
    return true;
}

static bool is(span_t t, const char *word) {
    return strlen(word) == t.n && memcmp(t.s, word, t.n) == 0;
}

// The same, in any case.
static bool same(const char *a, size_t n, const char *b) {
    if (strlen(b) != n)
        return false;
    for (size_t i = 0; i < n; i++)
        if (lower(a[i]) != lower(b[i]))
            return false;
    return true;
}

// The next word of *rest, which moves past it and the blanks behind it.
static span_t word(span_t *rest) {
    span_t w = {rest->s, 0};
    while (w.n < rest->n && !is_blank(w.s[w.n]))
        w.n++;
    size_t k = w.n;
    while (k < rest->n && is_blank(rest->s[k]))
        k++;
    rest->s += k;
    rest->n -= k;
    return w;
}

static bool keep(httpd_conf_t *c, span_t t, uint16_t *at) {
    if (t.n >= sizeof(c->text) - c->used)
        return false;
    *at = c->used;
    memcpy(c->text + c->used, t.s, t.n);
    c->text[c->used + t.n] = '\0';
    c->used = (uint16_t)(c->used + t.n + 1);
    return true;
}

#define TOO_MUCH "too much text in the rules altogether"

// type .csv text/csv
static const char *a_type(httpd_conf_t *c, span_t rest) {
    span_t ext = word(&rest);
    if (ext.n < 2 || ext.s[0] != '.')
        return "type needs an extension with its '.', then a type: type .csv text/csv";
    for (size_t i = 1; i < ext.n; i++)
        if (!is_alnum(ext.s[i]) && ext.s[i] != '-' && ext.s[i] != '_')
            return "an extension is letters and digits after one '.'";
    size_t slash = 0;
    while (slash < rest.n && is_tchar(rest.s[slash]))
        slash++;
    if (!slash || slash + 1 >= rest.n || rest.s[slash] != '/' || !is_tchar(rest.s[slash + 1]) ||
        !printable(rest))
        return "not a content type: it looks like text/csv";
    for (unsigned i = 0; i < c->types; i++)
        if (same(ext.s, ext.n, c->text + c->type[i].ext))
            return "this extension has a type already";
    if (c->types == HTTPD_CONF_TYPES)
        return "more than 16 types";
    if (!keep(c, ext, &c->type[c->types].ext) || !keep(c, rest, &c->type[c->types].type))
        return TOO_MUCH;
    c->types++;
    return NULL;
}

// header *.html Cache-Control: max-age=60
static const char *a_header(httpd_conf_t *c, span_t rest) {
    // What the server says itself, or promises of every answer (§4).
    static const char *const own[] = {"content-length", "connection", "transfer-encoding",
                                      "location", "content-type", "content-encoding",
                                      "x-content-type-options"};
    span_t pattern = word(&rest);
    if (!pattern.n || !rest.n)
        return "header needs file names, then a header: header *.html Cache-Control: max-age=60";
    if (memchr(pattern.s, '/', pattern.n))
        return "header goes by a file's name, without directories";
    span_t name = {rest.s, 0};
    while (name.n < rest.n && is_tchar(name.s[name.n]))
        name.n++;
    if (!name.n || name.n == rest.n || name.s[name.n] != ':')
        return "not a header: it looks like Cache-Control: max-age=60";
    span_t value = {name.s + name.n + 1, rest.n - name.n - 1};
    while (value.n && is_blank(*value.s)) {
        value.s++;
        value.n--;
    }
    if (!value.n || !printable(value))
        return "a header's value is plain printable text";
    for (size_t i = 0; i < sizeof(own) / sizeof(own[0]); i++)
        if (same(name.s, name.n, own[i]))
            return "the server sets this header itself (a type: use type)";
    if (c->headers == HTTPD_CONF_HEADERS)
        return "more than 8 headers";
    if (!keep(c, pattern, &c->header[c->headers].pattern) ||
        !keep(c, name, &c->header[c->headers].name) ||
        !keep(c, value, &c->header[c->headers].value))
        return TOO_MUCH;
    c->headers++;
    return NULL;
}

// host sos.lan
static const char *a_host(httpd_conf_t *c, span_t v) {
    if (v.n && v.s[v.n - 1] == '.')     // httpd_host_ok() takes a name with or without
        v.n--;
    for (size_t i = 0; i < v.n; i++)
        if (!is_alnum(v.s[i]) && v.s[i] != '-' && v.s[i] != '.' && v.s[i] != '_')
            return "not a host name: it looks like sos.lan";
    if (!v.n || v.s[0] == '.')
        return "not a host name: it looks like sos.lan";
    if (c->hosts == HTTPD_CONF_HOSTS)
        return "more than 4 hosts";
    if (!keep(c, v, &c->host[c->hosts]))
        return TOO_MUCH;
    c->hosts++;
    return NULL;
}

// userdir public_html
static const char *a_userdir(httpd_conf_t *c, span_t v) {
    if (!v.n || v.s[0] == '.' || memchr(v.s, '/', v.n))
        return "userdir is one name, without a '/' and not starting with a '.'";
    if (v.n > HTTPD_USERDIR_MAX)
        return "userdir is at most 32 bytes";
    memcpy(c->userdir, v.s, v.n);
    c->userdir[v.n] = '\0';
    return NULL;
}

static const char *a_line(httpd_conf_t *c, span_t rest, unsigned *once) {
    enum { USERDIR = 1, CONNECTIONS = 2, GZIP = 4, LISTINGS = 8 };
    span_t key = word(&rest);
    if (is(key, "type"))
        return a_type(c, rest);
    if (is(key, "header"))
        return a_header(c, rest);
    unsigned bit = is(key, "userdir")       ? USERDIR
                   : is(key, "connections") ? CONNECTIONS
                   : is(key, "gzip")        ? GZIP
                   : is(key, "listings")    ? LISTINGS : 0;
    if (!bit && !is(key, "host"))
        return "not a setting: type, header, host, userdir, connections, gzip or listings";
    span_t v = word(&rest);
    if (!v.n || rest.n)
        return "this setting takes one word";
    if (!bit)
        return a_host(c, v);
    if (*once & bit)
        return "this setting is given twice";
    *once |= bit;
    if (bit == USERDIR)
        return a_userdir(c, v);
    if (bit == CONNECTIONS) {
        if (v.n != 1 || v.s[0] < '0' + HTTPD_CONNS_MIN || v.s[0] > '0' + HTTPD_CONNS_MAX)
            return "connections is 2 to 4";
        c->connections = (uint8_t)(v.s[0] - '0');
        return NULL;
    }
    if (bit == LISTINGS) {
        c->listings = is(v, "on");
        return c->listings || is(v, "off") ? NULL : "listings is on or off";
    }
    c->gzip = is(v, "on");
    return c->gzip || is(v, "off") ? NULL : "gzip is on or off";
}

const char *httpd_conf_parse(const char *text, size_t n, httpd_conf_t *out, unsigned *line) {
    unsigned once = 0;
    *out = httpd_conf_defaults;
    *line = 0;
    if (n > HTTPD_CONF_FILE_MAX)
        return "the file is over 4 KB";
    for (size_t at = 0; at < n;) {
        const char *end = memchr(text + at, '\n', n - at);
        span_t l = {text + at, end ? (size_t)(end - text) - at : n - at};
        at += l.n + 1;
        ++*line;
        if (l.n && l.s[l.n - 1] == '\r')
            l.n--;
        while (l.n && is_blank(*l.s)) {
            l.s++;
            l.n--;
        }
        while (l.n && is_blank(l.s[l.n - 1]))
            l.n--;
        if (!l.n || *l.s == '#')
            continue;
        for (size_t i = 0; i < l.n; i++)
            if (((unsigned char)l.s[i] < ' ' && l.s[i] != '\t') || l.s[i] == 0x7F)
                return "a control character";
        const char *why = a_line(out, l, &once);
        if (why)
            return why;
    }
    return NULL;
}

// --- what the rules say about a file ---------------------------------------------------------------

// The last name of a path.
static span_t last_name(const char *path, size_t n) {
    size_t at = n;
    while (at && path[at - 1] != '/')
        at--;
    return (span_t){path + at, n - at};
}

const char *httpd_conf_type(const httpd_conf_t *conf, const char *path, size_t n) {
    span_t name = last_name(path, n);
    size_t dot = name.n;
    while (dot && name.s[dot - 1] != '.')
        dot--;
    if (!dot)
        return NULL;
    for (unsigned i = 0; i < conf->types; i++)
        if (same(name.s + dot - 1, name.n - dot + 1, conf->text + conf->type[i].ext))
            return conf->text + conf->type[i].type;
    return NULL;
}

// `*` stands for any bytes, none too. When a name stops matching, the last '*' takes one byte more:
// the work is at most the two lengths multiplied.
static bool matches(const char *p, span_t t) {
    const char *star = NULL;
    size_t i = 0, from = 0;
    while (i < t.n) {
        if (*p == '*') {
            star = ++p;
            from = i;
        } else if (*p && *p == t.s[i]) {
            p++;
            i++;
        } else if (star) {
            p = star;
            i = ++from;
        } else {
            return false;
        }
    }
    while (*p == '*')
        p++;
    return !*p;
}

// Whether header rule i is the one that counts for this name.
static bool counts(const httpd_conf_t *c, unsigned i, span_t file) {
    if (!matches(c->text + c->header[i].pattern, file))
        return false;
    const char *name = c->text + c->header[i].name;
    for (unsigned k = i + 1; k < c->headers; k++)
        if (same(name, strlen(name), c->text + c->header[k].name) &&
            matches(c->text + c->header[k].pattern, file))
            return false;
    return true;
}

size_t httpd_conf_headers(const httpd_conf_t *conf, const char *path, size_t n, char *out,
                          size_t size) {
    span_t file = last_name(path, n);
    size_t len = 0;
    for (unsigned i = 0; i < conf->headers; i++) {
        if (!counts(conf, i, file))
            continue;
        const char *name = conf->text + conf->header[i].name;
        const char *value = conf->text + conf->header[i].value;
        size_t a = strlen(name), b = strlen(value);
        if (len + a + b + 4 >= size)
            return 0;
        memcpy(out + len, name, a);
        memcpy(out + len + a, ": ", 2);
        memcpy(out + len + a + 2, value, b);
        memcpy(out + len + a + 2 + b, "\r\n", 2);
        len += a + b + 4;
    }
    if (len < size)
        out[len] = '\0';
    return len;
}

bool httpd_conf_has_header(const httpd_conf_t *conf, const char *path, size_t n,
                           const char *name) {
    span_t file = last_name(path, n);
    for (unsigned i = 0; i < conf->headers; i++)
        if (same(name, strlen(name), conf->text + conf->header[i].name) &&
            matches(conf->text + conf->header[i].pattern, file))
            return true;
    return false;
}
