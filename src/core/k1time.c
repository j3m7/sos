// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_TEST_COMMANDS
#error "k1time.c is a test tool and belongs only in test builds (-DSOS_TEST_COMMANDS=ON)"
#endif

#include "core/k1time.h"

#include <stdlib.h>
#include <string.h>

#include "pico/stdlib.h"

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/memory.h>

#include "core/cryptoheap.h"
#include "core/health.h"
#include "core/heaptag.h"
#include "core/k1key.h"
#include "core/k256.h"
#include "core/stackmon.h"

#define TIMES     5
#define TIMES_MAX 100

enum { MAKE, PUBLIC, SIGN, CHECK_IT, OPS };
static const char *const names[OPS] = {"make a key", "public half", "sign", "check"};

typedef struct {
    int times, done, op;
    uint32_t us[OPS];                   // the longest
    size_t heap[OPS], stack[OPS];       // the most
    uint8_t priv[K1KEY_PRIVATE], pub[K1KEY_PUBLIC], again[K1KEY_PUBLIC], hash[32], sig[64];
} job_t;

// The memory in use, seen after each of wolfCrypt's requests: its own and k256.c's block are HEAP_NET,
// k1key.c's HEAP_FILES.
static int64_t in_use(void) {
    return (int64_t)heap_tag_used(HEAP_NET) + (int64_t)heap_tag_used(HEAP_FILES);
}
static int64_t most;
static void note(int64_t wolfcrypts, size_t block) {
    (void)wolfcrypts;
    (void)block;
    int64_t now = in_use();
    if (now > most)
        most = now;
}

static bool run(job_t *j) {
    switch (j->op) {
    case MAKE:
        return k1key_make(j->priv, j->pub) == K1KEY_OK;
    case PUBLIC:
        return k1key_public(j->priv, j->again) == K1KEY_OK && !memcmp(j->pub, j->again, sizeof(j->pub));
    case SIGN:
        j->hash[0]++;
        return k1key_sign(j->priv, j->hash, j->sig) == K1KEY_OK;
    default:
        return k256_verify(j->pub, j->sig, j->hash) == K256_GOOD;
    }
}

static bool end(job_t *j) {
    wc_ForceZero(j, sizeof(*j));
    heap_release(HEAP_FILES, j);
    return false;
}

static bool step(shell_t *sh, void *arg, bool cancel) {
    job_t *j = arg;
    if (cancel)
        return end(j);
    if (j->done == j->times) {
        shell_printf(sh, "%-12s %10s %10s %10s\n", "", "longest", "heap", "stack");
        for (int i = 0; i < OPS; i++)
            shell_printf(sh, "%-12s %7lu ms %8u B %8u B\n", names[i], (unsigned long)(j->us[i] / 1000),
                         (unsigned)j->heap[i], (unsigned)j->stack[i]);
        return end(j);
    }
    int64_t before = in_use();
    most = before;
    cryptoheap_watch_fn theirs = cryptoheap_watch(note);
    stackmon_repaint();
    uint64_t from = time_us_64();
    bool ok = run(j);
    uint32_t us = (uint32_t)(time_us_64() - from);
    size_t stack = stackmon_peak();
    cryptoheap_watch(theirs);
    if (!ok) {
        shell_eprintf(sh, "k1time: %s: failed\n", names[j->op]);
        shell_job_failed(sh);
        return end(j);
    }
    if (us > j->us[j->op])
        j->us[j->op] = us;
    if ((size_t)(most - before) > j->heap[j->op])
        j->heap[j->op] = (size_t)(most - before);
    if (stack > j->stack[j->op])
        j->stack[j->op] = stack;
    if (++j->op == OPS) {
        j->op = 0;
        j->done++;
    }
    shell_job_ready(sh);
    return true;
}

void k1time_command(shell_t *sh, int argc, char **argv) {
    int times = argc == 2 ? atoi(argv[1]) : TIMES;
    const char *no = argc > 2 || times < 1 || times > TIMES_MAX ? "usage: k1time [<times, 1 to 100>]"
                   : health_keys_ready(HEALTH_GATE_KEYS) ? "k1time: no random numbers (see health)" : NULL;
    job_t *j = no ? NULL : heap_zalloc_in(HEAP_FILES, HEAP_INTERNAL, sizeof(*j));
    if (!j) {
        shell_eprintf(sh, "%s\n", no ? no : "k1time: out of memory");
        shell_job_failed(sh);
        return;
    }
    j->times = times;
    shell_run_job(sh, step, j);
}
