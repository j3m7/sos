// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// mail-view [-t] <message>: a stored message as text, as `mail read` shows it; -t: its text alone. (Not told when only a
// message's header is stored, one over 1 MB: it says there is no text.) The first piece
// of mail as a program (docs/design/mail-program.md §10). The work is the firmware's own source,
// apps/mail/proto/mime_text.c and mime_*.c; here is only the file.

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "proto/mime_text.h"

static unsigned char buf[4096];

static void out(void *arg, const uint8_t *b, size_t n) {
    fwrite((void *)b, 1, n, arg);       // the library's takes no const
}

static int fail(const char *what, const char *name) {
    fprintf(stderr, "mail-view: %s%s\n", what, name);
    return 1;
}

int main(int argc, char **argv) {
    unsigned flags = 0;
    int at = 1;
    if (at < argc && !strcmp(argv[at], "-t")) {
        flags = MIME_TEXT_ONLY;
        at++;
    }
    if (at != argc - 1)
        return fail("usage: mail-view [-t] <message>", "");
    FILE *in = fopen(argv[at], "rb");
    if (!in)
        return fail("can't open ", argv[at]);
    mime_text_t *t = malloc(mime_text_size());
    if (!t)
        return fail("out of memory", "");
    mime_text_init(t, flags, out, stdout);
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, in)) > 0)
        mime_text_scan(t, buf, n);
    uint64_t pos, end;
    if (!ferror(in) && mime_text_start(t, &pos, &end)) {
        if (pos > LONG_MAX || fseek(in, (long)pos, SEEK_SET))
            return fail("can't read ", argv[at]);
        while (pos < end) {
            size_t want = end - pos < sizeof buf ? (size_t)(end - pos) : sizeof buf;
            n = fread(buf, 1, want, in);
            if (!n)
                break;
            mime_text_body(t, buf, n);
            pos += n;
        }
        mime_text_body_end(t);
    }
    if (ferror(in))
        return fail("can't read ", argv[at]);
    mime_text_list(t);
    free(t);
    fclose(in);
    if (fflush(stdout) || ferror(stdout))
        return fail("can't write", "");
    return 0;
}
