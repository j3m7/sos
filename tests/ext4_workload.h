// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The workload of docs/design/ext4.md §9's H1 (create, write, rename, replace, remove, mkdir, a
// big directory), through lwext4 on the volume mounted at EXT4_WORKLOAD_MP, shared by the cut
// test (test_ext4_cuts.c) and the allocation-failure test (test_ext4_nomem.c).

#ifndef SOS_TEST_EXT4_WORKLOAD_H
#define SOS_TEST_EXT4_WORKLOAD_H

#include <stdbool.h>

#define EXT4_WORKLOAD_MP "/mp/"

typedef struct {
    unsigned files;             // entries in the big directory
    bool stop_on_fail;          // stop at the first call that fails
    int failed;                 // calls that failed
    int first_error;            // the first failed call's error, 0 if none
    const char *first_call;     // and its text
} ext4_workload_t;

void ext4_workload_run(ext4_workload_t *w);

#endif
