// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "httpd/http_req.h"

#include <string.h>

static char lower(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

static bool is_digit(char c) {
    return c >= '0' && c <= '9';
}

// RFC 9110 token characters (header names, methods).
static bool is_tchar(char c) {
    return (lower(c) >= 'a' && lower(c) <= 'z') || is_digit(c) ||
           (c && strchr("!#$%&'*+-.^_`|~", c));
}

// A name, any case, against a lower-case one.
static bool name_is(const char *s, size_t n, const char *name) {
    if (strlen(name) != n)
        return false;
    for (size_t i = 0; i < n; i++)
        if (lower(s[i]) != name[i])
            return false;
    return true;
}

// Read from the start of buf, where the method stays, so that it also holds for a line that is
// malformed or never ends. (The buffer starts as zeros, and an empty line overwrites a byte or two.)
static bool is_head(const http_req_t *r) {
    return memcmp(r->buf, "HEAD ", 5) == 0;
}

static void refuse(http_req_t *r, uint16_t status) {
    r->head = is_head(r);
    r->state = HTTP_REQ_REFUSED;
    r->status = status;
}

void http_req_init(http_req_t *r) {
    memset(r, 0, sizeof(*r));
    r->host = "";
}

// "GET /path HTTP/1.1", NUL-terminated in buf: one space between the parts, as RFC 9112 §3 has
// it. The target stays where it is, terminated in place.
static void request_line(http_req_t *r, char *s) {
    size_t m = 0;
    while (is_tchar(s[m]))
        m++;
    if (m == 0 || s[m] != ' ') {
        refuse(r, 400);
        return;
    }
    char *target = s + m + 1;
    size_t t = 0;
    while (target[t] > ' ' && target[t] < 0x7F)
        t++;
    if (t == 0 || target[t] != ' ') {
        refuse(r, 400);
        return;
    }
    const char *v = target + t + 1;
    if (strncmp(v, "HTTP/", 5) != 0 || !is_digit(v[5]) || v[6] != '.' || !is_digit(v[7]) || v[8]) {
        refuse(r, 400);
        return;
    }
    r->head = is_head(r);
    if (v[5] != '1' || v[7] > '1') {
        refuse(r, 505);
        return;
    }
    if (!r->head && !(m == 3 && memcmp(s, "GET", 3) == 0)) {
        refuse(r, 405);
        return;
    }
    r->http11 = v[7] == '1';
    target[t] = '\0';
    r->target = target;
}

// Whether an Accept-Encoding value names gzip, and not with a weight of 0 ("gzip;q=0"). A weight
// that can't be read counts as 0, and "*" isn't taken for gzip: the answer is then the plain file.
static bool takes_gzip(const char *v) {
    while (*v) {
        v += strspn(v, " \t,");
        size_t n = 0;
        while (is_tchar(v[n]))
            n++;
        bool gzip = name_is(v, n, "gzip") || name_is(v, n, "x-gzip");
        v += n;
        v += strspn(v, " \t");
        if (gzip && (!*v || *v == ','))
            return true;
        if (gzip && *v == ';') {
            v++;
            v += strspn(v, " \t");
            if (lower(v[0]) == 'q' && v[1] == '=' && (v[2] == '0' || v[2] == '1')) {
                const char *d = v + 3;
                bool some = v[2] == '1';
                if (*d == '.')
                    for (d++; is_digit(*d); d++)
                        some = some || *d != '0';
                d += strspn(d, " \t");
                if (some && (!*d || *d == ','))
                    return true;
            }
        }
        v += strcspn(v, ",");
    }
    return false;
}

// One header line of n bytes, NUL-terminated. Three matter: Accept-Encoding, for gzip; Host, kept (a second one is refused, RFC
// 9112 §3.2), and what says that a body follows, refused, since its bytes would be left unread. A line that starts with a space (the old
// folding) has no name and is refused with the rest.
static void header_line(http_req_t *r, char *s, size_t n) {
    size_t name = 0;
    while (is_tchar(s[name]))
        name++;
    if (name == 0 || s[name] != ':') {
        refuse(r, 400);
        return;
    }
    for (size_t i = name + 1; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if ((c < ' ' && c != '\t') || c == 0x7F) {
            refuse(r, 400);
            return;
        }
    }
    if (name_is(s, name, "host")) {
        char *h = s + name + 1;
        h += strspn(h, " \t");
        size_t k = strlen(h);
        while (k && (h[k - 1] == ' ' || h[k - 1] == '\t'))
            k--;
        h[k] = '\0';
        if (k == 0 || r->host[0])
            refuse(r, 400);
        else
            r->host = h;
        return;
    }
    if (name_is(s, name, "accept-encoding")) {
        r->gzip = r->gzip || takes_gzip(s + name + 1);
        return;
    }
    if (name_is(s, name, "transfer-encoding")) {
        refuse(r, 400);
        return;
    }
    if (!name_is(s, name, "content-length"))
        return;
    const char *v = s + name + 1;
    v += strspn(v, " \t");
    size_t zeros = strspn(v, "0");
    if (zeros == 0 || v[zeros + strspn(v + zeros, " \t")])
        refuse(r, 400);                 // a body, or not a number
}

// The line from r->line to the '\n' just stored. A CR before it is part of the line's end; one
// anywhere else is a control character, which both kinds of line refuse. A NUL is refused here:
// they read the line as a string, and would miss what is behind it.
static void end_of_line(http_req_t *r) {
    char *s = r->buf + r->line;
    size_t n = (size_t)(r->len - r->line) - 1;
    if (n && s[n - 1] == '\r')
        n--;
    s[n] = '\0';
    if (n == 0 && !r->in_headers) {     // before the request line (RFC 9112 §2.2)
        r->blanks = (uint8_t)(r->blanks + r->len);
        r->len = 0;
        if (r->blanks > HTTP_REQ_BLANKS_MAX)
            refuse(r, 400);
        return;
    }
    r->line = r->len;
    if (memchr(s, '\0', n)) {
        refuse(r, 400);
    } else if (n == 0) {
        if (r->http11 && !r->host[0])
            refuse(r, 400);
        else
            r->state = HTTP_REQ_DONE;
    } else if (r->in_headers) {
        header_line(r, s, n);
    } else {
        r->in_headers = true;
        request_line(r, s);
    }
}

size_t http_req_feed(http_req_t *r, const uint8_t *data, size_t n) {
    size_t used = 0;
    while (used < n && r->state == HTTP_REQ_MORE) {
        if (r->len == HTTP_REQ_HEAD_MAX) {
            refuse(r, r->in_headers ? 431 : 414);
            break;
        }
        char c = (char)data[used++];
        r->buf[r->len++] = c;
        if (c == '\n')
            end_of_line(r);
    }
    return used;
}
