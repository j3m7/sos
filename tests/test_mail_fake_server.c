// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// tests/mail_fake_server.c itself, for what phase 2d's tests and fuzzer lean on: LIST and
// SPECIAL-USE, UID STORE, UID MOVE / UID COPY into other folders, UID EXPUNGE and the
// capabilities that gate them, folder names as quoted strings and literals, the wire log, and
// choose() seeing the subcommand. Driven through its mail_io_t, as the session drives it.

#include <stdio.h>
#include <string.h>

#include "proto/imap.h"
#include "mail_fake_server.h"

#include "test.h"

static fake_imap_t srv;
static mail_io_t io;

// Send the bytes as the client would, then read everything the server has to say.
static const char *send(const char *bytes) {
    static char out[8192];
    io.write(io.ctx, (const uint8_t *)bytes, strlen(bytes));
    size_t n = 0;
    int got;
    while ((got = io.read(io.ctx, (uint8_t *)out + n, sizeof(out) - 1 - n)) > 0)
        n += (size_t)got;
    out[n] = '\0';
    return out;
}

static void fresh(unsigned caps) {
    fake_imap_free(&srv);
    fake_imap_init(&srv);
    srv.caps = caps;
    io = fake_imap_io(&srv);
    fake_imap_connect(&srv);
    send("");
    fake_imap_add(&srv, 10, 0, "a");
    fake_imap_add(&srv, 11, 0, "b");
    fake_imap_add(&srv, 12, IMAP_FLAG_SEEN, "c");
}

TEST(list_and_special_use) {
    fresh(0);                                   // MOVE, UIDPLUS, SPECIAL-USE
    fake_imap_add_box(&srv, "[Gmail]/Trash", true);
    fake_imap_add_box(&srv, "Odd \"name\\", false);
    CHECK(strstr(send("a1 AUTHENTICATE PLAIN x\r\n"), "MOVE UIDPLUS SPECIAL-USE"));
    const char *l = send("a2 LIST \"\" \"*\"\r\n");
    CHECK(strstr(l, "* LIST (\\HasNoChildren) \"/\" \"INBOX\""));
    CHECK(strstr(l, "(\\HasNoChildren \\Trash) \"/\" \"[Gmail]/Trash\""));
    CHECK(strstr(l, "\"Odd \\\"name\\\\\""));    // quoted, escaped
    fresh(FAKE_CAP_MOVE | FAKE_CAP_UIDPLUS);    // no SPECIAL-USE: Trash only by name
    fake_imap_add_box(&srv, "Trash", true);
    l = send("a2 LIST \"\" \"*\"\r\n");
    CHECK(strstr(l, "\"Trash\"") && !strstr(l, "\\Trash"));
}

TEST(store_move_copy_expunge) {
    fresh(0);
    fake_box_t *trash = fake_imap_add_box(&srv, "Trash", true);
    CHECK(strstr(send("a1 UID STORE 10 +FLAGS (\\Seen)\r\n"), "BAD"));   // not selected
    CHECK(strstr(send("a2 SELECT INBOX\r\n"), "READ-WRITE"));
    CHECK(strstr(send("a3 UID STORE 10,11 +FLAGS (\\Flagged)\r\n"), "a3 OK"));
    CHECK(srv.msgs[0].flags == IMAP_FLAG_FLAGGED && srv.msgs[1].flags == IMAP_FLAG_FLAGGED);
    send("a4 UID STORE 11 -FLAGS (\\Flagged)\r\n");
    CHECK_EQ(srv.msgs[1].flags, 0);
    const char *r = send("a5 UID MOVE 11 \"Trash\"\r\n");
    CHECK(strstr(r, "* 2 EXPUNGE") && strstr(r, "a5 OK"));
    CHECK(srv.n == 2 && trash->n == 1 && trash->msgs[0].uid == 1);       // a new UID there
    CHECK(strstr(send("a6 UID MOVE 12 Nowhere\r\n"), "NO [TRYCREATE]") && srv.n == 2);
    send("a7 UID COPY 12 Trash\r\n");
    CHECK(srv.n == 2 && trash->n == 2 && trash->msgs[1].uid == 2);
    send("a8 UID STORE 10 +FLAGS (\\Deleted)\r\n");
    r = send("a9 UID EXPUNGE 10\r\n");
    CHECK(strstr(r, "* 1 EXPUNGE") && srv.n == 1 && srv.msgs[0].uid == 12);
    CHECK_EQ(srv.nops, 2);                      // the MOVE and the COPY
}

TEST(capabilities_gate_move_and_uid_expunge) {
    fresh(FAKE_CAP_NONE);
    CHECK(!strstr(send("a1 AUTHENTICATE PLAIN x\r\n"), "MOVE"));
    send("a2 SELECT INBOX\r\n");
    CHECK(strstr(send("a3 UID MOVE 10 Trash\r\n"), "BAD") && srv.n == 3);
    CHECK(strstr(send("a4 UID EXPUNGE 10\r\n"), "BAD"));
    // What the engine must never send still gets a real server's answer (and the log has it).
    send("a5 UID STORE 10 +FLAGS (\\Deleted)\r\n");
    CHECK(strstr(send("a6 EXPUNGE\r\n"), "* 1 EXPUNGE") && srv.n == 2);
    CHECK(strstr(srv.log, "a6 EXPUNGE\n"));
}

TEST(literals_for_folder_names) {
    fresh(0);
    fake_box_t *b = fake_imap_add_box(&srv, "Caf\xc3\xa9", false);
    send("a1 SELECT INBOX\r\n");
    send("a2 UID MOVE 10 {5+}\r\nCaf\xc3\xa9\r\n");    // LITERAL+: no wait
    CHECK_EQ(b->n, 1);
    CHECK(strstr(srv.log, "a2 UID MOVE 10 {5+}Caf\xc3\xa9\n"));
    CHECK(strstr(send("a3 UID COPY 11 {5}\r\n"), "+ go ahead"));    // synchronizing: "+" first
    CHECK(strstr(send("Caf\xc3\xa9\r\n"), "a3 OK") && b->n == 2);
}

static char seen[16][16];
static unsigned nseen;

static unsigned record(void *arg, const char *cmd) {
    (void)arg;
    if (nseen < 16)
        snprintf(seen[nseen++], sizeof(seen[0]), "%s", cmd);
    return !strcmp(cmd, "UID MOVE") ? FAKE_REFUSE : 0;  // refuse only the MOVE
}

TEST(choose_sees_the_subcommand) {
    fresh(0);
    fake_imap_add_box(&srv, "Trash", true);
    srv.choose = record;
    nseen = 0;
    send("a1 SELECT INBOX\r\n");
    CHECK(strstr(send("a2 UID MOVE 10 Trash\r\n"), "a2 NO") && srv.n == 3);
    send("a3 UID FETCH 10 BODY.PEEK[]\r\n");
    CHECK(nseen == 4 && !strcmp(seen[0], "SELECT") && !strcmp(seen[1], "UID MOVE") &&
          !strcmp(seen[2], "UID FETCH") && !strcmp(seen[3], "UID FETCH msg"));
    srv.choose = NULL;
}

// UID FETCH of a set (#439): its messages in sequence order, each with its own lies.
static unsigned msg_lies[4], nmsg;
static unsigned per_message(void *arg, const char *cmd) {
    (void)arg;
    return !strcmp(cmd, "UID FETCH msg") && nmsg < 4 ? msg_lies[nmsg++] : 0;
}

TEST(uid_fetch_of_a_set) {
    fresh(0);
    send("a1 SELECT INBOX\r\n");
    const char *out = send("a2 UID FETCH 10,12 (UID BODY.PEEK[])\r\n");
    const char *m10 = strstr(out, "* 1 FETCH (UID 10 BODY[] {");
    const char *m12 = strstr(out, "* 3 FETCH (UID 12 BODY[] {");
    CHECK(m10 && m12 && m10 < m12 && !strstr(out, "UID 11") && strstr(out, "a2 OK"));
    out = send("a3 UID FETCH 10:12 (UID BODY.PEEK[HEADER])\r\n");
    CHECK(strstr(out, "UID 11 BODY[HEADER]"));

    srv.choose = per_message;
    nmsg = 0;
    msg_lies[0] = FAKE_UID_AFTER;
    msg_lies[1] = FAKE_SKIP_MSG;
    msg_lies[2] = FAKE_WRONG_UID;
    out = send("a4 UID FETCH 10:12 (UID BODY.PEEK[])\r\n");
    CHECK(strstr(out, "* 1 FETCH (BODY[] {") && strstr(out, "see.\r\n UID 10)\r\n"));
    CHECK(!strstr(out, "* 2 FETCH"));
    CHECK(strstr(out, "* 3 FETCH (UID 10 BODY[] {"));                 // 12's body labelled 10
    nmsg = 0;
    msg_lies[0] = FAKE_NO_UID;
    msg_lies[1] = msg_lies[2] = 0;
    out = send("a5 UID FETCH 10,11 (UID BODY.PEEK[])\r\n");
    CHECK(strstr(out, "* 1 FETCH (BODY[] {") && strstr(out, "* 2 FETCH (UID 11 "));
    srv.choose = NULL;
    srv.lie = FAKE_REORDER;
    out = send("a6 UID FETCH 10,11 (UID BODY.PEEK[])\r\n");
    CHECK(strstr(out, "UID 11") && strstr(out, "UID 10") && strstr(out, "UID 11") < strstr(out, "UID 10"));
    srv.lie = 0;
}

TEST(a_quiet_move) {
    fresh(0);
    fake_box_t *t = fake_imap_add_box(&srv, "Trash", true);
    srv.lie = FAKE_MOVE_QUIET;
    send("a1 SELECT INBOX\r\n");
    const char *r = send("a2 UID MOVE 10 Trash\r\n");
    CHECK(!strstr(r, "EXPUNGE") && strstr(r, "a2 OK") && srv.n == 2 && t->n == 1);
    CHECK(fake_imap_set_flags(&srv, 11, IMAP_FLAG_SEEN) && srv.msgs[0].flags == IMAP_FLAG_SEEN);
    CHECK(!fake_imap_set_flags(&srv, 99, 0));
}

int main(void) {
    RUN(list_and_special_use);
    RUN(store_move_copy_expunge);
    RUN(capabilities_gate_move_and_uid_expunge);
    RUN(literals_for_folder_names);
    RUN(choose_sees_the_subcommand);
    RUN(uid_fetch_of_a_set);
    RUN(a_quiet_move);
    fake_imap_free(&srv);
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures ? 1 : 0;
}
