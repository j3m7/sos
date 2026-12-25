// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The SSH client's files and words: known hosts (src/ssh/sshc_known.c, a file copied from a
// computer), the sealed key's file (sshc_key.c) and what is typed as a host (sshc_target.c).
//
// Input: [which][bytes]. For known hosts [split] comes first: the file is fed whole and in pieces
// of that size, which must agree. abort() if they don't, if a key the file doesn't hold for the host
// matches (the lines are looked at again one by one), or if what parses doesn't read back.

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "ssh/sshc_key.h"
#include "ssh/sshc_known.h"
#include "ssh/sshc_target.h"

#include "fuzz.h"

#define HOST "nas.example.org"

static void check(bool ok) {
    if (!ok)
        abort();
}

static void known(const uint8_t *data, size_t size) {
    size_t split = fuzz_byte(&data, &size) + 1u;
    uint8_t blob[SSHC_BLOB_LEN], pub[SSHC_KEY_LEN];
    char b64[KNOWN_B64_MAX + 1];
    memset(pub, 0x41, sizeof(pub));
    sshc_key_blob(pub, blob);
    known_b64(blob, sizeof(blob), b64);
    static known_t a, b;
    check(known_start(&a, HOST, 22, blob, sizeof(blob)));
    check(known_start(&b, HOST, 22, blob, sizeof(blob)));
    known_feed(&a, (const char *)data, size);
    for (size_t i = 0; i < size; i += split)
        known_feed(&b, (const char *)data + i, size - i < split ? size - i : split);
    known_verdict_t v = known_end(&a);
    check(v == known_end(&b) && a.types == b.types && known_line(&a, v) == known_line(&b, v));
    if (v != KNOWN_MATCH)
        return;
    // Some line names the host and holds the key.
    bool found = false, marked;
    for (size_t at = 0; at < size && !found;) {
        const uint8_t *end = memchr(data + at, '\n', size - at);
        size_t len = end ? (size_t)(end - data) - at : size - at;
        found = len <= KNOWN_LINE_MAX && known_line_names((const char *)data + at, len, HOST, &marked) &&
                !marked &&
                memmem(data + at, len, b64, strlen(b64));
        at += len + 1;
    }
    check(found);
}

static void key_file(const uint8_t *data, size_t size) {
    sshc_key_t k, again;
    char text[SSHC_FILE_MAX], line[SSHC_PUB_MAX];
    if (sshc_key_parse((const char *)data, size, &k))
        return;
    size_t n = sshc_key_format(&k, text);
    check(n < sizeof(text) && !sshc_key_parse(text, n, &again));
    check(!memcmp(k.pub, again.pub, sizeof(k.pub)) &&
          !memcmp(k.sealed, again.sealed, sizeof(k.sealed)) && !strcmp(k.comment, again.comment));
    sshc_key_public(&k, line);
    for (const char *p = line; *p; p++)
        check((unsigned char)*p >= 0x20 && *p != 0x7f);     // it is shown on a terminal
}

static void target(const uint8_t *data, size_t size) {
    sshc_target_t t;
    if (size > 300)
        return;
    char s[301];
    memcpy(s, data, size);
    s[size] = '\0';
    size_t n;
    const char *path;
    uint16_t port;
    if (sshc_is_remote(s, &n, &path))
        check(n < strlen(s) && path == s + n + 1);
    if (sshc_port_parse(s, &port))
        check(port != 0);
    if (sshc_target_parse(s, strlen(s), &t))
        return;
    check(t.host[0] && strlen(t.host) <= SSHC_HOST_MAX && strlen(t.user) <= SSHC_USER_MAX);
    for (const char *p = t.host; *p; p++)
        check((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || strchr("-._", *p));
    for (const char *p = t.user; *p; p++)
        check(*p > 0x20 && *p < 0x7f);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    switch (fuzz_byte(&data, &size) % 3) {
    case 0: known(data, size); break;
    case 1: key_file(data, size); break;
    case 2: target(data, size); break;
    }
    return 0;
}
