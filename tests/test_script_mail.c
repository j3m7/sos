// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/script/script_mail.c: sos.mail on core 0, over the real mail code (mail_cmd_stubs.h's world: a
// card in memory, ext4 as its twin, and a fake IMAP server for the syncs before and after). The
// answers are read as a script gets them, through lua_info_push().

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/cardpaths.h"
#include "core/heaptag.h"
#include "files/files.h"
#include "fs/fs_mem.h"
#include "lua/lua_info.h"
#include "lua/lua_mail.h"
#include "mail/change.h"
#include "mail/folderlist.h"
#include "mail/imap.h"
#include "mail/mail_cmd.h"
#include "mail/mailkey.h"
#include "mail/state.h"
#include "mail/store.h"
#include "mail_cmd_stubs.h"
#include "script/script_mail.h"
#include "script/script_mail_ask.h"

#include "lauxlib.h"
#include "lua.h"
#include "lualib.h"

#include "fs_own.h"
#include "test.h"
#ifdef SOS_EXT4_TWIN_TEST
#include "fs_mem_ext4.h"
#endif

#define ALICE   1000
#define TOP     CARD_MAIL "/1000"
#define MAILDIR TOP "/t1"
#define STATE   TOP "/" CARD_MAIL_STATE_NAME "/t1"
#define CAP     4096

static lua_State *L;
static uint8_t out[CAP];
static uint32_t uv;                         // the INBOX's UIDVALIDITY

// Whether the Lua expression holds of the answer `t`.
static bool holds(size_t len, const char *expr) {
    char code[512];
    if (!lua_info_push(L, out, len))
        return false;
    lua_setglobal(L, "t");
    snprintf(code, sizeof(code), "return %s", expr);
    bool ok = luaL_loadstring(L, code) == LUA_OK && lua_pcall(L, 0, 1, 0) == LUA_OK && lua_toboolean(L, -1);
    lua_settop(L, 0);
    return ok;
}

static void add_account(uint16_t uid) {
    char dir[64];
    snprintf(dir, sizeof(dir), CARD_MAIL_ACCOUNTS "/%u", (unsigned)uid);
    (void)fs_mkdir(&FS_SYSTEM, "/var");
    (void)fs_mkdir(&FS_SYSTEM, CARD_CONF);
    (void)fs_mkdir(&FS_SYSTEM, CARD_CONF_TMP);
    (void)fs_mkdir(&FS_SYSTEM, CARD_MAIL_ACCOUNTS);
    (void)fs_mkdir(&FS_SYSTEM, dir);
    mail_account_t a;
    memset(&a, 0, sizeof(a));
    a.owner = uid;
    snprintf(a.name, sizeof(a.name), "t1");
    snprintf(a.host, sizeof(a.host), "imap.example.com");
    a.port = STUB_IMAP_PORT;
    snprintf(a.smtp, sizeof(a.smtp), "smtp.example.com");
    a.smtp_port = STUB_SMTP_PORT;
    snprintf(a.user, sizeof(a.user), "me@example.com");
    snprintf(a.from, sizeof(a.from), "me@example.com");
    a.cap = 500;
    CHECK(mailkey_seal(&a, "secret pw", 9) == NULL);
    CHECK(mail_store_add(&a) == NULL);
}

// alice's account t1, `n` messages (UIDs 11, 12, ...; the first read) synced to the card.
static void world(unsigned n) {
    stub_reset();
    add_account(ALICE);
    (void)fs_mkdir(&FS_SYSTEM, CARD_VAR_TMP);
    (void)fs_mkdir(&FS_SYSTEM, CARD_MAIL);
    (void)fs_mkdir(&FS_SYSTEM, TOP);
    own_paths(ALICE, TOP, NULL);
    W.imap.uidvalidity = uv = 7;
    for (unsigned i = 0; i < n; i++)
        fake_imap_add(&W.imap, 11 + i, i ? 0 : IMAP_FLAG_SEEN, "a subject");
    fake_imap_add_box(&W.imap, "Lists/sos", false);
    fake_imap_add_box(&W.imap, "Caf&AOk-", false);
    CHECK(MAIL("mail", "sync", "t1", "INBOX"));
    CHECK_EQ(W.failed, 0u);
    if (W.failed)
        printf("%s\n", W.out);
}

static void done(void) {
    CHECK(mail_lock_take());                // whatever happened, nothing is left held
    mail_lock_release();
    CHECK_EQ(stub_holders, 0);
    CHECK_EQ(stub_bad_releases, 0);
    CHECK_EQ(heap_tag_used(HEAP_MAIL), 0);
    stub_done();
}

static size_t list(uint16_t uid, const char *path, uint32_t uidvalidity, uint32_t after, const char **err) {
    script_mail_req_t q = {.uid = uid, .path = path, .uidvalidity = uidvalidity, .after = after};
    return script_mail_list(&q, out, sizeof(out), err);
}

static bool refused(uint16_t uid, const char *path, uint32_t uidvalidity, const char *why) {
    const char *err = NULL;
    size_t len = list(uid, path, uidvalidity, 0, &err);
    if (err && !strstr(err, why))
        printf("  said: %s\n", err);
    return !len && err && strstr(err, why);
}

// A move of `uids` to `to`: at most `passes` passes. True once it is finished.
static uint8_t data[SCRIPT_MAIL_ASK_MAX];
static script_mail_req_t req;
static bool move(const char *path, const uint32_t *uids, unsigned n, const char *to, unsigned passes,
                 size_t *len, const char **err) {
    static uint32_t copy[SCRIPT_MAIL_MOVE_MAX];
    memcpy(copy, uids, n * sizeof(uids[0]));
    req = (script_mail_req_t){.uid = ALICE, .path = path, .uidvalidity = uv, .data = data};
    req.len = script_mail_pack(data, sizeof(data), copy, n, to, &req.count);
    CHECK(req.len > 0);
    for (unsigned i = 0; i < passes; i++) {
        if (script_mail_move(&req, out, sizeof(out), len, err))
            return true;
        memset(data, 0xff, sizeof(data));   // core 1 may write it at any time
    }
    return false;
}

static bool move_refused(const char *path, const char *to, const char *why) {
    const uint32_t uids[] = {11};
    size_t len;
    const char *err = NULL;
    bool ended = move(path, uids, 1, to, 100, &len, &err);
    if (err && !strstr(err, why))
        printf("  said: %s\n", err);
    return ended && !len && err && strstr(err, why);
}

// The messages' files in the INBOX, and whether the account's file of move targets is there.
static unsigned files(void) {
    fs_dir_t d;
    static fs_stat_t st;
    unsigned n = 0;
    CHECK_EQ(fs_opendir(&d, &FS_SYSTEM, MAILDIR "/cur"), FS_OK);
    while (fs_readdir(&d, &st) == FS_OK && st.name[0])
        n++;
    fs_closedir(&d);
    return n;
}

static bool targets_file(void) {
    fs_stat_t st;
    return fs_stat(&FS_SYSTEM, STATE "/folders", &st) == FS_OK;
}

static unsigned listed_in(const char *path) {
    const char *err;
    size_t len = list(ALICE, path, uv, 0, &err);
    for (unsigned n = 0; n < 10; n++) {
        char expr[32];
        snprintf(expr, sizeof(expr), "#t.messages == %u", n);
        if (holds(len, expr))
            return n;
    }
    return UINT32_MAX;
}

static unsigned listed(void) {
    return listed_in("t1");
}

TEST(a_folder_is_listed) {
    world(3);
    const char *err;
    size_t len = list(ALICE, "t1", 0, 0, &err);
    CHECK(err == NULL);
    CHECK(holds(len, "t.uidvalidity == 7 and #t.messages == 3 and t.next == nil"));
    CHECK(holds(len, "t.dir == '" MAILDIR "/cur'"));
    CHECK(holds(len, "t.messages[1].uid == 11 and t.messages[1].seen and not t.messages[2].seen"));
    CHECK(holds(len, "t.messages[3].uid == 13 and t.messages[3].size > 0 and not t.messages[3].flagged"));
    // The name is the file's, also after a flag change renamed it.
    CHECK(MAIL("mail", "flag", "t1", "1", "flagged"));
    len = list(ALICE, "t1/INBOX", uv, 12, &err);
    CHECK(holds(len, "#t.messages == 1 and t.messages[1].flagged"));
    CHECK(lua_info_push(L, out, len));
    lua_setglobal(L, "t");
    CHECK(luaL_dostring(L, "return t.dir .. '/' .. t.messages[1].name") == LUA_OK);
    fs_stat_t st;
    CHECK_EQ(fs_stat(files_cred_own(ALICE), lua_tostring(L, -1), &st), FS_OK);
    lua_settop(L, 0);
    done();
}

// Page after page: every message once, also when some go in between.
TEST(pages_go_on_from_a_uid) {
    world(100);
    unsigned seen = 0, pages = 0;
    uint32_t after = 0;
    for (;;) {
        const char *err;
        size_t len = list(ALICE, "t1", pages ? uv : 0, after, &err);
        CHECK(err == NULL);
        if (err || !lua_info_push(L, out, len))
            break;
        lua_setglobal(L, "t");
        CHECK(luaL_dostring(L, "local last = ... or 0 "
                               "return #t.messages, t.messages[1].uid, t.messages[#t.messages].uid, t.next") ==
              LUA_OK);
        CHECK(lua_tointeger(L, 2) > (lua_Integer)after);
        seen += (unsigned)lua_tointeger(L, 1);
        after = (uint32_t)lua_tointeger(L, 4);
        bool more = !lua_isnil(L, 4);
        CHECK(!more || lua_tointeger(L, 3) == (lua_Integer)after);
        lua_settop(L, 0);
        if (++pages == 1) {                 // one already given and one still to come
            mail_change_t c = {.who = files_cred_own(ALICE), .maildir = MAILDIR,
                               .state_file = STATE "/INBOX.state"};
            CHECK(mail_change_delete(&c, 11) == NULL);
            CHECK(mail_change_delete(&c, 110) == NULL);
        }
        if (!more)
            break;
    }
    CHECK(pages > 1);
    CHECK_EQ(seen, 99u);
    done();
}

TEST(whose_mail) {
    world(1);
    CHECK(refused(0, "t1", 0, "runs as nobody"));
    CHECK(refused(65534, "t1", 0, "runs as nobody"));
    CHECK(refused(1001, "t1", 0, "no such account"));       // bob: alice's isn't there for him
    CHECK(refused(1001, "alice/t1", 0, "no such account"));
    CHECK(refused(1002, "t1", 0, "no credential record"));
    CHECK(refused(ALICE, "none", 0, "no such account"));
    CHECK(refused(ALICE, "", 0, "account"));
    CHECK(refused(ALICE, "../t1", 0, "account"));
    const char *err;
    fs_owners_t was = fs_card_owners();
    fs_set_card_owners(FS_OWNERS_OTHER);
    CHECK(refused(ALICE, "t1", 0, FS_OWNERS_OTHER_WHY));    // a foreign card: not even whether
    CHECK(refused(ALICE, "none", 0, FS_OWNERS_OTHER_WHY));  // there is an account
    fs_set_card_owners(was);
    CHECK(list(ALICE, "t1", 0, 0, &err) > 0);
    CHECK(refused(ALICE, "a-name-longer-than-any", 0, "no such account"));
    done();
}

TEST(folders_that_cannot_be_listed) {
    world(1);
    CHECK(refused(ALICE, "t1/Lists/sos", 0, "hasn't been synced"));
    // A state that is there for a name that climbed out of the directory: it isn't reached.
    static uint8_t copy[4096];
    size_t n = 0;
    CHECK_EQ(fs_mem_get(STATE "/INBOX.state", copy, sizeof(copy), &n), FS_OK);
    CHECK_EQ(fs_mem_put(TOP "/x.state", copy, n), FS_OK);
    CHECK_EQ(fs_mem_put(TOP "/" CARD_MAIL_STATE_NAME "/x.state", copy, n), FS_OK);
    own_paths(ALICE, TOP "/x.state", TOP "/" CARD_MAIL_STATE_NAME "/x.state", NULL);
    CHECK(refused(ALICE, "t1/../x", 0, "hasn't been synced"));
    CHECK(refused(ALICE, "t1/../../x", 0, "hasn't been synced"));
    const char *err;
    CHECK_EQ(list(ALICE, "t1", 0, 11, &err), 0u);
    CHECK(err && strstr(err, "after the first needs"));
    CHECK(refused(ALICE, "t1", 8, "reset since"));
    static const char junk[] = "not a state file, whatever it says it is";
    CHECK_EQ(fs_mem_put(STATE "/INBOX.state", junk, sizeof(junk)), FS_OK);
    own_under(ALICE, STATE "/INBOX.state", TOP);
    CHECK(refused(ALICE, "t1", 0, "isn't valid"));
    done();
}

// Moved on the card in one change, then on the server by the next sync.
TEST(messages_are_moved) {
    world(5);
    const uint32_t uids[] = {14, 12, 99, 12};
    size_t len;
    const char *err;
    unsigned opens = W.imap_opens;
    CHECK(move("t1", uids, 4, "Lists/sos", 100, &len, &err));
    CHECK(err == NULL);
    CHECK(holds(len, "t.moved == 2 and t.gone == 1 and t.passed == 0"));
    CHECK_EQ(files(), 3u);                  // theirs are off the card, before any sync
    CHECK_EQ(W.imap_opens, opens);
    len = list(ALICE, "t1", uv, 0, &err);
    CHECK(holds(len, "#t.messages == 3 and t.messages[2].uid == 13"));
    CHECK(move("t1", uids, 2, "Lists/sos", 100, &len, &err));
    CHECK(holds(len, "t.moved == 0 and t.passed == 2"));
    CHECK(MAIL("mail", "sync", "t1", "INBOX"));
    CHECK_EQ(W.imap.nops, 2u);
    CHECK(!strcmp(W.imap.ops[0].to, "Lists/sos"));
    done();
}

TEST(a_folder_named_as_shown) {
    world(1);
    const uint32_t uids[] = {11};
    size_t len;
    const char *err;
    CHECK(move("t1", uids, 1, "Caf\xc3\xa9", 100, &len, &err));
    CHECK(err == NULL);
    CHECK(MAIL("mail", "sync", "t1", "INBOX"));
    CHECK_EQ(W.imap.nops, 1u);
    CHECK(!strcmp(W.imap.ops[0].to, "Caf&AOk-"));
    done();
}

TEST(moves_that_are_refused) {
    world(1);
    CHECK(move_refused("t1", "Nowhere", "no such folder to move to"));
    CHECK(move_refused("t1", "inbox", "the folder the messages are in"));
    CHECK(move_refused("t1/Lists/sos", "INBOX", "hasn't been synced"));
    CHECK(move_refused("none", "Lists/sos", "no such account"));
    uv = 8;
    CHECK(move_refused("t1", "Lists/sos", "reset since"));
    uv = 0;
    CHECK(move_refused("t1", "Lists/sos", "needs the folder's uidvalidity"));
    uv = 7;
    CHECK(mail_lock_take());
    CHECK(move_refused("t1", "Lists/sos", "busy"));
    CHECK(!mail_lock_take());               // still whose it was
    mail_lock_release();
    const char *err;
    size_t len = list(ALICE, "t1", uv, 0, &err);
    CHECK(holds(len, "#t.messages == 1"));
    CHECK_EQ(W.imap.nops, 0u);
    CHECK(!targets_file());                 // no refusal left a name in it
    done();
}

// The mail of an SOS from before #1230 (the state's form of then): sos.mail lists nothing of the
// account and moves nothing, with the words that say what to remove. The state and the files
// stay as they are, and no server is reached.
TEST(the_mail_of_an_older_sos_is_refused) {
    world(2);
    static uint8_t was[MAIL_STATE_FILE_MAX], is[MAIL_STATE_FILE_MAX];
    size_t n_was = 0, n_is = 0;
    CHECK_EQ(fs_mem_get(STATE "/INBOX.state", was, sizeof(was), &n_was), FS_OK);
    was[6] = '1';                                           // "SOSMST1\n"
    CHECK_EQ(fs_mem_put(STATE "/INBOX.state", was, n_was), FS_OK);
    own_paths(ALICE, STATE "/INBOX.state", NULL);
    unsigned opens = W.imap_opens;
    CHECK(refused(ALICE, "t1", 0, "stored by an older SOS"));
    CHECK(refused(ALICE, "t1", uv, "rm -r " MAILDIR " " STATE ", then mail sync"));
    CHECK(refused(ALICE, "t1/Lists/sos", 0, "stored by an older SOS"));
    CHECK(move_refused("t1", "Lists/sos", "stored by an older SOS"));
    CHECK_EQ(W.imap_opens, opens);
    CHECK_EQ(files(), 2u);
    CHECK(!targets_file());
    CHECK_EQ(fs_mem_get(STATE "/INBOX.state", is, sizeof(is), &n_is), FS_OK);
    CHECK(n_is == n_was && !memcmp(is, was, n_was));
    done();
}

// One folder's state in another version's form, in a store that is otherwise this one's: that
// folder is refused with the words for it, not as a state to sync again, and the rest is read.
TEST(a_folder_of_another_version_is_refused) {
    world(2);
    static uint8_t copy[4096];
    size_t n = 0;
    const char *err;
    CHECK_EQ(fs_mem_get(STATE "/INBOX.state", copy, sizeof(copy), &n), FS_OK);
    static const char *const form[] = {"SOSMST1\n", "SOSMST3\n"};
    static const char *const words[] = {MAIL_OLD_STATE, MAIL_OTHER_STATE};
    for (int i = 0; i < 2; i++) {
        memcpy(copy, form[i], 8);
        CHECK_EQ(fs_mem_put(STATE "/.Lists.sos.state", copy, n), FS_OK);
        own_paths(ALICE, STATE "/.Lists.sos.state", NULL);
        CHECK(refused(ALICE, "t1/Lists/sos", 0, words[i]));
        CHECK(list(ALICE, "t1", 0, 0, &err) > 0);       // the INBOX as ever
    }
    done();
}

// No sync could send a move out of a folder the server hasn't, and it may be the only copy.
TEST(a_folder_the_server_lost) {
    world(1);
    size_t len, at = strlen(MAIL_FLIST_HEADER);
    const char *err;
    CHECK(MAIL("mail", "sync", "t1", "Lists/sos"));
    len = list(ALICE, "t1/Lists/sos", 0, 0, &err);
    CHECK(lua_info_push(L, out, len));
    lua_setglobal(L, "t");
    CHECK(luaL_dostring(L, "return t.uidvalidity, t.messages[1].uid") == LUA_OK);
    uv = (uint32_t)lua_tointeger(L, 1);
    uint32_t there[] = {(uint32_t)lua_tointeger(L, 2)};
    lua_settop(L, 0);
    char text[1024] = MAIL_FLIST_HEADER;
    at += mail_flist_line(text + at, 0, '/', "INBOX", 5);
    CHECK_EQ(fs_mem_put(STATE "/" MAIL_FLIST_NAME, text, at), FS_OK);
    own_under(ALICE, STATE "/" MAIL_FLIST_NAME, TOP);
    CHECK(there[0] != 0);
    if (!there[0])
        return;
    CHECK(move("t1/Lists/sos", there, 1, "INBOX", 100, &len, &err));
    CHECK(err && strstr(err, "doesn't have this folder any more"));
    CHECK_EQ(listed_in("t1/Lists/sos"), 1u);
    done();
}

// The card failing at every open of a move in turn: said, and all moved or nothing.
static void failing_card(const char *from, const char *to) {
    const uint32_t uids[] = {11, 12, 13};
    unsigned unread = 0, moves = 0;
    for (unsigned nth = 1; nth < 40 && moves < 2; nth++) {
        world(4);
        CHECK(MAIL("mail", "sync", "t1", "Lists/sos"));     // the same four messages
        size_t len = 0;
        const char *err = NULL;
        fs_mem_fail(FS_MEM_OPEN, nth, FS_IO);
        CHECK(move(from, uids, 3, to, 100, &len, &err));
        fs_mem_fail(FS_MEM_OPEN, 0, FS_OK);
        CHECK((err != NULL) == (len == 0));
        CHECK_EQ(listed_in(from), err ? 4u : 1u);
        unread += err && strstr(err, "folder list can't be read now");
        moves += !err;
        done();
    }
    CHECK(unread >= 2);                     // looking the subfolder up, then asking whether the
    CHECK_EQ(moves, 2u);                    // server has it
}

TEST(a_move_with_a_failing_card) {
    failing_card("t1", "Lists/sos");
    failing_card("t1/Lists/sos", "INBOX");
}

// Stopped after every number of passes: all of the messages moved, or none, and the next sync says
// the same to the server.
TEST(a_script_stopped_anywhere) {
    const uint32_t uids[] = {11, 12, 13};
    unsigned none = 0, all = 0;
    for (unsigned passes = 1; passes < 50; passes++) {
        world(4);
        size_t len;
        const char *err;
        bool ended = move("t1", uids, 3, "Lists/sos", passes, &len, &err);
        script_mail_drop();
        script_mail_drop();                 // nothing left: harmless
        CHECK_EQ(stub_holders, 0);
        len = list(ALICE, "t1", uv, 0, &err);
        bool moved = holds(len, "#t.messages == 1");
        CHECK(moved || holds(len, "#t.messages == 4"));
        moved ? all++ : none++;
        CHECK(MAIL("mail", "sync", "t1", "INBOX"));
        CHECK_EQ(W.imap.nops, moved ? 3u : 0u);
        done();
        if (ended)
            break;
    }
    CHECK(none > 0 && all > 1);
}

// At every pass in turn: "the card changed" with nothing moved, or the move's counts once it stands.
TEST(the_card_pulled_in_a_move) {
    const uint32_t uids[] = {11, 12, 13};
    unsigned none = 0, all = 0;
    for (unsigned passes = 1; passes < 50; passes++) {
        world(4);
        size_t len = 0;
        const char *err = NULL;
        if (move("t1", uids, 3, "Lists/sos", passes, &len, &err)) {
            done();
            break;
        }
        W.gen++;                            // another card, mounted meanwhile
        CHECK(script_mail_move(&req, out, sizeof(out), &len, &err));
        if (err) {
            CHECK(!strcmp(err, "the card changed") && !len);
            CHECK_EQ(listed(), 4u);
            none++;
        } else {
            CHECK(holds(len, "t.moved == 3"));
            CHECK_EQ(listed(), 1u);
            all++;
        }
        done();
    }
    CHECK(none > 0 && all > 0);
}

TEST(a_request_that_is_not_one) {
    script_mail_ask_t ask;
    uint32_t uids[] = {5, 3, 5, 9}, n;
    size_t len = script_mail_pack(data, sizeof(data), uids, 4, "Lists", &n);
    CHECK_EQ(n, 3u);
    CHECK(script_mail_unpack(&ask, data, len, n));
    CHECK(ask.n == 3 && ask.uids[0] == 3 && ask.uids[2] == 9 && !strcmp(ask.to, "Lists"));
    CHECK(!script_mail_unpack(&ask, data, len, 0));
    CHECK(!script_mail_unpack(&ask, data, len, 2));     // the name isn't a name then
    CHECK(!script_mail_unpack(&ask, data, len, 5));
    CHECK(!script_mail_unpack(&ask, data, len, UINT32_MAX));
    CHECK(!script_mail_unpack(&ask, data, len, 0x40000003u));
    CHECK(!script_mail_unpack(&ask, data, len - 1, n));
    CHECK(!script_mail_unpack(&ask, data, 0, n));
    memcpy(data + 4, data, 4);                          // one twice
    CHECK(!script_mail_unpack(&ask, data, len, n));
    uint32_t zero[] = {0, 1};
    CHECK_EQ(script_mail_pack(data, sizeof(data), zero, 2, "x", &n), 0u);
    CHECK_EQ(script_mail_pack(data, sizeof(data), uids, 1, "", &n), 0u);
    CHECK_EQ(script_mail_pack(data, 8, uids, 1, "Lists", &n), 0u);
    CHECK_EQ(script_mail_pack(data, sizeof(data), uids, SCRIPT_MAIL_MOVE_MAX + 1, "x", &n), 0u);
    static uint32_t many[SCRIPT_MAIL_MOVE_MAX];
    char name[SCRIPT_MAIL_FOLDER_MAX + 1];
    memset(name, 'f', SCRIPT_MAIL_FOLDER_MAX);
    name[SCRIPT_MAIL_FOLDER_MAX] = '\0';
    for (unsigned i = 0; i < SCRIPT_MAIL_MOVE_MAX; i++)
        many[i] = i + 1;
    len = script_mail_pack(data, sizeof(data), many, SCRIPT_MAIL_MOVE_MAX, name, &n);
    CHECK_EQ(len, sizeof(data));
    CHECK(script_mail_unpack(&ask, data, len, n));
    CHECK(!strcmp(ask.to, name));
}

// --- sos.mail as a script has it (lua_mail.c), alice's -----------------------------------------------

static size_t page_cap;                     // a page's size: small, for several
static unsigned pages_asked;
static script_mail_req_t ask_as_alice(const char *path, uint32_t uidvalidity) {
    static char copy[256];
    snprintf(copy, sizeof(copy), "%s", path);
    return (script_mail_req_t){.uid = ALICE, .path = copy, .uidvalidity = uidvalidity};
}

static const char *op_page(lua_State *l, const char *path, uint32_t uidvalidity, uint32_t after,
                           const uint8_t **at, uint32_t *len) {
    (void)l;
    script_mail_req_t q = ask_as_alice(path, uidvalidity);
    const char *err = NULL;
    q.after = after;
    pages_asked++;
    *at = out;
    *len = (uint32_t)script_mail_list(&q, out, page_cap, &err);
    return err;
}

static const char *op_move(lua_State *l, const char *path, uint32_t uidvalidity, uint32_t *uids,
                           uint32_t n, const char *to, const uint8_t **at, uint32_t *len) {
    (void)l;
    static uint8_t payload[SCRIPT_MAIL_ASK_MAX];
    script_mail_req_t q = ask_as_alice(path, uidvalidity);
    const char *err = NULL;
    size_t got = 0;
    q.data = payload;
    q.len = script_mail_pack(payload, sizeof(payload), uids, n, to, &q.count);
    CHECK(q.len > 0);
    while (!script_mail_move(&q, out, sizeof(out), &got, &err))
        ;
    *at = out;
    *len = (uint32_t)got;
    return err;
}

static bool lua_says(const char *code) {
    static const lua_mail_ops_t o = {op_page, op_move};
    lua_mail_push(L, &o);
    lua_setglobal(L, "mail");
    bool ok = luaL_loadstring(L, code) == LUA_OK && lua_pcall(L, 0, 1, 0) == LUA_OK;
    if (!ok)
        fprintf(stderr, "%s\n", lua_tostring(L, -1));
    ok = ok && lua_toboolean(L, -1);
    lua_settop(L, 0);
    return ok;
}

// pcall(f, ...) fails with `why` in the message.
#define FAILS "local function fails(why, ...) local ok, e = pcall(...) " \
              "return not ok and e:find(why, 1, true) ~= nil end "

TEST(a_script_lists_and_moves) {
    for (page_cap = CAP; page_cap; page_cap = page_cap == CAP ? 420 : 0) {
        world(5);
        pages_asked = 0;
        CHECK(lua_says("uids = {} for m in mail.messages('t1') do uids[#uids + 1] = m.uid uv = m.uidvalidity "
                       "assert(m.path:find('^/var/mail/1000/t1/cur/.') and not m.name and m.size > 0) "
                       "assert(m.seen ~= nil and m.flagged ~= nil and m.answered ~= nil) path = m.path end "
                       "return table.concat(uids, ' ') == '11 12 13 14 15'"));
        CHECK(page_cap == CAP ? pages_asked == 1 : pages_asked > 1);
        lua_getglobal(L, "path");
        fs_stat_t st;
        CHECK_EQ(fs_stat(&FS_SYSTEM, lua_tostring(L, -1), &st), FS_OK);
        lua_settop(L, 0);
        // In any order, one twice, one that isn't there.
        CHECK(lua_says("r = assert(mail.move('t1', 'INBOX', uv, {15, 11, 15, 99}, 'Lists/sos')) "
                       "return r.moved == 2 and r.gone == 1 and r.passed == 0"));
        // Each moved as it comes: none is skipped, and the end is the end again.
        CHECK(lua_says("local seen, it = '', mail.messages('t1', 'INBOX') "
                       "for m in it do seen = seen .. m.uid .. ' ' "
                       "assert(mail.move('t1', '', uv, {m.uid}, 'Lists/sos').moved == 1) end "
                       "return seen == '12 13 14 ' and it() == nil and it() == nil"));
        CHECK(lua_says("for m in mail.messages('t1') do return false end return true"));
        done();
    }
}

TEST(what_a_script_is_refused) {
    world(5);
    page_cap = 420;
    CHECK(lua_says("for m in mail.messages('t1') do uv = m.uidvalidity end return true"));
    // A list that fails raises, at the start or on a later page; a move answers nil and why.
    CHECK(lua_says(FAILS "return fails('none: ', mail.messages, 'none') "
                         "and fails('t1/Nope: ', mail.messages, 't1', 'Nope')"));
    CHECK(lua_says("local r, why = mail.move('t1', 'INBOX', uv, {11}, 'Nope') return r == nil and #why > 0"));
    CHECK(lua_says("local r, why = mail.move('t1', 'INBOX', uv + 1, {11}, 'Lists/sos') "
                   "return r == nil and why:find('reset') ~= nil"));
    CHECK(lua_says("it = mail.messages('t1') return it().uid == 11"));
    CHECK_EQ(fs_remove(&FS_SYSTEM, STATE "/INBOX.state"), FS_OK);
    CHECK(lua_says(FAILS "return fails('t1: ', function() while it() do end end) "
                         "and fails('t1: ', it) and fails('t1: ', it)"));     // still why, not an end
    // Arguments that can't be: an error, and nothing asked of core 0.
    pages_asked = 0;
    CHECK(lua_says(FAILS "local many, m, l = {}, mail.move, mail.messages for i = 1, 501 do many[i] = i end "
                   "for _, u in ipairs{{}, many, {0}, {-1}, {1 << 32}, {1.5}, {'x'}, {{}}} do "
                   "  assert(fails('#4', m, 't1', 'INBOX', uv, u, 'Lists/sos')) end "
                   "for _, v in ipairs{0, -1, 1 << 32} do assert(fails('#3', m, 't1', 'INBOX', v, {1}, 'x')) end "
                   "for _, f in ipairs{'', 'a\\0b', ('f'):rep(256)} do "
                   "  assert(fails('#5', m, 't1', 'INBOX', uv, {1}, f)) end "
                   "for _, a in ipairs{'', 't1/x', 't1\\0'} do assert(fails('#1', l, a)) end "
                   "return fails('#2', l, 't1', 'a\\0b') and fails('#2', l, 't1', ('f'):rep(253)) "
                   "and fails('#4', m, 't1', 'INBOX', uv, 11, 'x')"));
    CHECK_EQ(pages_asked, 0u);
    done();
}

TEST_MAIN(
    L = luaL_newstate();
    luaL_requiref(L, LUA_GNAME, luaopen_base, 1);
    luaL_requiref(L, LUA_TABLIBNAME, luaopen_table, 1);
    luaL_requiref(L, LUA_STRLIBNAME, luaopen_string, 1);
    lua_settop(L, 0);
    RUN(a_folder_is_listed);
    RUN(pages_go_on_from_a_uid);
    RUN(whose_mail);
    RUN(folders_that_cannot_be_listed);
    RUN(messages_are_moved);
    RUN(a_folder_named_as_shown);
    RUN(moves_that_are_refused);
    RUN(the_mail_of_an_older_sos_is_refused);
    RUN(a_folder_of_another_version_is_refused);
    RUN(a_folder_the_server_lost);
    RUN(a_move_with_a_failing_card);
    RUN(a_script_stopped_anywhere);
    RUN(the_card_pulled_in_a_move);
    RUN(a_request_that_is_not_one);
    RUN(a_script_lists_and_moves);
    RUN(what_a_script_is_refused);
    lua_close(L);
)
