// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The host tests' answer to a directory table that disagreed with a scan (SOS_DIRTABLE_VERIFY,
// docs/design/dir-table.md §9.4): the test fails at once, saying which answer and which name.

#include <stdio.h>
#include <stdlib.h>

#include "files/dirtable_ff.h"

void dirtable_ff_mismatch(const char *what, const WCHAR *name) {
    fprintf(stderr, "dirtable self-check: the table's %s answer differs from a scan, name \"", what);
    for (; name && *name; name++) fputc(*name < 0x80 ? (int)*name : '?', stderr);
    fprintf(stderr, "\"\n");
    abort();
}
