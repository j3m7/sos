// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// apps/mail/store.c with any bytes as the state's file or as a request (any program may write both). Checked: a state that parses
// writes back to exactly its bytes, its records are in strict UID order and each is found; a request that is taken is this
// folder's, for the message that its name says, with a target that is a plain name.

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "store.h"

#include "fuzz.h"

static char dir[64], names[3][330];

static void remove_dir(void) {
    for (int i = 0; i < 3; i++)
        unlink(names[i]);
    rmdir(dir);
}

// The three files' names, as the store makes them.
static void begin(void) {
    snprintf(dir, sizeof dir, "%s/mailstateXXXXXX", access("/dev/shm", W_OK) ? "/tmp" : "/dev/shm");
    if (!mkdtemp(dir) || !store_ask(dir, "INBOX", 7, 3, "Work") || !store_ask(dir, "INBOX", 7, 3, NULL) || !store_copied(dir, "INBOX", 7, 3, "Work"))
        abort();
    DIR *d = opendir(dir);
    unsigned n = 0;
    for (struct dirent *e; d && (e = readdir(d));)
        if (e->d_name[0] != '.' && n < 3)
            snprintf(names[n++], sizeof names[0], "%s/%s", dir, e->d_name);
    if (n != 3)
        abort();
    closedir(d);
    atexit(remove_dir);
}

static void requests(const uint8_t *data, size_t size) {
    unsigned n, old, bad;
    store_req_t *r;
    for (int i = 0; i < 3; i++) {
        FILE *f = fopen(names[i], "wb");
        if (!f || fwrite(data, 1, size, f) != size || fclose(f))
            abort();
    }
    if (!store_requests(dir, "INBOX", 7, &r, &n, NULL, &bad) || n > 3)
        abort();
    for (unsigned i = 0; i < n; i++) {
        if (r[i].uid != 3 || r[i].purge != !r[i].target[0])
            abort();
        for (const char *p = r[i].target; *p; p++)
            if ((unsigned char)*p < ' ' || *p == 0x7f)
                abort();
        if (!r[i].copied && !store_asked(dir, "INBOX", 7, 3, r[i].purge ? NULL : r[i].target))
            abort();
    }
    free(r);
    if (!store_requests(dir, "INBOX", 8, &r, &n, &old, &bad) || n)      // the folder was numbered anew: none of them stands
        abort();
    free(r);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    static store_state_t st;
    static uint8_t out[STATE_FILE_MAX];
    if (!dir[0])
        begin();
    requests(data, size);
    if (!store_state_parse(data, size, &st)) {
        if (st.n || st.uidvalidity)
            abort();
        return 0;
    }
    if (size > sizeof out || store_state_write(&st, out) != size || memcmp(out, data, size))
        abort();
    for (uint32_t i = 0; i < st.n; i++)
        if ((i && st.r[i].uid <= st.r[i - 1].uid) || store_find(&st, st.r[i].uid) != &st.r[i])
            abort();
    return 0;
}
