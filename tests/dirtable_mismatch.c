// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The host tests' answer to a directory table that disagreed with a scan (SOS_DIRTABLE_VERIFY,
// docs/design/dir-table.md §9.4): the test fails at once, saying which answer and which name.
// The same for the removal trace's MISMATCH (fs/fat/fsops_ff.h), with its port.

#include <stdio.h>
#include <stdlib.h>

#include "fs/fat/dirtable_ff.h"
#include "fs/fat/fsops_ff.h"

void dirtable_ff_mismatch(const char *what, const WCHAR *name) {
    fprintf(stderr, "dirtable self-check: the table's %s answer differs from a scan, name \"", what);
    for (; name && *name; name++) fputc(*name < 0x80 ? (int)*name : '?', stderr);
    fprintf(stderr, "\"\n");
    abort();
}

// The removal trace (fs/fat/fsops_ff.h), compiled into every FatFs test: a MISMATCH fails the
// test at once, unless the test expects one (tests/test_fsops.c sets fsops_mismatch_expected).
int fsops_mismatch_expected;

uint64_t fsops_port_now_us(void) {
    static uint64_t t;
    return ++t;
}

void fsops_port_mismatch(const fsops_rec_t *r) {
    if (fsops_mismatch_expected)
        return;
    fprintf(stderr, "fsops: MISMATCH (%s): dir %u, set at %u..%u, cluster %u: %s\n",
            fsops_why_name(r->why), (unsigned)r->dir, (unsigned)r->ofs, (unsigned)r->last,
            (unsigned)r->clst, r->text);
    abort();
}
