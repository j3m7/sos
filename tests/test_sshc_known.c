// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for the SSH client's plain parts (docs/design/ssh-client.md): the target people type
// (src/ssh/sshc_target.c), the known-hosts file (sshc_known.c) and the user's key (sshc_key.c).

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "core/keyprov.h"
#include "ssh/sshc_key.h"
#include "ssh/sshc_known.h"
#include "ssh/sshc_target.h"
#include "test.h"

// --- targets ---------------------------------------------------------------------------------------

static const char *parse(const char *s, sshc_target_t *t) {
    return sshc_target_parse(s, strlen(s), t);
}

TEST(a_target_is_a_host_with_an_optional_user) {
    sshc_target_t t;
    CHECK(!parse("nas.Example.org", &t));
    CHECK(!strcmp(t.host, "nas.example.org") && !t.user[0]);
    CHECK(!parse("alice@192.168.1.20", &t));
    CHECK(!strcmp(t.host, "192.168.1.20") && !strcmp(t.user, "alice"));
    CHECK(!parse("a@b@host", &t));              // the last '@' splits, as OpenSSH's
    CHECK(!strcmp(t.user, "a@b") && !strcmp(t.host, "host"));
}

TEST(a_bad_target_is_refused) {
    static const char *const bad[] = {"", "@host", "alice@", "-oProxyCommand=x", ".x", "a b", "ho\"st",
                                      "h:22", "::1", "al ice@h", "h/x", "h\n", "a\x7f@h"};
    sshc_target_t t;
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        CHECK(parse(bad[i], &t) != NULL);
    char longest[SSHC_HOST_MAX + 2];
    memset(longest, 'a', sizeof(longest));
    CHECK(!sshc_target_parse(longest, SSHC_HOST_MAX, &t));
    CHECK(sshc_target_parse(longest, SSHC_HOST_MAX + 1, &t) != NULL);
    char user[SSHC_USER_MAX + 1 + 2];
    memset(user, 'u', sizeof(user));
    memcpy(user + SSHC_USER_MAX, "@h", 2);
    CHECK(!sshc_target_parse(user, SSHC_USER_MAX + 2, &t));
    memcpy(user + SSHC_USER_MAX, "u@h", 3);
    CHECK(sshc_target_parse(user, SSHC_USER_MAX + 3, &t) != NULL);
}

TEST(scp_tells_a_remote_path_from_a_local_one) {
    size_t n;
    const char *path;
    CHECK(sshc_is_remote("alice@nas:/tmp/x", &n, &path) && n == 9 && !strcmp(path, "/tmp/x"));
    CHECK(sshc_is_remote("nas:", &n, &path) && n == 3 && !*path);
    CHECK(!sshc_is_remote("./a:b", &n, &path));
    CHECK(!sshc_is_remote("/a:b", &n, &path));
    CHECK(!sshc_is_remote(":x", &n, &path));
    CHECK(!sshc_is_remote("file", &n, &path));
}

TEST(a_port_is_1_to_65535) {
    uint16_t p = 7;
    CHECK(sshc_port_parse("22", &p) && p == 22);
    CHECK(sshc_port_parse("65535", &p) && p == 65535);
    static const char *const bad[] = {"", "0", "65536", "99999999999999999999", "2a", "-1", " 1"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        CHECK(!sshc_port_parse(bad[i], &p));
    CHECK_EQ(p, 65535);
}

// --- known hosts -----------------------------------------------------------------------------------

#define ED_A "AAAAC3NzaC1lZDI1NTE5AAAAIAEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEB"
// A P-256 key (its point is zeros) and the start of an RSA key, as the file writes them.
#define P256 "AAAAE2VjZHNhLXNoYTItbmlzdHAyNTYAAAAIbmlzdHAyNTYAAABBBAAAAAAAAAAAAAAAAAAAAAAAAAAA" \
             "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA="
#define RSA  "AAAAB3NzaC1yc2EAAAADAQAB"
#define ED_B "AAAAC3NzaC1lZDI1NTE5AAAAIAICAgICAgICAgICAgICAgICAgICAgICAgICAgICAgIC"

static void ed_blob(uint8_t fill, uint8_t out[SSHC_BLOB_LEN]) {
    uint8_t pub[SSHC_KEY_LEN];
    memset(pub, fill, sizeof(pub));
    sshc_key_blob(pub, out);
}

static known_t k;

// The verdict on key A (fill 1), or B (2), or none (0), for host:port, fed `step` bytes at a time.
static known_verdict_t ask(const char *file, const char *host, uint16_t port, int fill, size_t step) {
    uint8_t blob[SSHC_BLOB_LEN];
    if (fill)
        ed_blob((uint8_t)fill, blob);
    CHECK(known_start(&k, host, port, fill ? blob : NULL, sizeof(blob)));
    size_t len = strlen(file);
    for (size_t i = 0; i < len; i += step)
        known_feed(&k, file + i, len - i < step ? len - i : step);
    return known_end(&k);
}

TEST(a_known_key_matches_and_another_is_changed) {
    static const char file[] = "# my hosts\n\nother ssh-ed25519 " ED_B "\n"
                               "nas,192.168.1.20 ssh-ed25519 " ED_A " a comment\n";
    for (size_t step = 1; step < 200; step += 13) {
        CHECK_EQ(ask(file, "nas", 22, 1, step), KNOWN_MATCH);
        CHECK_EQ(known_line(&k, KNOWN_MATCH), 4);
        CHECK_EQ(k.types, KNOWN_ED25519);
        CHECK_EQ(ask(file, "192.168.1.20", 22, 1, step), KNOWN_MATCH);
        CHECK_EQ(ask(file, "nas", 22, 2, step), KNOWN_CHANGED);
        CHECK_EQ(known_line(&k, KNOWN_CHANGED), 4);
        CHECK_EQ(ask(file, "na", 22, 1, step), KNOWN_NONE);
        CHECK_EQ(ask(file, "nass", 22, 1, step), KNOWN_NONE);
    }
    CHECK_EQ(ask("", "nas", 22, 1, 1), KNOWN_NONE);
    CHECK_EQ(ask("NAS ssh-ed25519 " ED_A, "nas", 22, 1, 7), KNOWN_MATCH);     // no newline at the end
    CHECK_EQ(ask("nas ssh-ed25519 " ED_A "\r\n", "nas", 22, 1, 7), KNOWN_MATCH);
}

TEST(a_host_with_several_keys_matches_any_of_them) {
    static const char file[] = "nas ssh-ed25519 " ED_B "\nnas ssh-ed25519 " ED_A "\n"
                               "nas ecdsa-sha2-nistp256 " P256 "\nnas ssh-rsa " RSA "\n";
    CHECK_EQ(ask(file, "nas", 22, 1, 100), KNOWN_MATCH);
    CHECK_EQ(ask(file, "nas", 22, 2, 100), KNOWN_MATCH);
    CHECK_EQ(k.types, KNOWN_ED25519 | KNOWN_P256 | KNOWN_OTHER);
    CHECK_EQ(ask(file, "nas", 22, 3, 100), KNOWN_CHANGED);
    CHECK_EQ(ask(file, "nas", 22, 0, 100), KNOWN_CHANGED);      // no key offered: only what is there
}

TEST(another_port_is_another_host) {
    static const char file[] = "nas ssh-ed25519 " ED_A "\n[nas]:2222 ssh-ed25519 " ED_B "\n";
    CHECK_EQ(ask(file, "nas", 2222, 2, 50), KNOWN_MATCH);
    CHECK_EQ(ask(file, "nas", 2222, 1, 50), KNOWN_CHANGED);
    CHECK_EQ(ask(file, "nas", 23, 1, 50), KNOWN_NONE);
}

TEST(a_revoked_key_is_refused_for_every_host) {
    static const char file[] = "@revoked * ssh-ed25519 " ED_A "\nnas ssh-ed25519 " ED_A "\n";
    CHECK_EQ(ask(file, "nas", 22, 1, 60), KNOWN_REVOKED);
    CHECK_EQ(ask(file, "elsewhere", 22, 1, 60), KNOWN_REVOKED);
    CHECK_EQ(known_line(&k, KNOWN_REVOKED), 1);
    CHECK_EQ(ask(file, "elsewhere", 22, 2, 60), KNOWN_NONE);
}

TEST(names_are_patterns) {
    static const struct {
        const char *names, *host;
        bool ours;
    } t[] = {
        {"*", "nas", true}, {"n?s", "nas", true}, {"n?s", "nas2", false}, {"*.org", "nas", false},
        {"*.example.org", "nas.example.org", true}, {"*.example.org", "example.org", false},
        {"*a*a*b", "xaxaxb", true}, {"*a*a*b", "xaxb", false}, {"NAS*", "nas9", true},
        {"nas,!nas", "nas", false}, {"!nas,*", "nas", false}, {"!nas,*", "nas2", true},
        {"!nas", "nas2", false}, {"nas.", "nas", true}, {"nas", "nas.", true}, {".", "nas", false},
        {"nas.x", "nasx", false}, {"", "nas", false}, {",,nas", "nas", true}, {"!", "nas", false},
        {"*,!*.bad.org", "a.bad.org", false}, {"**", "nas", true}, {"?", "a", true}, {"?", "ab", false},
    };
    char line[200];
    for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        snprintf(line, sizeof(line), "%s ssh-ed25519 " ED_A "\n", t[i].names);
        known_verdict_t v = ask(line, t[i].host, 22, 1, 60);
        // (Without names, the type stands in their place.)
        CHECK_EQ(v, t[i].ours ? KNOWN_MATCH : KNOWN_NONE);
        if (v != (t[i].ours ? KNOWN_MATCH : KNOWN_NONE))
            fprintf(stderr, "    %s for %s\n", t[i].names, t[i].host);
    }
    CHECK_EQ(ask("[nas.]:2222 ssh-ed25519 " ED_A "\n", "nas", 2222, 1, 60), KNOWN_MATCH);
    CHECK_EQ(ask("[*]:2222 ssh-ed25519 " ED_B "\n", "nas", 2222, 1, 60), KNOWN_CHANGED);
}

// Made by `ssh-keygen -H` (OpenSSH) from "nas" and "[nas]:2222".
TEST(hashed_names_are_compared) {
    static const char file[] = "|1|eWtSmfm9HrAyVrdjTUTgNAdsTMs=|Mc8eZS9kzERci+vkWZZWnv+yFuE= ssh-ed25519 " ED_A "\n"
                               "|1|9pAAb57CJozs4eiiZdYagkKPHWw=|xqX5puU7i0g6SD+UJefyBXPybfQ= ssh-ed25519 " ED_B "\n";
    CHECK_EQ(ask(file, "nas", 22, 1, 60), KNOWN_MATCH);
    CHECK_EQ(ask(file, "NAS.", 22, 2, 60), KNOWN_CHANGED);
    CHECK_EQ(ask(file, "nas", 2222, 2, 60), KNOWN_MATCH);
    CHECK_EQ(ask(file, "nas2", 22, 1, 60), KNOWN_NONE);
    CHECK_EQ(k.unread, 0);
    CHECK_EQ(ask("|1|abc=|def= ssh-ed25519 " ED_B "\n|2|x|y ssh-ed25519 " ED_B "\n", "nas", 22, 1, 60),
             KNOWN_NONE);
    CHECK_EQ(k.unread, 2);
}

TEST(a_damaged_key_is_unreadable_not_changed) {
    static const char *const bad[] = {
        "ssh-ed25519 AAAA", "ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIAEBAQE*AQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEBAQEB",
        "ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIAEBAQEBAQEB", "ssh-ed25519 " P256, "ssh-rsa BBBB",
        "ecdsa-sha2-nistp256 " ED_B,
    };
    char line[300];
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        snprintf(line, sizeof(line), "nas %s\n", bad[i]);
        CHECK_EQ(ask(line, "nas", 22, 1, 60), KNOWN_BROKEN);
        CHECK_EQ(ask(line, "other", 22, 1, 60), KNOWN_NONE);
        snprintf(line, sizeof(line), "@revoked * %s\n", bad[i]);     // which key was it?
        CHECK_EQ(ask(line, "other", 22, 1, 60), KNOWN_BROKEN);
    }
}

TEST(lines_that_arent_plain_names_are_passed_over) {
    static const char file[] = "other ssh-ed25519 " ED_B "\n*.org ssh-ed25519 " ED_B "\n"
                               "@cert-authority nas ssh-ed25519 " ED_B "\n!nas,x ssh-ed25519 " ED_B "\n"
                               "#nas ssh-ed25519 " ED_B "\n";
    CHECK_EQ(ask(file, "nas", 22, 1, 60), KNOWN_NONE);
    CHECK_EQ(k.unread, 1);                      // the authority's
}

TEST(a_line_that_names_the_host_and_cant_be_used_is_broken) {
    CHECK_EQ(ask("nas\n", "nas", 22, 1, 60), KNOWN_BROKEN);
    CHECK_EQ(ask("nas ssh-ed25519\n", "nas", 22, 1, 60), KNOWN_BROKEN);
    CHECK_EQ(ask("@strange nas ssh-ed25519 " ED_A "\n", "nas", 22, 1, 60), KNOWN_BROKEN);
    CHECK_EQ(ask("other\n", "nas", 22, 1, 60), KNOWN_NONE);
    // Longer than the buffer: broken when it is this host's, or the names themselves don't end.
    size_t n = KNOWN_LINE_MAX * 2;
    char *line = malloc(n + 32);
    memset(line, 'x', n);
    memcpy(line, "nas ssh-rsa ", 12);
    strcpy(line + n, "\nnas ssh-ed25519 z\n");
    CHECK_EQ(ask(line, "nas", 22, 1, 60), KNOWN_BROKEN);
    CHECK_EQ(known_line(&k, KNOWN_BROKEN), 1);
    CHECK_EQ(ask(line, "other", 22, 1, 60), KNOWN_NONE);
    memset(line, 'x', 12);
    CHECK_EQ(ask(line, "other", 22, 1, 60), KNOWN_BROKEN);
    free(line);
}

TEST(a_new_line_is_read_back) {
    uint8_t blob[SSHC_BLOB_LEN];
    char out[KNOWN_NEW_MAX];
    ed_blob(1, blob);
    size_t n = known_new_line("NAS", 2222, blob, sizeof(blob), out);
    CHECK(!strcmp(out, "[nas]:2222 ssh-ed25519 " ED_A "\n"));
    CHECK_EQ(n, strlen(out));
    CHECK_EQ(ask(out, "nas", 2222, 1, 9), KNOWN_MATCH);
    blob[5] ^= 1;
    CHECK_EQ(known_new_line("nas", 22, blob, sizeof(blob), out), 0);
    // The longest there is: a P-521 key for the longest name.
    uint8_t p521[172] = {0, 0, 0, 19};
    memcpy(p521 + 4, "ecdsa-sha2-nistp521", 19);
    char host[SSHC_HOST_MAX + 1];
    memset(host, 'h', SSHC_HOST_MAX);
    host[SSHC_HOST_MAX] = '\0';
    CHECK(known_new_line(host, 65535, p521, sizeof(p521), out) > 0);
    CHECK(strlen(out) < sizeof(out));
}

TEST(the_servers_key_types_follow_what_is_known) {
    char out[KNOWN_ALGOS_MAX];
    known_algos(0, out);
    CHECK(!strcmp(out, "ssh-ed25519,ecdsa-sha2-nistp256,ecdsa-sha2-nistp384,ecdsa-sha2-nistp521"));
    known_algos(KNOWN_P256 | KNOWN_OTHER, out);
    CHECK(!strcmp(out, "ecdsa-sha2-nistp256"));
    CHECK(!known_blob_type((const uint8_t *)"\0\0\0\7ssh-rsa", 11));
    CHECK(!known_blob_type((const uint8_t *)"\0\0\0\13ssh-ed2551", 14));
    CHECK(!known_blob_type((const uint8_t *)"", 0));
}

TEST(names_are_found_in_a_line_whatever_marks_it) {
    bool marked;
    CHECK(known_line_names("@revoked a,nas ssh-ed25519 x", 28, "nas", &marked) && marked);
    CHECK(!known_line_names("# nas", 5, "nas", &marked));
    CHECK(!known_line_names("", 0, "nas", &marked));
    CHECK(known_line_names("NAS", 3, "nas", &marked) && !marked);
}

// --- the user's key --------------------------------------------------------------------------------

static bool rnd(void *ctx, uint8_t *out, size_t len) {
    uint8_t *seed = ctx;
    for (size_t i = 0; i < len; i++)
        out[i] = (uint8_t)(*seed += 37);
    return true;
}

static bool no_rnd(void *ctx, uint8_t *out, size_t len) {
    (void)ctx, (void)out, (void)len;
    return false;
}

static const uint8_t sealing[SSHC_KEY_LEN] = {1};

static sshc_key_t made(uint16_t uid) {
    uint8_t s = 3;
    sshc_key_t key;
    CHECK(!sshc_key_make(sealing, rnd, &s, uid, "alice@sos", &key));
    return key;
}

TEST(a_key_survives_its_file) {
    sshc_key_t key = made(1000), back;
    char text[SSHC_FILE_MAX], pub[SSHC_PUB_MAX];
    size_t n = sshc_key_format(&key, text);
    CHECK(n < sizeof(text) && n == strlen(text));
    CHECK(!sshc_key_parse(text, n, &back));
    CHECK(!memcmp(&key, &back, sizeof(key)));
    uint8_t seed[SSHC_KEY_LEN], zero[SSHC_KEY_LEN] = {0};
    CHECK(!sshc_key_open(sealing, 1000, &back, seed));
    CHECK(memcmp(seed, zero, sizeof(seed)) != 0);
    sshc_key_public(&key, pub);
    CHECK(!strncmp(pub, "ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAI", 37));
    CHECK(strstr(pub, " alice@sos") != NULL);
    char longest[SSHC_COMMENT_MAX + 2];
    memset(longest, 'c', sizeof(longest));
    longest[SSHC_COMMENT_MAX] = '\0';
    memcpy(key.comment, longest, sizeof(key.comment));
    n = sshc_key_format(&key, text);
    CHECK(n < sizeof(text) && !sshc_key_parse(text, n, &back));
    CHECK(!strcmp(back.comment, longest));
}

TEST(a_key_opens_only_as_it_was_sealed) {
    sshc_key_t key = made(1000), bad;
    uint8_t seed[SSHC_KEY_LEN], zero[SSHC_KEY_LEN] = {0};
    CHECK(sshc_key_open(sealing, 1001, &key, seed) != NULL);    // another user
    CHECK(!memcmp(seed, zero, sizeof(seed)));
    bad = key;
    bad.pub[0] ^= 1;                                            // another public half
    CHECK(sshc_key_open(sealing, 1000, &bad, seed) != NULL);
    bad = key;
    bad.sealed[20] ^= 1;
    CHECK(sshc_key_open(sealing, 1000, &bad, seed) != NULL);
    static const uint8_t other[SSHC_KEY_LEN] = {9};             // another owner secret
    CHECK(sshc_key_open(other, 1000, &key, seed) != NULL);
    bad = key;
    strcpy(bad.comment, "bob@sos");                             // the comment is free to change
    CHECK(!sshc_key_open(sealing, 1000, &bad, seed));
}

TEST(no_random_numbers_no_key) {
    sshc_key_t key;
    CHECK(sshc_key_make(sealing, no_rnd, NULL, 0, "x", &key) != NULL);
}

TEST(a_damaged_key_file_is_refused) {
    sshc_key_t key = made(0), back;
    char text[SSHC_FILE_MAX], t[SSHC_FILE_MAX + 8];
    size_t n = sshc_key_format(&key, text);
    for (size_t cut = 0; cut < n; cut++)
        CHECK(sshc_key_parse(text, cut, &back) != NULL);
    memcpy(t, text, n);
    memcpy(t + n, "more\n", 5);
    CHECK(sshc_key_parse(t, n + 5, &back) != NULL);
    memcpy(t, text, n);
    t[strlen("SOS sealed SSH key ")] = '2';
    CHECK(sshc_key_parse(t, n, &back) != NULL);
    memcpy(t, text, n);
    *strstr(t, "alice") = '\x1b';
    CHECK(sshc_key_parse(t, n, &back) != NULL);
    CHECK(sshc_key_parse("-----BEGIN OPENSSH PRIVATE KEY-----\n", 36, &back) != NULL);
}

TEST_MAIN(
    RUN(a_target_is_a_host_with_an_optional_user);
    RUN(a_bad_target_is_refused);
    RUN(scp_tells_a_remote_path_from_a_local_one);
    RUN(a_port_is_1_to_65535);
    RUN(a_known_key_matches_and_another_is_changed);
    RUN(a_host_with_several_keys_matches_any_of_them);
    RUN(another_port_is_another_host);
    RUN(a_revoked_key_is_refused_for_every_host);
    RUN(names_are_patterns);
    RUN(hashed_names_are_compared);
    RUN(a_damaged_key_is_unreadable_not_changed);
    RUN(lines_that_arent_plain_names_are_passed_over);
    RUN(a_line_that_names_the_host_and_cant_be_used_is_broken);
    RUN(a_new_line_is_read_back);
    RUN(the_servers_key_types_follow_what_is_known);
    RUN(names_are_found_in_a_line_whatever_marks_it);
    RUN(a_key_survives_its_file);
    RUN(a_key_opens_only_as_it_was_sealed);
    RUN(no_random_numbers_no_key);
    RUN(a_damaged_key_file_is_refused);
)
