// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The progress line (progline.h). Widths are counted per UTF-8 character with charwidth(), as the
// terminal draws them: a name from an archive may hold any text. A byte that isn't valid UTF-8
// shows as one '.' (termtext.h), so it counts as one column.

#include "shell/progline.h"

#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"

#include "shell/charwidth.h"

#define ELLIPSIS "..."

#ifndef SOS_PROGRAM                      // a program asks SOS for the line (SOS_CALL_PROGRESS)
void progline_start(progline_t *p, shell_t *sh, bool want) {
    p->on = want && shell_has_terminal(sh) && !shell_output_piped(sh) && !shell_errors_kept(sh);
    p->drawn = false;
    p->drawn_us = p->on ? time_us_64() : 0;
}

bool progline_due(progline_t *p, shell_t *sh) {
    if (!p->on || !shell_has_terminal(sh))
        return false;
    return time_us_64() - p->drawn_us >= PROGLINE_EVERY_US;
}

// The bytes of the character at s[0], at most `n`: 1 for a byte that doesn't start a whole
// UTF-8 sequence (shown as one '.').
static size_t char_len(const char *s, size_t n) {
    unsigned char c = (unsigned char)s[0];
    size_t want = c < 0xc0 ? 1 : c >= 0xf0 ? 4 : c >= 0xe0 ? 3 : 2;
    size_t len = 1;
    while (len < want && len < n && ((unsigned char)s[len] & 0xc0) == 0x80)
        len++;
    return len == want ? len : 1;
}

// The columns of the character of `len` bytes at s.
static unsigned char_cols(const char *s, size_t len) {
    const unsigned char *u = (const unsigned char *)s;
    if (len == 1)
        return 1;                                       // ASCII, a control or a lone byte
    uint32_t cp = u[0] & (0x7f >> len);
    for (size_t k = 1; k < len; k++)
        cp = cp << 6 | (u[k] & 0x3f);
    int w = charwidth(cp);
    return w > 0 ? (unsigned)w : 0;
}

static unsigned text_cols(const char *s) {
    unsigned cols = 0;
    for (size_t n = strlen(s), i = 0; i < n;) {
        size_t len = char_len(s + i, n - i);
        cols += char_cols(s + i, len);
        i += len;
    }
    return cols;
}

// The bytes of s's start that fit in `cols` columns.
static size_t fit_start(const char *s, unsigned cols) {
    size_t n = strlen(s), i = 0;
    unsigned used = 0;
    while (i < n) {
        size_t len = char_len(s + i, n - i);
        unsigned w = char_cols(s + i, len);
        if (used + w > cols)
            break;
        used += w;
        i += len;
    }
    return i;
}

// Where in s the end that fits in `cols` columns starts (whole characters).
static size_t fit_end(const char *s, unsigned cols) {
    size_t n = strlen(s), i = 0;
    unsigned total = text_cols(s);
    while (i < n && total > cols) {
        size_t len = char_len(s + i, n - i);
        total -= char_cols(s + i, len);
        i += len;
    }
    return i;
}

void progline_draw(progline_t *p, shell_t *sh, const char *head, const char *tail) {
    if (!p->on)
        return;
    p->drawn_us = time_us_64();
    unsigned width = shell_width(sh);
    unsigned room = width > 1 ? width - 1 : 1;          // the last column would wrap on some
    unsigned head_cols = text_cols(head);
    shell_term_ctl(sh, "\r\x1b[K");
    p->drawn = true;
    if (head_cols >= room) {
        shell_ewrite(sh, head, fit_start(head, room));
        return;
    }
    shell_ewrite(sh, head, strlen(head));
    if (!tail)
        return;
    unsigned left = room - head_cols;
    if (text_cols(tail) <= left) {
        shell_ewrite(sh, tail, strlen(tail));
    } else if (left > strlen(ELLIPSIS)) {
        shell_ewrite(sh, ELLIPSIS, strlen(ELLIPSIS));
        const char *end = tail + fit_end(tail, left - (unsigned)strlen(ELLIPSIS));
        shell_ewrite(sh, end, strlen(end));
    }
}

void progline_clear(progline_t *p, shell_t *sh) {
    if (p->drawn)
        shell_term_ctl(sh, "\r\x1b[K");
    p->drawn = false;
}

#endif

unsigned progline_rate_kbs(uint64_t bytes, uint64_t us) {
    return us ? (unsigned)(bytes * 1000000 / 1024 / us) : 0;
}

const char *progline_per_s(char buf[PROGLINE_FMT], uint64_t count, uint64_t us) {
    uint64_t tenths = us ? count * 10000000 / us : 0;
    if (tenths < 100)
        snprintf(buf, PROGLINE_FMT, "%u.%u", (unsigned)(tenths / 10), (unsigned)(tenths % 10));
    else
        snprintf(buf, PROGLINE_FMT, "%llu", (unsigned long long)(tenths / 10));
    return buf;
}

const char *progline_size(char buf[PROGLINE_FMT], uint64_t bytes) {
    static const char *const unit[] = {"KB", "MB", "GB", "TB"};
    if (bytes < 1024) {
        snprintf(buf, PROGLINE_FMT, "%u bytes", (unsigned)bytes);
        return buf;
    }
    // Tenths of the unit, so that 99.95 MB rounds to "100 MB" and not "100.0 MB".
    unsigned u = 0;
    uint64_t div = 1024;
    while (u + 1 < sizeof(unit) / sizeof(unit[0]) && bytes / div >= 1024) {
        div *= 1024;
        u++;
    }
    uint64_t tenths = bytes / div * 10 + (bytes % div * 10 + div / 2) / div;   // no overflow
    if (tenths < 1000)
        snprintf(buf, PROGLINE_FMT, "%u.%u %s", (unsigned)(tenths / 10), (unsigned)(tenths % 10),
                 unit[u]);
    else
        snprintf(buf, PROGLINE_FMT, "%llu %s", (unsigned long long)((tenths + 5) / 10), unit[u]);
    return buf;
}

const char *progline_time(char buf[PROGLINE_FMT], uint64_t us) {
    uint64_t tenths = us / 100000;
    if (tenths < 600) {
        snprintf(buf, PROGLINE_FMT, "%u.%u s", (unsigned)(tenths / 10), (unsigned)(tenths % 10));
        return buf;
    }
    uint64_t s = us / 1000000;
    if (s < 3600)
        snprintf(buf, PROGLINE_FMT, "%u:%02u", (unsigned)(s / 60), (unsigned)(s % 60));
    else
        snprintf(buf, PROGLINE_FMT, "%llu:%02u:%02u", (unsigned long long)(s / 3600),
                 (unsigned)(s / 60 % 60), (unsigned)(s % 60));
    return buf;
}

void progline_human(uint64_t size, char *buf, size_t len) {
    static const char units[] = "KMGTPE";
    if (size < 1024) {
        snprintf(buf, len, "%u", (unsigned)size);
        return;
    }
    uint64_t div = 1024;
    unsigned u = 0;
    for (; size / div >= 1024; div *= 1024)
        u++;
    unsigned whole = (unsigned)(size / div);
    uint64_t rest = size % div;                 // under 2^60: ten times it fits
    unsigned tenths = whole * 10 + (unsigned)((rest * 10 + div - 1) / div);
    whole += rest != 0;
    if (whole == 1024 && units[u + 1]) {        // rounded up into the next unit
        tenths = 10;
        u++;
    }
    if (tenths < 100)
        snprintf(buf, len, "%u.%u%c", tenths / 10, tenths % 10, units[u]);
    else
        snprintf(buf, len, "%u%c", whole, units[u]);
}
