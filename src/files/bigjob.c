// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "files/bigjob.h"

#include <stddef.h>

static const char *running;             // the first name its owner gave
static const void *holder;
static unsigned count;                  // the holder's jobs

const char *bigjob_try_begin(const char *name, const void *owner) {
    if (count && owner != holder)
        return running;
    if (!count++) {
        running = name;
        holder = owner;
    }
    return NULL;
}

void bigjob_end(const void *owner) {
    if (!count || owner != holder)
        return;
    if (!--count) {
        running = NULL;
        holder = NULL;
    }
}

const char *bigjob_running(void) {
    return running;
}

const void *bigjob_holder(void) {
    return count ? holder : NULL;
}
