// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The heap behind the web server's file and connection tests: counted, and out of memory on demand.

#ifndef SOS_TESTS_HTTPD_HEAP_H
#define SOS_TESTS_HTTPD_HEAP_H

#include <stdlib.h>

#include "core/heaptag.h"

static int heap_blocks;                 // allocated now
static bool heap_none;

void *heap_alloc_reserved_in(heap_tag_t tag, heap_class_t cls, size_t n) {
    CHECK(tag == HEAP_HTTP && cls == FS_HEAP_FILES);
    if (heap_none)
        return NULL;
    heap_blocks++;
    return malloc(n);
}
void heap_release(heap_tag_t tag, void *p) {
    CHECK(tag == HEAP_HTTP);
    heap_blocks -= p != NULL;
    free(p);
}

#endif
